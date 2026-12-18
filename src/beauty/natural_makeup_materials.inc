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
float Lerp(float a, float b, float t) { return a + (b - a) * t; }
float Ramp(float a, float b, float v) {
    const float t = std::clamp((v - a) / (b - a), 0.0f, 1.0f);
    return t * t * (3.0f - 2.0f * t);
}
float Wash(float x, float centre, float falloff) {
    const float t = (x - centre) / falloff;
    return std::exp(-t * t);
}

// Heights are fractions of the local lash-to-brow gap; wing length and lift
// are in eye widths. UV runs from nose to temple on both eyes.
struct EyeLook {
    float arch, outer, wing, lift, corner, pearlU, pearl;
};
// One look bundles every layer. A single strength drives them in stages:
// powder and a soft lash-root haze first, then fibres, then liner and tail.
// Values are the amounts at strength 100.
struct EyeRecipe {
    EyeLook look;
    float shadow, spread;        // lid powder opacity, orbital height scale
    float smoke, liner, width;   // root haze, liner core, core width scale
    float wing, lift, tailFade;  // extra tail length/lift; where the liner tip fades (x)
    float upper, curl, length;   // upper fibres
    float lower, lowerHaze, lowerPowder, flush;
    float brown, glow, glitter, mole;
};
constexpr EyeRecipe kEyeRecipes[kEyeStyleCount] = {
    // 清透浅棕: thin brown root, fine liner without extension, airy separated lower lashes.
    {{0.40f,0.44f,0.150f,0.080f,0.40f,0.43f,0.14f}, 0.80f,0.82f, 0.50f,0.38f,0.72f,
     0.00f,0.000f,1.035f, 0.82f,1.00f,0.96f, 0.80f,0.14f,0.32f,0.00f, 0.62f,0.00f,0.00f,0},
    // 星光深邃: deep brown around the eye, dense lashes, fine lower shimmer.
    {{0.47f,0.52f,0.162f,0.092f,0.55f,0.47f,0.45f}, 1.00f,1.00f, 0.80f,0.60f,0.95f,
     0.06f,0.020f,1.075f, 1.00f,1.08f,1.04f, 0.72f,0.34f,0.72f,0.00f, 0.28f,0.00f,0.85f,0},
    // 灵动猫眼: light grey-brown, a lifted long tail and a tear mole.
    {{0.40f,0.46f,0.162f,0.092f,0.50f,0.43f,0.10f}, 0.62f,0.78f, 0.66f,0.74f,1.02f,
     0.20f,0.085f,1.125f, 1.00f,1.55f,1.02f, 0.24f,0.10f,0.14f,0.00f, 0.30f,0.00f,0.00f,1},
    // 暖阳元气: wide orange-pink wash, almost no liner, light lashes, bright inner corner.
    {{0.52f,0.40f,0.126f,0.073f,0.25f,0.50f,0.38f}, 0.80f,1.08f, 0.24f,0.06f,0.60f,
     0.00f,0.000f,1.02f, 0.46f,0.95f,0.86f, 0.18f,0.04f,0.55f,0.15f, 0.88f,0.62f,0.00f,0},
    // 柔雾丁香: diffuse lilac-grey, a thin tail that dips slightly.
    {{0.44f,0.50f,0.150f,0.070f,0.45f,0.40f,0.24f}, 0.90f,1.00f, 0.48f,0.42f,0.80f,
     0.05f,-0.030f,1.085f, 0.70f,0.90f,0.98f, 0.38f,0.14f,0.36f,0.00f, 0.55f,0.00f,0.00f,0},
    // 微醺红棕: red-brown on the tail and lower lid, short dense liner, a slight flush.
    {{0.38f,0.55f,0.150f,0.085f,0.70f,0.44f,0.14f}, 0.95f,0.86f, 0.68f,0.66f,1.00f,
     0.03f,0.010f,1.05f, 0.76f,1.05f,0.96f, 0.44f,0.30f,0.95f,0.60f, 0.50f,0.00f,0.00f,0},
};
int EyeStyle(int style) { return style >= 0 && style < kEyeStyleCount ? style : 0; }
const EyeRecipe& EyeRecipeFor(int style) { return kEyeRecipes[EyeStyle(style)]; }

// Every layer at strength s (0..1). Powder and the root haze start at once;
// fibres form in the middle; liner, tail and details only near the top.
struct EyeAmounts {
    float powder, spread, smoke, liner, lashes, wing, lift;
    float lower, lowerHaze, lowerPowder, flush, glitter, mole, pearl;
};
EyeAmounts StageEye(const EyeRecipe& r, float s) {
    s = std::clamp(s,0.0f,1.0f);
    const float late = Ramp(0.55f,1.0f,s);
    return {r.shadow*Ramp(0.0f,0.62f,s), r.spread*(0.62f+0.38f*Ramp(0.05f,0.85f,s)),
            r.smoke*Ramp(0.0f,0.50f,s), r.liner*Ramp(0.34f,1.0f,s),
            r.upper*Ramp(0.10f,0.80f,s), r.wing*late, r.lift*late,
            r.lower*Ramp(0.25f,0.90f,s), r.lowerHaze*Ramp(0.05f,0.65f,s),
            r.lowerPowder*Ramp(0.05f,0.75f,s), r.flush*Ramp(0.30f,1.0f,s),
            r.glitter*late, r.mole*Ramp(0.60f,0.95f,s), Ramp(0.08f,0.85f,s)};
}

// Sparse static glints in patch space: they ride with the lid and never flicker.
float Sparkle(float u, float v) {
    const int gx = int(u*64), gy = int(v*24);
    uint32_t h = uint32_t(gx)*73856093u ^ uint32_t(gy+1)*19349663u;
    h ^= h >> 13; h *= 0x5bd1e995u; h ^= h >> 15;
    if (h % 5u) return 0;
    const float cx = (gx+0.2f+0.6f*float((h>>8)&255)/255)/64, cy = (gy+0.2f+0.6f*float((h>>16)&255)/255)/24;
    const float dx = (u-cx)*64*2.4f, dy = (v-cy)*24*2.4f;
    return (0.55f+0.45f*float((h>>24)&255)/255)*std::exp(-(dx*dx+dy*dy));
}

// Eyes: R = lash shadow, G = pigment, B = brow / -aperture,
// A = lid pearl or lower-lid relief. Signed zero is exactly byte 128.
enum Paint { UpperLip, LowerLip, Teeth, Brow, Shadow, Liner, Puff, LowerLid, Aperture,
             Apple, Igari, Peach, Sweep, Nose, Flush, Mole, PaintCount };
using Ink = std::array<float, 4>;
Ink PaintAt(Paint kind, float u, float v, int style) {
    const EyeRecipe& r = EyeRecipeFor(style);
    const EyeLook& look = r.look;
    switch (kind) {
    case UpperLip:
    case LowerLip: {
        // v runs from just outside the vermilion to the mouth opening.
        const float x = std::fabs(2.0f * u - 1.0f);
        const float edge = Ramp(0.00f, 0.36f, v) * Ramp(1, 0.78f, x);
        const float stain = Ramp(0.23f, 0.92f, v) * (1 - 0.42f*x*x);
        // A diffuse reflection broken into short wet ridges, rather than
        // a white band across the entire lower lip. B is also used for satin.
        const float ridge = v - 0.55f - 0.13f*x*x;
        const float sheen = kind == LowerLip
            ? Wash(ridge,0,0.21f) * (0.39f*Wash(u,0.43f,0.17f) + 0.28f*Wash(u,0.62f,0.13f)) +
              Wash(ridge,0,0.071f) * (0.49f*Wash(u,0.414f,0.048f) + 0.27f*Wash(u,0.495f,0.019f)
                                    + 0.37f*Wash(u,0.586f,0.049f))
            : 0.42f * Wash(v,0.27f,0.12f) * Wash(x,0.24f,0.15f);
        const float body = (kind == LowerLip ? 0.74f : 0.81f) + 0.19f*stain;
        return {edge*body, edge*stain, edge*sheen, 0};
    }
    case Teeth:
        return {0, 0, 0, Ramp(0, 0.14f, v) * Ramp(1, 0.86f, v) *
                         Ramp(0, 0.16f, u) * Ramp(1, 0.84f, u)};
    case Brow: {
        // Only where the real brow is. The shader tints the hairs it finds in
        // the video; this mask paints no strokes of its own.
        const float density = Ramp(0,0.16f,u)*Ramp(1,0.86f,u)*(0.62f+0.38f*Ramp(0.05f,0.40f,u));
        return {0, 0, density*Wash(v,0.50f,0.34f)*Ramp(0,0.16f,v)*Ramp(1,0.84f,v), 0};
    }
    case Shadow: {
        const float x = u*1.125f;
        const float across = Ramp(0.01f,0.32f,x)*Ramp(1.125f,0.91f,x);
        const float outer = Wash(x,0.88f-0.18f*v,0.27f);
        const float veil = Wash(v,0.135f,0.55f+0.12f*outer)*Ramp(1,0.60f,v);
        const float body = (0.66f+0.68f*look.corner*outer)*veil;
        // A broken satin catch at the mobile lid, not a second line.
        const float glint = Wash(x,0.41f,0.060f)+0.52f*Wash(x,0.535f,0.033f);
        const float pearl = look.pearl*Wash(x,look.pearlU,0.115f)*Wash(v,0.21f,0.10f);
        // Brighten the inner corner below the powder; scatter glints over the lid.
        const float glow = r.glow*Wash(x,0.07f,0.11f)*Wash(v,0.08f,0.17f)*Ramp(1,0.5f,v);
        const float glitter = 0.6f*r.glitter*Sparkle(u,v)*veil*across;
        return {0, across*body, 0,
                std::min(1.0f,across*(0.52f*veil*pearl+0.64f*glint*Wash(v,0.126f,0.049f))+glow+glitter)};
    }
    case Liner: {
        // R = fibres (PaintLashes), G = a translucent haze that fuses the
        // roots into the lid, B = the liner core. The core thins and fades
        // out before the geometric tip, so the tail never ends as a hard wedge.
        const float x = u*1.125f;
        const float outer = Ramp(0.56f,0.93f,x);
        const float seam = 0.22f+0.025f*outer;
        // Full to the outer canthus (x = 1); only the extension tapers away.
        const float tip = Ramp(r.tailFade,std::min(0.985f,r.tailFade-0.09f),x);
        const float core = Wash(v,seam,(0.080f+0.070f*outer)*r.width)*tip*Ramp(0.02f,0.30f,x);
        const float smoke = Wash(v,seam+0.07f,0.23f+0.15f*outer)*
                            Ramp(0.0f,0.34f,x)*Ramp(std::min(1.125f,r.tailFade+0.04f),std::min(0.96f,r.tailFade-0.12f),x);
        const float edge = Ramp(0,0.15f,v)*Ramp(1,0.70f,v);
        return {0,edge*smoke*(0.62f+0.38f*outer),edge*std::min(1.0f,1.08f*core),0};
    }
    case LowerLid: {
        // R = fibres, G = powder, B = root haze, A = shimmer.
        const float edge = Ramp(0.0f,0.20f,u)*Ramp(1,0.88f,u);
        const float outer = Ramp(0.28f,0.94f,u);
        const float seam = 0.26f-0.057f*outer;
        const float root = Wash(v,seam,0.135f+0.065f*outer);
        const float smoke = Wash(v,seam+0.11f,0.34f+0.19f*outer);
        const float fade = edge*Ramp(0,0.135f,v)*Ramp(1,0.68f,v);
        const float shimmer = r.glitter*Sparkle(u,v)*Wash(v,seam+0.16f,0.20f);
        return {0,(0.30f+0.70f*outer)*fade*smoke,
                fade*((0.30f+0.25f*outer)*root+(0.22f+0.30f*outer)*smoke),fade*shimmer};
    }
    case Flush: {
        // A warm wash beneath the lower lid, strongest towards the temple.
        const float edge = Ramp(0,0.22f,u)*Ramp(1,0.78f,u)*Ramp(0,0.22f,v)*Ramp(1,0.58f,v);
        return {0,edge*Wash(v,0.30f,0.36f)*(0.40f+0.60f*Ramp(0.15f,0.85f,u)),0,0};
    }
    case Mole: {
        const float dx = 2*u-1, dy = 2*v-1;
        return {Wash(std::sqrt(dx*dx+dy*dy),0,0.42f),0,0,0};
    }
    case Puff: {
        const float arc = Wash(u,0.46f,0.34f);
        const float fade = Ramp(0.015f,0.24f,u)*Ramp(0.985f,0.72f,u)*
                           Ramp(0,0.12f,v)*Ramp(1,0.78f,v);
        const float crest = 0.17f + 0.14f*arc;
        const float puff = 0.72f*Wash(v,crest,0.19f)*arc +
                           0.28f*Wash(v,crest-0.04f,0.075f)*Wash(u,0.39f,0.16f);
        const float shade = Wash(v,0.42f+0.22f*arc,0.17f)*Wash(u,0.51f,0.31f);
        return {0, 0, 0, fade*(puff-0.82f*shade)};
    }
    case Aperture:
        return {0, 0, -Ramp(0, 0.20f, v) * Ramp(1, 0.80f, v) *
                       Ramp(0, 0.24f, u) * Ramp(1, 0.76f, u), 0};
    case Nose: {
        // Mirrored half-bridge. Soft, interrupted light, never a white stripe.
        const float side = 0.43f + 0.11f * Wash(v, 0.82f, 0.18f);
        const float mask = Ramp(0, 0.17f, v) * Ramp(1, 0.80f, v) * Ramp(1, 0.72f, u);
        const float depth = Wash(u,side,0.25f) *
                           (0.74f*Wash(v,0.24f,0.26f) + 0.52f*Wash(v,0.78f,0.18f)) +
                            0.29f*Wash(u,0.31f,0.15f)*Wash(v,0.87f,0.085f);
        const float light = Wash(u,0,0.19f)*0.68f*Wash(v,0.37f,0.21f) +
                            Wash(u,0,0.25f)*0.76f*Wash(v,0.755f,0.083f);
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
        const float apple = Wash(u,centre-0.04f,0.18f)*Wash(v,y+0.02f,0.155f);
        const float hollow = Wash(u,0.79f,0.23f)*Wash(v,0.65f-0.61f*(u-0.65f),0.19f);
        const float rim = Wash(u,0.86f,0.13f)*Wash(v,0.55f,0.50f);
        const float crest = Wash(u,0.64f,0.20f)*Wash(v,0.32f-0.36f*(u-0.54f),0.125f);
        return {edge*(0.55f*veil + 0.23f*veil2 + 0.30f*apple),
                edge*(0.70f*hollow + 0.39f*rim), edge*0.52f*crest, 0};
    }
    }
}

struct Swatch {
    int width = 96, height = 48;
    std::vector<Ink> data;

    // Bundles taper along curved paths in eye-width units. A soft shoulder
    // under each shaft survives minification at webcam resolution. Merge by
    // remaining transparency so crossing fibres cannot form solid black dots.
    void PaintLashes(bool lower, const EyeRecipe& r) {
        struct Fan { float x, curl, tip, opacity; };
        static constexpr Fan upperFans[] = {
            {0.20f,-0.028f,0.55f,0.14f}, {0.28f,-0.019f,0.72f,0.21f},
            {0.38f,-0.009f,0.68f,0.24f}, {0.45f,0.005f,0.85f,0.34f},
            {0.53f,0.033f,0.73f,0.29f}, {0.59f,0.064f,0.96f,0.43f},
            {0.68f,0.080f,0.87f,0.47f}, {0.73f,0.125f,0.99f,0.51f},
            {0.81f,0.130f,0.91f,0.50f}, {0.88f,0.155f,0.85f,0.43f},
            {0.94f,0.142f,0.74f,0.36f},
            // Past the outer canthus: shorter fibres sweeping towards the temple.
            {0.99f,0.185f,0.84f,0.46f}, {1.03f,0.210f,0.76f,0.40f},
            {1.065f,0.225f,0.66f,0.32f}, {1.10f,0.230f,0.54f,0.22f}
        };
        static constexpr Fan lowerFans[] = {
            {0.19f,-0.032f,0.60f,0.08f}, {0.284f,-0.026f,0.71f,0.12f},
            {0.338f,-0.017f,0.82f,0.16f}, {0.424f,-0.008f,0.74f,0.17f},
            {0.476f,0.004f,0.88f,0.21f}, {0.558f,0.019f,0.78f,0.19f},
            {0.603f,0.028f,0.94f,0.24f}, {0.686f,0.041f,0.82f,0.23f},
            {0.746f,0.059f,0.96f,0.26f}, {0.806f,0.071f,0.84f,0.24f},
            {0.88f,0.070f,0.70f,0.20f}
        };
        const float scale = (width-1)/(lower ? 1.0f : 1.125f);
        auto stroke = [&](float base, float curl, float tip, float alpha) {
            const float root = lower ? 0.26f-0.057f*Ramp(0.28f,0.94f,base) : 0.22f;
            for (int y = 0; y < height; ++y) {
                const float t = (float(y)/(height-1)-root)/(tip-root);
                if (t <= 0 || t >= 1) continue;
                const float centre = scale*(base+curl*t*(0.46f+0.54f*t));
                const float radius = scale*(lower ? 0.012f : 0.016f)*(1-0.34f*t);
                const float opacity = alpha*Ramp(0,0.19f,t)*Ramp(1,0.25f,t);
                const int span = int(3*radius+1);
                for (int x = std::max(0,int(centre)-span); x <= std::min(width-1,int(centre)+span); ++x) {
                    const float d = (x-centre)/radius;
                    const float coverage = 0.53f*Wash(d,0,0.88f)+0.47f*Wash(d,0,1.70f);
                    float& ink = data[y*width+x][0];
                    ink += (1-ink)*coverage*opacity;
                }
            }
        };
        auto paint = [&](const auto& fans) {
            for (const Fan& f : fans) {
                // Past where this look's liner fades, thin the fibres out too.
                const float reach = lower ? 1.0f : Ramp(r.tailFade+0.02f,std::min(0.97f,r.tailFade-0.08f),f.x*1.125f);
                if (reach <= 0.001f) continue;
                const float length = lower ? f.tip*0.99f : 0.22f+(f.tip*0.96f-0.22f)*r.length;
                const float curl = lower ? f.curl : f.curl*r.curl;
                const float density = f.opacity*(lower ? 1.30f : 1.02f)*reach;
                stroke(f.x,curl,length,density);
                stroke(f.x-0.023f,curl-0.012f,length*0.82f,density*0.75f);
                stroke(f.x+0.020f,curl+0.015f,length*0.91f,density*0.55f);
            }
        };
        if (lower) paint(lowerFans);
        else paint(upperFans);
    }

    void PaintMap(Paint kind, int style = 0) {
        if (kind == Brow) width = 256;
        if (kind == Shadow || kind == Puff || kind == Liner || kind == LowerLid) {
            width = 256;
            height = 96;
        }
        data.resize(width*height);
        for (int y = 0; y < height; ++y)
            for (int x = 0; x < width; ++x)
                data[y*width+x] = PaintAt(kind,float(x)/(width-1),float(y)/(height-1),style);
        if (kind == Liner || kind == LowerLid) PaintLashes(kind == LowerLid,EyeRecipeFor(style));
    }
    Ink Sample(Point uv) const {
        const float x = std::clamp(uv.x,0.0f,1.0f)*(width-1);
        const float y = std::clamp(uv.y,0.0f,1.0f)*(height-1);
        const int ix = std::min(int(x),width-2), iy = std::min(int(y),height-2);
        const Ink* q = data.data()+iy*width+ix;
        Ink result;
        for (int k = 0; k < 4; ++k) {
            const float lo = q[0][k] + (q[1][k] - q[0][k]) * (x-ix);
            const float hi = q[width][k] + (q[width+1][k] - q[width][k]) * (x-ix);
            result[k] = lo + (hi-lo) * (y-iy);
        }
        return result;
    }
};

// Prepaint every look once. Switching swatches never runs the texture brushes
// on the video path, and the shared 384x288 upload stays the same size.
struct Swatches {
    std::array<Swatch,PaintCount> common;
    std::array<Swatch,kEyeStyleCount> upper, liner, lowerLid;
    static bool PerStyle(int kind) { return kind == Shadow || kind == Liner || kind == LowerLid; }
    void PaintAll() {
        for (int i = 0; i < PaintCount; ++i)
            if (!PerStyle(i)) common[i].PaintMap(Paint(i));
        for (int i = 0; i < kEyeStyleCount; ++i) {
            upper[i].PaintMap(Shadow,i);
            liner[i].PaintMap(Liner,i);
            lowerLid[i].PaintMap(LowerLid,i);
        }
    }
    const Swatch& Get(Paint kind, int style) const {
        if (kind == Shadow) return upper[style];
        if (kind == Liner) return liner[style];
        if (kind == LowerLid) return lowerLid[style];
        return common[kind];
    }
};

constexpr int kTileW = 192, kTileH = 144;
constexpr int kAtlasW = kTileW * 2, kAtlasH = kTileH * 2;
using Pixel = std::array<uint8_t, 4>;
struct Vertex { Point p, uv; };
struct Triangle { Vertex a, b, c; Paint kind; };
struct Tile {
    Point lo, hi;
    // The upper and lower lid share A. Apply independent gains before
    // packing so a lid catch never drives the under-eye control or vice versa.
    int style = 0;
    EyeAmounts amount{};
    float openGap = 0, lastGap = 0;  // survives Clear() while tracking the same eye
    bool blinking = false;
    void ResetBlink() { openGap = lastGap = 0; blinking = false; }
    float pearl = 0, relief = 0, aperture = 0, lowerLid = 0, pigment = 0, root = 0;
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
    void Bake(Pixel* dst, bool eye, const Swatches& maps) {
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
            const Swatch& map = maps.Get(t.kind,style);
            const float light = t.kind == Shadow ? pearl : relief;
            for (int y = y0; y <= y1; ++y) {
                Point w = dx * (x0 - a.x) + dy * (y - a.y);
                for (int x = x0; x <= x1; ++x, w = w+dx) {
                    if (w.x < -0.0001f || w.y < -0.0001f || w.x+w.y > 1.0001f) continue;
                    const Point uv = t.a.uv + (t.b.uv-t.a.uv)*w.x + (t.c.uv-t.a.uv)*w.y;
                    const Ink ink = map.Sample(uv);
                    Pixel& pixel = dst[y*kAtlasW+x];
                    // Max, not additive accumulation: shared triangle edges
                    // and compressed corners must not darken twice.
                    if (!eye) {
                        for (int k = 0; k < 4; ++k)
                            pixel[k] = std::max(pixel[k],uint8_t(255.0f*std::clamp(ink[k],0.0f,1.0f)+0.5f));
                    } else if (t.kind == Liner || t.kind == LowerLid) {
                        const bool up = t.kind == Liner;
                        const float gain = up ? root : lowerLid;
                        // The liner and the lash bed coincide at the seam. Fuse
                        // them instead of stacking, and lay the haze underneath.
                        const float fibres = ink[0]*(up ? amount.lashes : amount.lower);
                        const float line = up ? ink[2]*amount.liner : 0.0f;
                        const float haze = up ? ink[1]*amount.smoke : ink[2]*amount.lowerHaze;
                        const float solid = std::max(fibres,line);
                        const float coverage = solid+(1.0f-solid)*(0.28f*haze+0.12f*std::min(fibres,line));
                        pixel[0] = std::max(pixel[0],uint8_t(255.0f*std::min(1.0f,coverage)*gain+0.5f));
                        // The haze is mostly lid colour: a tinted root, never a grey smudge.
                        const float powder = up ? 0.85f*haze : std::max(ink[1]*amount.lowerPowder,0.80f*haze);
                        pixel[1] = std::max(pixel[1],uint8_t(255.0f*std::min(1.0f,powder)*gain+0.5f));
                        if (!up) {
                            const int value = int(128.5f + ink[3]*127.0f*amount.glitter*gain);
                            if (std::abs(value-128) > std::abs(int(pixel[3])-128))
                                pixel[3] = uint8_t(value);
                        }
                    } else if (t.kind == Flush) {
                        pixel[1] = std::max(pixel[1],uint8_t(255.0f*ink[1]*amount.flush*lowerLid+0.5f));
                    } else if (t.kind == Mole) {
                        pixel[0] = std::max(pixel[0],uint8_t(255.0f*ink[0]*amount.mole+0.5f));
                    } else if (t.kind == Brow || t.kind == Aperture) {
                        const float gain = t.kind == Aperture ? aperture : 1.0f;
                        const int value = int(128.5f + ink[2]*127.0f*gain);
                        if (std::abs(value-128) > std::abs(int(pixel[2])-128))
                            pixel[2] = uint8_t(value);
                    } else {
                        // Clamp before packing: a strong outer V exceeds 1 and would wrap to 0.
                        pixel[1] = std::max(pixel[1],uint8_t(255.0f*std::min(1.0f,ink[1]*pigment)+0.5f));
                        const int value = int(128.5f + ink[3]*127.0f*light);
                        if (std::abs(value-128) > std::abs(int(pixel[3])-128))
                            pixel[3] = uint8_t(value);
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
void Ribbon(Tile& tile, Paint kind, const std::array<Point,N>& a, const std::array<Point,N>& b,
            const std::array<float,N>* stations = nullptr) {
    auto mid = [](const std::array<Point,N>& rail, size_t i) {
        const Point before = rail[i ? i-1 : 0], after = rail[std::min(i+2,N-1)];
        return (rail[i] + rail[i+1]) * 0.5625f - (before + after) * 0.0625f;
    };
    for (size_t i = 0; i+1 < N; ++i) {
        const Point am = mid(a,i), bm = mid(b,i);
        const float u = stations ? (*stations)[i] : float(i)/(N-1);
        const float next = stations ? (*stations)[i+1] : float(i+1)/(N-1);
        const float halfU = (u+next)*0.5f;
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
void BuildBrow(Tile& tile, const Face& f, const EyeIds& ids, int style, Point axis, Point down) {
    const float width2 = Dot(axis,axis);
    std::array<Point,5> high, low;
    const Point head = Mix(f[ids.browTop[0]],f[ids.browBottom[0]],0.52f);
    // Offsets from the brow head in eye-width units, positive towards the
    // eyelid. Limit changes so the drawn silhouette stays on the real hairs.
    constexpr float profiles[kBrowStyleCount][5] = {
        {}, {0,-0.021f,-0.027f,-0.020f,0.017f},
        {0,-0.064f,-0.113f,-0.085f,0.051f},
        {0,-0.035f,-0.076f,-0.133f,-0.117f}
    };
    if (style < 0 || style >= kBrowStyleCount) style = 0;
    for (int i = 0; i < 5; ++i) {
        const Point a = f[ids.browTop[i]], b = f[ids.browBottom[i]];
        Point centre = Mix(a,b,0.52f);
        if (style != 0) {
            const float change = profiles[style][i] - Dot(centre-head,down)/width2;
            centre = centre + down*std::clamp(0.74f*change,-0.085f,0.085f);
        }
        if (i == 0) centre = centre - axis*0.040f;
        if (i == 4) centre = centre + axis*(style == 3 ? 0.105f : 0.068f);
        const float height = std::clamp(Dot(b-a,down)/width2,0.075f,0.245f);
        const float shape = style == 1 ? 1.10f : (style == 2 ? 0.91f : 1.0f);
        const Point radius = down*((height*0.72f+0.033f)*shape);
        high[i] = centre-radius;
        low[i] = centre+radius;
    }
    Ribbon(tile,Brow,high,low);
}

void BuildEye(Tile& tile, const Face& f, const EyeIds& ids, const NaturalMakeupParams& p,
              Point offset, float blink) {
    const bool eyeMakeup = p.eyeMakeup > 0.001f;
    const EyeRecipe& recipe = EyeRecipeFor(p.eyeStyle);
    const EyeAmounts amount = StageEye(recipe,p.eyeMakeup);
    const bool shadow = eyeMakeup && amount.powder > 0.001f;
    const bool iris = p.contactLens > 0.001f || p.brightEye > 0.001f;
    const Point axis = f[ids.upper[8]] - f[ids.upper[0]];
    const float width2 = Dot(axis,axis);
    if (width2 < 0.002f*0.002f) { tile.ResetBlink(); return; }
    Point down{-axis.y,axis.x};   // length = eye width, in square image space
    if (Dot(down, f[1]-f[168]) < 0) down = down * -1;
    if (p.eyebrow > 0.001f) BuildBrow(tile,f,ids,p.browStyle,axis,down);
    if (!eyeMakeup && !iris && p.aegyoSal <= 0.001f) return;
    // Apply the raw motion in the post-sculpt eye basis (including mirror and roll).
    const Point shift = axis*offset.x + down*offset.y;

    // Each eye moves independently. Project three gaps onto the lid normal
    // to ignore head roll and reduce noise from the centre landmark alone.
    float gap = 0;
    for (int i = 3; i <= 5; ++i) gap += Dot(f[ids.lower[i]]-f[ids.upper[i]],down);
    gap /= 3*width2;
    const float open = Ramp(0.058f,0.25f,gap);
    tile.aperture = Ramp(0.048f,0.15f,gap);
    // On a fast blink the tracked aperture can stay well above zero. Use a
    // decaying per-eye reference, not a fixed eye size, to follow that drop.
    // Only move the makeup rails, never the landmarks used for sculpting.
    const float current = std::clamp(gap,0.0f,0.46f);
    tile.openGap = std::max(current,tile.openGap-0.003f);
    // Compensate for one frame of landmark smoothing on the closing stroke.
    const float drop = std::clamp(tile.lastGap-current,0.0f,0.035f);
    tile.lastGap = current;
    // A slight change in perspective should not yank the lash bed down.
    // Once a blink is confirmed, keep following it through the reopening
    // frames without accepting the closed lid as a new tracking reference.
    const float loss = tile.openGap-current;
    const float evidence = blink*Ramp(0.005f,0.022f,loss+drop);
    if (loss < 0.013f && evidence < 0.2f) tile.blinking = false;
    if (evidence > 0.55f || loss > 0.048f || (drop > 0.015f && loss > 0.022f)) tile.blinking = true;
    const float closing = tile.blinking ? std::max(Ramp(0.016f,0.045f,loss+drop),evidence) : 0.0f;
    const float visible = Ramp(0.040f,0.17f,gap)*(1.0f-0.88f*closing);
    tile.amount = eyeMakeup ? amount : EyeAmounts{};
    tile.style = EyeStyle(p.eyeStyle);
    const EyeLook& look = recipe.look;
    tile.pigment = shadow ? amount.powder*(0.36f+0.64f*visible) : 0;
    tile.pearl = amount.pearl*visible;
    tile.relief = std::clamp(p.aegyoSal,0.0f,1.0f)*(0.40f+0.60f*open);
    tile.root = 0.22f+0.78f*visible;
    tile.lowerLid = visible;

    // Intersect the lid normal with the actual lower brow polyline. Matching
    // by landmark index instead would sample the temple above the outer lid.
    auto browGap = [&](Point lid) {
        Point brow = f[ids.browBottom[0]];
        for (int j = 1; j < 5; ++j) {
            const Point next = f[ids.browBottom[j]];
            const float span = Dot(next-brow,axis);
            if (span > 0.001f*width2 && Dot(lid-next,axis) <= 0) {
                brow = Mix(brow,next,std::clamp(Dot(lid-brow,axis)/span,0.0f,1.0f));
                break;
            }
            brow = next;
        }
        return std::clamp(Dot(lid-brow,down)/width2,0.0f,0.66f);
    };
    std::array<Point,9> upper, lower, below;
    std::array<Point,10> lashEdge, orbital, linerTop, linerBottom;
    for (int i = 0; i < 9; ++i) {
        const Point a = f[ids.upper[i]]+shift, b = f[ids.lower[i]]+shift;
        // Collapse crossed rails at a blink rather than drawing an inverted eye.
        const float split = Ramp(0,0.042f,Dot(b-a,down)/width2);
        upper[i] = Mix(a,b,0.5f*(1-split));
        lower[i] = Mix(b,a,0.5f*(1-split));
        const float outer = Ramp(5,8,float(i));
        below[i] = lower[i] + down*(0.21f+0.065f*open) + axis*(0.055f*outer);
        if (!eyeMakeup) continue;
        const float room = browGap(upper[i]);
        const float fraction = look.arch + (look.outer-look.arch)*outer;
        const float height = std::min(room*(fraction+0.30f)*amount.spread,0.16f+0.26f*visible);
        // Keep the same lash seat while open, then follow the blink towards the seam.
        const Point seat = Mix(upper[i],lower[i],0.56f*closing) + down*(0.020f*visible);
        lashEdge[i] = seat;
        orbital[i] = Mix(upper[i],seat,closing) - down*height;
    }
    if (p.aegyoSal > 0.001f) Ribbon(tile,Puff,lower,below);
    if (eyeMakeup) {
        // Blend into a shallow sweep before the canthus. Keep the lash bed
        // tangent to the lid, then taper both rails towards the same tip.
        // The tail grows with strength; at low strength it is only the lash fan.
        const float wing = (look.wing+0.181f+amount.wing)*visible;
        const Point end = upper[8] + axis*wing;
        const float rise = std::clamp((look.lift+0.038f+amount.lift)*visible,-0.03f,browGap(end)*look.outer);
        lashEdge[9] = end - down*rise;
        orbital[9] = lashEdge[9] - down*(0.045f*visible);
        // Powder starts on the real lid; only the liner and lashes lift.
        const std::array<Point,10> seatRail = lashEdge;
        const Point start = lashEdge[5];
        const float span = std::max(0.05f,Dot(lashEdge[9]-start,axis)/width2);
        // Lift only along the lid normal so the rail never folds back along
        // the eye; a long tail would otherwise pull landmarks 6-7 behind 5.
        for (int i = 6; i <= 8; ++i) {
            const float t = std::clamp(Dot(lashEdge[i]-start,axis)/width2/span,0.0f,1.0f);
            lashEdge[i] = lashEdge[i] - down*((rise+0.009f*visible)*t*t*Ramp(5,7,float(i)));
            // The lifted tail must not climb past the top of the powder, or the
            // shadow ribbon folds over and samples outside its swatch.
            const float depth = Dot(lashEdge[i]-orbital[i],down)/width2;
            const float least = 0.10f*visible+0.02f;
            if (depth < least) orbital[i] = orbital[i] - down*(least-depth);
        }
        // Map the fans by distance along the eye, not landmark index. The
        // last landmarks are tightly packed and otherwise clump at the tip.
        std::array<float,10> station{};
        for (int i = 0; i < 9; ++i) {
            const float x = std::clamp(Dot(upper[i]-upper[0],axis)/width2,0.0f,1.0f);
            station[i] = x/1.125f;
            const float room = std::max(0.0f,Dot(lashEdge[i]-orbital[i],down)/width2);
            const float shape = (0.41f+0.59f*Ramp(0.06f,0.55f,x))*(1.0f-0.19f*Ramp(0.85f,1,x));
            const float spread = std::min(room, (0.075f+0.231f*visible)*shape);
            linerTop[i] = lashEdge[i] - down*(0.78f*spread);
            linerBottom[i] = lashEdge[i] + down*(0.22f*spread);
        }
        station[9] = 1;
        linerTop[9] = lashEdge[9] - down*(0.052f*visible);
        linerBottom[9] = lashEdge[9] + down*(0.015f*visible);
        // One long tapered quad pair past the canthus folds its affine UVs
        // and zigzags the liner. Split the tail into short, nearly parallel steps.
        constexpr int kTail = 5;
        std::array<Point,9+kTail> edgeT, orbitalT, topT, bottomT;
        std::array<float,9+kTail> stationT;
        for (int i = 0; i < 9; ++i) {
            edgeT[i] = seatRail[i]; orbitalT[i] = orbital[i];
            topT[i] = linerTop[i]; bottomT[i] = linerBottom[i]; stationT[i] = station[i];
        }
        for (int k = 1; k <= kTail; ++k) {
            const float t = float(k)/kTail, ease = t*t*(3-2*t);
            // Quadratic through the canthus control keeps the sweep smooth.
            // Leave the canthus along the lid's own tangent: no kink at the joint.
            const Point heading = lashEdge[8]-lashEdge[7];
            const float along = std::max(0.001f,Dot(heading,axis));
            const float reachX = 0.5f*Dot(lashEdge[9]-lashEdge[8],axis);
            const Point mid = lashEdge[8] + heading*(std::max(0.0f,reachX)/along);
            const Point e = Mix(Mix(lashEdge[8],mid,t),Mix(mid,lashEdge[9],t),t);
            edgeT[8+k] = Mix(Mix(seatRail[8],e,ease),e,t);
            orbitalT[8+k] = e - down*Lerp(Dot(lashEdge[8]-orbital[8],down)/width2,0.045f*visible,ease);
            topT[8+k] = e - down*Lerp(Dot(lashEdge[8]-linerTop[8],down)/width2,0.052f*visible,ease);
            bottomT[8+k] = e + down*Lerp(Dot(linerBottom[8]-lashEdge[8],down)/width2,0.015f*visible,ease);
            stationT[8+k] = station[8] + (1-station[8])*t;
        }
        if (shadow) Ribbon(tile,Shadow,edgeT,orbitalT,&stationT);
        Ribbon(tile,Liner,bottomT,topT,&stationT);

        // Follow the lower lid independently of the upper wing and puff.
        // Taper into the inner canthus, with a softer overlap at the outer one.
        std::array<Point,9> rim, fringe;
        std::array<float,9> lowerU;
        for (int i = 0; i < 9; ++i) {
            const float x = std::clamp(Dot(lower[i]-lower[0],axis)/width2,0.0f,1.0f);
            lowerU[i] = x;
            const float width = 0.42f+0.58f*Ramp(0,0.40f,x);
            const float outer = Ramp(0.73f,1.0f,x)*visible;
            // Join the lower fringe to the wing without pulling it across
            // the sclera when the eye looks up or the lid compresses.
            const Point contact = Mix(lower[i],lashEdge[i],0.53f*outer*outer);
            rim[i] = contact - down*(0.087f*visible*width);
            fringe[i] = contact + down*((0.125f+0.025f*outer)*width) + axis*(0.033f*outer);
        }
        Ribbon(tile,LowerLid,rim,fringe,&lowerU);
        if (amount.flush > 0.001f) {
            std::array<Point,9> top, bottom;
            for (int i = 0; i < 9; ++i) {
                // Start on the lash rim so the flush fuses with the lower powder.
                top[i] = Mix(rim[i],fringe[i],0.35f);
                bottom[i] = fringe[i] + down*(0.24f+0.05f*float(i)/8) + axis*(0.03f*float(i)/8);
            }
            Ribbon(tile,Flush,top,bottom,&lowerU);
        }
        if (amount.mole > 0.001f && &ids == &kEyes[0]) {
            // Below the outer third of the lower lid, a little towards the temple.
            const Point c = Mix(lower[6],lower[7],0.5f) + down*0.24f + axis*0.02f;
            const Point dx = axis*0.026f, dy = down*0.026f;
            tile.Quad(Mole,c-dx-dy,c+dx-dy,c-dx+dy,c+dx+dy,0,1);
        }
    }
    if (iris && tile.aperture > 0) Ribbon(tile,Aperture,upper,lower);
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
