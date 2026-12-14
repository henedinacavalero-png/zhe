// Private to natural_makeup_filter.cc. Each channel is a coverage map, not a
// colour. Static maps are painted once in patch UV space. Only the small,
// deforming screen-space atlas is resampled as the landmarks move.
struct Point {
    float x, y;
    Point operator+(Point b) const { return {x + b.x, y + b.y}; }
    Point operator-(Point b) const { return {x - b.x, y - b.y}; }
    Point operator*(float k) const { return {x * k, y * k}; }
};

float Dot(Point a, Point b) { return a.x * b.x + a.y * b.y; }
float Cross(Point a, Point b) { return a.x * b.y - a.y * b.x; }
float Length(Point a) { return std::sqrt(Dot(a, a)); }
Point Mix(Point a, Point b, float t) { return a + (b - a) * t; }
float Ramp(float a, float b, float v) {
    const float t = std::clamp((v - a) / (b - a), 0.0f, 1.0f);
    return t * t * (3.0f - 2.0f * t);
}
float Wash(float x, float centre, float falloff) {
    const float t = (x - centre) / falloff;
    return std::exp(-t * t);
}

// Signed channels in the eye tiles: negative is aperture / crease; positive
// is brow / light. Zero maps exactly to byte 128, even at transparent edges.
enum Paint { UpperLip, LowerLip, Teeth, Brow, Shadow, Liner, Puff, Aperture,
             Apple, Igari, Peach, Sweep, Nose, PaintCount };
using Ink = std::array<float, 4>;
Ink PaintAt(Paint kind, float u, float v) {
    switch (kind) {
    case UpperLip:
    case LowerLip: {
        // v runs from just outside the vermilion to the mouth opening.
        const float x = std::fabs(2.0f * u - 1.0f);
        const float edge = Ramp(0.00f, 0.38f, v) * (1 - Ramp(0.79f, 1.0f, x));
        const float stain = Ramp(0.20f, 0.93f, v) * (1 - 0.28f * x * x);
        const float sheen = kind == LowerLip
            ? Wash(v, 0.54f + 0.11f*x*x, 0.21f) *
              (0.78f * Wash(u, 0.42f, 0.17f) + 0.58f * Wash(u, 0.65f, 0.12f))
            : 0.30f * Wash(v, 0.34f, 0.18f) * Wash(x, 0.24f, 0.18f);
        return {edge * (0.83f + 0.17f * stain), edge * stain, edge * sheen, 0};
    }
    case Teeth:
        return {0, 0, 0, Ramp(0, 0.14f, v) * Ramp(1, 0.86f, v) *
                         Ramp(0, 0.16f, u) * Ramp(1, 0.84f, u)};
    case Brow: {
        // Soft powder at the root, denser through the arch, narrow tail.
        const float arch = Ramp(0.48f, 0.97f, u);
        const float width = 0.30f - 0.15f * arch;
        const float y = 0.53f - 0.055f * Wash(u, 0.69f, 0.22f) + 0.06f * arch;
        const float density = Ramp(0, 0.24f, u) * Ramp(1, 0.78f, u) *
                              (0.65f + 0.35f * Ramp(0.12f, 0.60f, u));
        return {0, 0, density * Wash(v, y, width) * Ramp(0, 0.21f, v) * Ramp(1, 0.80f, v), 0};
    }
    case Shadow: {
        // Upper lash -> orbital crease. The outer wash rises and fans out,
        // while the inner corner and centre lid stay translucent.
        const float outside = Wash(u, 0.76f, 0.21f);
        const float wash = (0.54f + 0.42f * outside) *
            Wash(v, 0.08f + 0.16f * outside, 0.45f + 0.11f * outside);
        const float fade = Ramp(0, 0.27f, u) * Ramp(1, 0.79f, u) *
                           Ramp(0, 0.12f, v) * Ramp(1, 0.68f, v);
        return {0, fade * wash, 0, 0};
    }
    case Liner: {
        const float width = 0.12f + 0.17f * Ramp(0.06f, 0.81f, u);
        return {Wash(v, 0.52f, width) * Ramp(0.02f, 0.44f, u) *
                Ramp(1, 0.83f, u) * Ramp(0, 0.16f, v) * Ramp(1, 0.84f, v), 0, 0, 0};
    }
    case Puff: {
        // No drawn lower line. A short convex highlight merges gradually
        // into a wider, weaker occlusion shadow and then bare skin.
        const float arc = Wash(u, 0.48f, 0.34f);
        const float fade = Ramp(0.03f, 0.30f, u) * Ramp(0.95f, 0.67f, u) *
                           Ramp(0, 0.14f, v) * Ramp(1, 0.76f, v);
        const float puff = Wash(v, 0.21f + 0.09f * arc, 0.20f) * arc;
        const float shade = Wash(v, 0.46f + 0.17f * arc, 0.22f) * Wash(u, 0.51f, 0.31f);
        return {0, 0, 0, fade * (puff - 0.72f * shade)};
    }
    case Aperture:
        return {0, 0, -Ramp(0, 0.20f, v) * Ramp(1, 0.80f, v) *
                       Ramp(0, 0.24f, u) * Ramp(1, 0.76f, u), 0};
    case Nose: {
        // Mirrored half-bridge. Soft, interrupted light, never a white stripe.
        const float side = 0.43f + 0.11f * Wash(v, 0.82f, 0.18f);
        const float mask = Ramp(0, 0.17f, v) * Ramp(1, 0.80f, v) * Ramp(1, 0.72f, u);
        const float depth = Wash(u, side, 0.28f) *
                           (0.64f * Wash(v, 0.27f, 0.31f) + 0.45f * Wash(v, 0.80f, 0.20f));
        const float light = Wash(u, 0, 0.22f) *
                           (0.70f * Wash(v, 0.39f, 0.25f) + 0.59f * Wash(v, 0.78f, 0.11f));
        return {0, depth * mask, light * mask, mask * Wash(v, 0.68f, 0.28f)};
    }
    default: {
        // The four cheek washes share an anatomical mesh but not a footprint.
        // A broad veil plus an upward sweep replaces a single hard round dab.
        const float lift = kind == Sweep ? 0.53f : (kind == Igari ? 0.09f : 0.26f);
        const float h = kind == Igari ? 0.30f : (kind == Peach ? 0.45f : 0.41f);
        const float y = h - lift * (u - 0.53f) + 0.055f * Wash(u, 0.43f, 0.23f);
        const float centre = kind == Sweep ? 0.68f : (kind == Igari ? 0.43f : 0.52f);
        const float veil = Wash(u, centre, 0.39f) * Wash(v, y, kind == Igari ? 0.25f : 0.33f);
        const float veil2 = Wash(u, 0.72f, 0.28f) * Wash(v, y - 0.08f, 0.26f);
        const float edge = Ramp(0, 0.30f, u) * Ramp(1, 0.75f, u) *
                           Ramp(0, 0.22f, v) * Ramp(1, 0.70f, v);
        const float hollow = Wash(u, 0.79f, 0.24f) * Wash(v, 0.65f - 0.57f*(u-0.65f), 0.25f);
        return {edge * (0.76f * veil + 0.25f * veil2), edge * hollow, 0, 0};
    }
    }
}

// Bilinear UV sampling in a small, immutable coverage library. The brow and
// aperture can share one signed channel; the liner must not erase the aperture.
struct Swatch {
    static constexpr int W = 96, H = 48;
    std::array<Ink, W * H> data;
    void PaintMap(Paint kind) {
        for (int y = 0; y < H; ++y)
            for (int x = 0; x < W; ++x)
                data[y * W + x] = PaintAt(kind, float(x) / (W-1), float(y) / (H-1));
    }
    Ink Sample(Point uv) const {
        const float x = std::clamp(uv.x, 0.0f, 1.0f) * (W-1);
        const float y = std::clamp(uv.y, 0.0f, 1.0f) * (H-1);
        const int ix = std::min(int(x), W-2), iy = std::min(int(y), H-2);
        const Ink* q = data.data() + iy * W + ix;
        Ink result;
        for (int k = 0; k < 4; ++k) {
            const float lo = q[0][k] + (q[1][k] - q[0][k]) * (x-ix);
            const float hi = q[W][k] + (q[W+1][k] - q[W][k]) * (x-ix);
            result[k] = lo + (hi-lo) * (y-iy);
        }
        return result;
    }
};

constexpr int kTileW = 192, kTileH = 144;
constexpr int kAtlasW = kTileW * 2, kAtlasH = kTileH * 2;
using Pixel = std::array<uint8_t, 4>;
struct Vertex { Point p, uv; };
struct Triangle { Vertex a, b, c; Paint kind; };
struct Tile {
    Point lo, hi;
    std::vector<Triangle> triangles;
    void Clear() {
        lo = {1e6f, 1e6f};
        hi = {-1e6f, -1e6f};
        triangles.clear();
    }
    void Quad(Paint kind, Point a, Point b, Point c, Point d,
              float u0, float u1, float v0 = 0, float v1 = 1) {
        for (Point p : {a,b,c,d}) {
            lo.x = std::min(lo.x, p.x); lo.y = std::min(lo.y, p.y);
            hi.x = std::max(hi.x, p.x); hi.y = std::max(hi.y, p.y);
        }
        const Vertex tl{a,{u0,v0}}, tr{b,{u1,v0}}, bl{c,{u0,v1}}, br{d,{u1,v1}};
        triangles.push_back({tl,tr,bl,kind});
        triangles.push_back({tr,br,bl,kind});
    }

    // Resample one patch in a tight screen-space tile, with two transparent
    // texels of padding so GPU bilinear filtering never reads its neighbour.
    void Bake(Pixel* dst, bool eye, const Swatch* maps) {
        if (triangles.empty()) { lo = {-2,-2}; hi = {-1,-1}; return; }
        const Point span = hi - lo;
        const Point pad{std::max(span.x/(kTileW-4)*2, 0.0001f),
                        std::max(span.y/(kTileH-4)*2, 0.0001f)};
        lo = lo - pad;
        hi = hi + pad;
        const Point scale{kTileW/(hi.x-lo.x), kTileH/(hi.y-lo.y)};
        auto local = [&](Point p) {
            return Point{(p.x-lo.x)*scale.x-0.5f, (p.y-lo.y)*scale.y-0.5f};
        };
        if (eye) {
            for (int y = 0; y < kTileH; ++y)
                std::fill_n(dst + y*kAtlasW, kTileW, Pixel{0,0,128,128});
        }
        for (const Triangle& t : triangles) {
            const Point a = local(t.a.p), b = local(t.b.p), c = local(t.c.p);
            const Point ab = b-a, ac = c-a;
            const float area = Cross(ab, ac);
            if (std::fabs(area) < 0.001f) continue;
            const int x0 = std::max(0, int(std::ceil(std::min({a.x,b.x,c.x}))));
            const int y0 = std::max(0, int(std::ceil(std::min({a.y,b.y,c.y}))));
            const int x1 = std::min(kTileW-1, int(std::max({a.x,b.x,c.x})));
            const int y1 = std::min(kTileH-1, int(std::max({a.y,b.y,c.y})));
            const Point dx{ac.y/area, -ab.y/area}, dy{-ac.x/area, ab.x/area};
            for (int y = y0; y <= y1; ++y) {
                Point w = dx * (x0 - a.x) + dy * (y - a.y);
                for (int x = x0; x <= x1; ++x, w = w+dx) {
                    if (w.x < -0.0001f || w.y < -0.0001f || w.x+w.y > 1.0001f) continue;
                    const Point uv = t.a.uv + (t.b.uv-t.a.uv)*w.x + (t.c.uv-t.a.uv)*w.y;
                    const Ink ink = maps[t.kind].Sample(uv);
                    Pixel& pixel = dst[y*kAtlasW+x];
                    // Max, not additive accumulation: shared triangle edges
                    // and compressed corners must not darken twice.
                    for (int k = 0; k < 4; ++k) {
                        if (eye && k >= 2) {
                            const int value = int(128.5f + ink[k]*127.0f);
                            if (std::abs(value-128) > std::abs(int(pixel[k])-128))
                                pixel[k] = uint8_t(value);
                        } else {
                            pixel[k] = std::max(pixel[k], uint8_t(255.0f*ink[k]+0.5f));
                        }
                    }
                }
            }
        }
    }
    void SetRect(gpupixel::GPUPixelGLProgram* prog, const char* key, float aspect) const {
        prog->SetUniformValue(key, lo.x/aspect, lo.y, aspect/(hi.x-lo.x), 1/(hi.y-lo.y));
    }
};

// A subdivided ribbon between two landmark rails. Hermite midpoints soften
// the joins at Cupid's bow, the outer canthus and the eyebrow arch.
template<size_t N>
void Ribbon(Tile& tile, Paint kind, const std::array<Point,N>& a, const std::array<Point,N>& b) {
    auto mid = [](const std::array<Point,N>& rail, size_t i) {
        const Point before = rail[i ? i-1 : 0], after = rail[std::min(i+2,N-1)];
        return (rail[i] + rail[i+1]) * 0.5625f - (before + after) * 0.0625f;
    };
    for (size_t i = 0; i+1 < N; ++i) {
        const Point am = mid(a,i), bm = mid(b,i);
        const float u = float(i)/(N-1), next = float(i+1)/(N-1), halfU = (u+next)*0.5f;
        tile.Quad(kind, a[i], am, b[i], bm, u, halfU);
        tile.Quad(kind, am, a[i+1], bm, b[i+1], halfU, next);
    }
}

using Face = std::array<Point, FaceLandmarks::kCount>;
float BuildMouth(Tile& tile, const Face& f, const NaturalMakeupParams& p) {
    constexpr int upper[] = {61,185,40,39,37,0,267,269,270,409,291};
    constexpr int lower[] = {61,146,91,181,84,17,314,405,321,375,291};
    constexpr int top[] = {78,191,80,81,82,13,312,311,310,415,308};
    constexpr int bottom[] = {78,95,88,178,87,14,317,402,318,324,308};
    const float width = Length(f[291]-f[61]);
    if (width < 0.002f) return 0;
    const Point down = f[17]-f[0];
    const float scale = width*std::max(Length(down),0.0001f);
    const float open = Ramp(0.023f, 0.085f, Dot(f[14]-f[13],down)/scale);
    std::array<Point,11> upperEdge, lowerEdge, topSeam, bottomSeam;
    for (size_t i = 0; i < upperEdge.size(); ++i) {
        const Point seam = Mix(f[top[i]],f[bottom[i]],0.5f);
        // Protect the opening separately in each column, even if only one
        // corner of the mouth opens. Teeth still need a larger central gap.
        const float split = Ramp(0.002f,0.023f,Dot(f[bottom[i]]-f[top[i]],down)/scale);
        topSeam[i] = Mix(seam, f[top[i]], split);
        bottomSeam[i] = Mix(seam, f[bottom[i]], split);
        upperEdge[i] = Mix(f[upper[i]], topSeam[i], -0.19f);
        lowerEdge[i] = Mix(f[lower[i]], bottomSeam[i], -0.19f);
    }
    if (p.lipstick > 0.001f) {
        Ribbon(tile, UpperLip, upperEdge, topSeam);
        Ribbon(tile, LowerLip, lowerEdge, bottomSeam);
    }
    if (open > 0 && p.whitenTeeth > 0.001f) Ribbon(tile, Teeth, topSeam, bottomSeam);
    return open;
}

struct EyeIds {
    int upper[9], lower[9], browTop[5], browBottom[5];
};
constexpr EyeIds kEyes[] = {
    {{133,173,157,158,159,160,161,246,33}, {133,155,154,153,145,144,163,7,33},
     {107,66,105,63,70}, {55,65,52,53,46}},
    {{362,398,384,385,386,387,388,466,263}, {362,382,381,380,374,373,390,249,263},
     {336,296,334,293,300}, {285,295,282,283,276}}
};
void BuildEye(Tile& tile, const Face& f, const EyeIds& ids, const NaturalMakeupParams& p) {
    const Point axis = f[ids.upper[8]] - f[ids.upper[0]];
    const float width = Length(axis);
    if (width < 0.002f) return;
    Point down{-axis.y,axis.x};   // length = eye width, in square image space
    if (Dot(down, f[1]-f[168]) < 0) down = down * -1;
    if (p.eyebrow > 0.001f) {
        std::array<Point,5> high, low;
        for (int i = 0; i < 5; ++i) {
            const Point a = f[ids.browTop[i]], b = f[ids.browBottom[i]];
            const Point centre = Mix(a,b,0.52f);
            const Point radius = (b-a)*0.73f + down*0.023f;
            high[i] = centre-radius;
            low[i] = centre+radius;
        }
        Ribbon(tile, Brow, high, low);
    }
    std::array<Point,9> upper, lower, orbital, below;
    std::array<Point,10> linerTop, linerBottom;
    for (int i = 0; i < 9; ++i) {
        upper[i] = f[ids.upper[i]];
        lower[i] = f[ids.lower[i]];
        const Point brow = f[ids.browBottom[i/2]];
        const Point limit = i%2 ? Mix(brow,f[ids.browBottom[i/2+1]],0.5f) : brow;
        const float room = std::clamp(Dot(upper[i]-limit,down)/(width*width),0.19f,0.53f);
        orbital[i] = upper[i] - down*(0.04f+0.81f*room) + axis*(0.13f*Ramp(5,8,float(i)));
        below[i] = lower[i] + down*0.28f;
        linerTop[i] = upper[i] - down*0.064f;
        linerBottom[i] = upper[i] + down*0.035f;
    }
    if (p.eyeshadow > 0.001f) Ribbon(tile, Shadow, upper, orbital);
    if (p.aegyoSal > 0.001f) Ribbon(tile, Puff, lower, below);
    if (p.eyeliner > 0.001f) {
        const Point wing = upper[8] + axis*0.095f - down*0.033f;
        linerTop[9] = wing - down*0.026f;
        linerBottom[9] = wing + down*0.016f;
        Ribbon(tile, Liner, linerTop, linerBottom);
    }
    if ((p.contactLens > 0.001f || p.brightEye > 0.001f) &&
        Dot(lower[4]-upper[4],down) > 0.038f*width*width)
        Ribbon(tile, Aperture, upper, lower);
}

void BuildCheeks(Tile& tile, const Face& f, const NaturalMakeupParams& p) {
    const Paint style = Paint(Apple + ((p.blushStyle >= 0 && p.blushStyle < 4) ? p.blushStyle : 0));
    for (int side = 0; side < 2; ++side) {
        auto at = [&](int l, int r) { return f[side ? r : l]; };
        const Point inner = at(133,362), outer = at(33,263), temple = at(127,356);
        const Point wing = at(98,327), corner = at(61,291), jaw = at(58,288);
        // Medial -> lateral; each row follows that side independently. The
        // top rail is below the lower lid and the far rail ends on the oval.
        const Point rows[][5] = {
            {f[6], inner, at(145,374), outer, temple},
            {f[195], Mix(inner,wing,0.49f), at(118,347), at(116,345), at(234,454)},
            {f[1], wing, Mix(at(50,280),at(101,330),0.42f), at(123,352), at(93,323)},
            {f[0], corner, at(205,425), at(147,376), at(132,361)},
            {f[17], Mix(corner,f[17],0.32f), at(212,432), Mix(at(212,432),jaw,0.60f), jaw}
        };
        constexpr float u[] = {0,0.24f,0.49f,0.74f,1};
        constexpr float v[] = {0,0.25f,0.53f,0.77f,1};
        for (int j = 0; j < 4; ++j)
            for (int i = 0; i < 4; ++i)
                tile.Quad(style, rows[j][i],rows[j][i+1],rows[j+1][i],rows[j+1][i+1],
                          u[i],u[i+1],v[j],v[j+1]);
        if (p.contour > 0.001f || style == Igari) {
            const Point bridge[] = {f[168], f[6], f[195], f[4], f[2]};
            const Point flank[] = {inner-f[6], inner-f[6], Mix(inner-f[6],wing-f[1],0.5f),
                                   wing-f[1], wing-f[2]};
            for (int j = 0; j < 4; ++j)
                tile.Quad(Nose, bridge[j],bridge[j]+flank[j],bridge[j+1],bridge[j+1]+flank[j+1],
                          0,1,v[j],v[j+1]);
        }
    }
}
