// Local post-sculpt UV patches + a single GLSL 1.20 colour composite.
#include "beauty/natural_makeup_filter.h"
#include "beauty/gl_fast_ops.h"
#include "frame.h"

#include <gpupixel/gpupixel.h>

#include "core/gpupixel_context.h"
#include "core/gpupixel_program.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <initializer_list>
#include <vector>

const LipShade& GetLipShade(int index) {
    static const LipShade kShades[kLipShadeCount] = {
        {"豆沙裸粉", 0.75f, 0.37f, 0.43f},
        {"烂番茄红", 0.84f, 0.28f, 0.24f},
        {"蜜桃乌龙", 0.88f, 0.47f, 0.44f},
        {"丝绒正红", 0.74f, 0.14f, 0.20f},
        {"焦糖奶茶", 0.74f, 0.44f, 0.36f},
        {"显白莓果", 0.66f, 0.18f, 0.36f},
        {"水嫩西柚", 0.92f, 0.44f, 0.38f},
        {"干枯玫瑰", 0.70f, 0.32f, 0.40f},
    };
    if (index < 0 || index >= kLipShadeCount) return kShades[0];
    return kShades[index];
}

const char* LipFinishNameZh(int index) {
    static const char* const kNames[kLipFinishCount] = {
        "丝绒哑光",
        "水光唇釉",
        "渐变咬唇",
    };
    if (index < 0 || index >= kLipFinishCount) return kNames[0];
    return kNames[index];
}

const char* BlushStyleNameZh(int index) {
    static const char* const kNames[kBlushStyleCount] = {
        "元气苹果肌",
        "日系微醺",
        "纯欲杏桃",
        "斜扫氛围",
    };
    if (index < 0 || index >= kBlushStyleCount) return kNames[0];
    return kNames[index];
}

// Card name and lid powder colour. The rest of each look is in kEyeRecipes.
const LipShade& GetEyeStyle(int index) {
    static const LipShade kStyles[kEyeStyleCount] = {
        {"清透浅棕", 0.52f, 0.37f, 0.31f},
        {"星光深邃", 0.37f, 0.25f, 0.21f},
        {"灵动猫眼", 0.48f, 0.43f, 0.42f},
        {"暖阳元气", 0.93f, 0.55f, 0.44f},
        {"柔雾丁香", 0.60f, 0.46f, 0.66f},
        {"微醺红棕", 0.68f, 0.33f, 0.29f},
    };
    if (index < 0 || index >= kEyeStyleCount) return kStyles[0];
    return kStyles[index];
}

const LipShade& GetBrowColor(int index) {
    static const LipShade kColors[kBrowColorCount] = {
        {"自然灰黑", 0.22f, 0.21f, 0.22f},
        {"柔雾深棕", 0.32f, 0.24f, 0.20f},
        {"奶茶浅棕", 0.46f, 0.36f, 0.28f},
        {"栗子红棕", 0.42f, 0.25f, 0.21f},
    };
    if (index < 0 || index >= kBrowColorCount) return kColors[0];
    return kColors[index];
}

const LipShade& GetContactShade(int index) {
    static const LipShade kColors[kContactShadeCount] = {
        {"焦糖暖棕", 0.58f, 0.38f, 0.22f},
        {"混血雾灰", 0.52f, 0.56f, 0.62f},
        {"星河微蓝", 0.32f, 0.48f, 0.68f},
        {"通透亮黑", 0.16f, 0.17f, 0.20f},
    };
    if (index < 0 || index >= kContactShadeCount) return kColors[0];
    return kColors[index];
}

namespace {
#include "natural_makeup_materials.inc"

// RGBA coverage atlas: mouth | midface ; left eye | right eye.
// The input is the already smoothed video. Keep its luma, including the
// natural creases, instead of alpha-blending solid RGB over the features.
constexpr char kMakeupShader[] = R"(
    varying vec2 textureCoordinate;
    varying vec2 textureCoordinate1;
    uniform sampler2D inputImageTexture;
    uniform sampler2D inputImageTexture1;
    uniform float weight;
    uniform float aspect;
    uniform vec2 pixelStep;
    uniform vec4 mouthRect, cheekRect, leftRect, rightRect;
    uniform vec4 lip, blush, shadow, brow, lens;
    uniform int lipFinish;
    uniform float teeth, contour, noseFlush, brightEye, brownLiner, inkScale;
    uniform vec4 eyeL, eyeR;
    uniform float darkCircle, nasolabial;
    uniform vec4 dcL, dcR, nlL, nlR;
    uniform vec2 dcAxisL, dcAxisR, nlAxisL, nlAxisR;

    float lum(vec3 x) { return dot(x, vec3(0.299,0.587,0.114)); }
    vec3 chroma(vec3 x) { return x - vec3(lum(x)); }
    vec2 localUV(vec4 rect) { return (textureCoordinate1 - rect.xy) * rect.zw; }
    bool inside(vec2 q) {
        // Stay half a texel inside each padded 192x144 tile: interpolating
        // unsigned clear (0) with signed clear (128) would draw a dark seam.
        return q.x > 0.004 && q.x < 0.996 && q.y > 0.004 && q.y < 0.996;
    }
    float falloff(vec2 pos, vec4 shape, vec2 axis) {
        vec2 delta = pos - shape.xy;
        vec2 q = vec2(dot(delta,axis), dot(delta,vec2(-axis.y,axis.x))) / shape.zw;
        float s = 1.0 - smoothstep(0.0, 1.0, length(q));
        return s*s;
    }
    // Soft Light (piecewise cubic toe). Unlike adding chroma, this holds
    // blacks and whites and lets the underlying lid texture set the contrast.
    vec3 softLight(vec3 base, vec3 colour) {
        vec3 d = mix(((16.0*base-12.0)*base+4.0)*base, sqrt(base), step(vec3(0.25),base));
        vec3 slope = mix(base*(1.0-base),d-base,step(vec3(0.5),colour));
        return base+(2.0*colour-1.0)*slope;
    }
    // Only used inside lip / brow masks. Edge-aware colour comes from the
    // centre sample; these four neighbours estimate local light, not RGB.
    float relief(float y) {
        vec2 dx = vec2(pixelStep.x,0.0), dy = vec2(0.0,pixelStep.y);
        vec3 sum = texture2D(inputImageTexture,textureCoordinate+dx).rgb +
                   texture2D(inputImageTexture,textureCoordinate-dx).rgb +
                   texture2D(inputImageTexture,textureCoordinate+dy).rgb +
                   texture2D(inputImageTexture,textureCoordinate-dy).rgb;
        return clamp(y - 0.25 * lum(sum), -0.095, 0.095);
    }
    void main() {
        vec4 src = texture2D(inputImageTexture, textureCoordinate);
        if (weight <= 0.01) { gl_FragColor = src; return; }
        vec3 rgb = src.rgb;
        float y = lum(rgb);
        float warmth = src.r - src.b;
        float mid = smoothstep(0.10,0.32,y) * (1.0-smoothstep(0.84,0.98,y));
        float skin = mid * smoothstep(-0.075,0.055,warmth);
        vec2 pos = vec2(textureCoordinate.x*aspect, textureCoordinate.y);
        vec2 mouthUV = localUV(mouthRect);
        vec2 leftUV = localUV(leftRect), rightUV = localUV(rightRect);
        vec2 cheekUV = localUV(cheekRect);
        bool leftSide = inside(leftUV);
        bool eyeArea = leftSide || inside(rightUV);
        vec4 eyeMask = vec4(0.0);
        if (eyeArea) {
            vec2 coord = leftSide ? leftUV : rightUV + vec2(1.0,0.0);
            eyeMask = texture2D(inputImageTexture1, (coord+vec2(0.0,1.0))*0.5);
            eyeMask.ba = (eyeMask.ba*255.0-128.0)/127.0;
            // Rolled faces can have overlapping screen-space bounding boxes.
            if (leftSide && inside(rightUV)) {
                vec4 other = texture2D(inputImageTexture1, (rightUV+vec2(1.0))*0.5);
                other.ba = (other.ba*255.0-128.0)/127.0;
                if (dot(other,other) > dot(eyeMask,eyeMask)) {
                    eyeMask = other;
                    leftSide = false;
                }
            }
        }
        vec4 lipMask = vec4(0.0);
        if (inside(mouthUV)) lipMask = texture2D(inputImageTexture1,mouthUV*0.5);

        if (inside(cheekUV) && skin > 0.001) {
            vec4 m = texture2D(inputImageTexture1, cheekUV*0.5+vec2(0.5,0.0));
            float k = weight * skin * (1.0-lipMask.r) * (1.0-abs(eyeMask.b));
            // Broad, slightly cooler half-shadow and broken satin bridge light.
            rgb -= rgb * vec3(0.115,0.138,0.143) * (k*contour*m.g);
            rgb += (1.0-rgb) * vec3(0.19,0.167,0.149) * (k*contour*m.b);
            float flush = max(m.r, m.a*noseFlush*0.33);
            // The core carries more colour; ease off skin already flushed red.
            float blood = smoothstep(0.13,0.34,src.r-src.g);
            float density = flush*k*blush.a*(1.0-0.43*blood);
            rgb += (chroma(blush.rgb)*(0.22+0.10*flush)-vec3(0.019*flush))*density;
        }

        // Keep the original under-eye and nasolabial correction masks, including
        // their independent controls and shadow/chroma selection.
        if (darkCircle > 0.001) {
            float m = max(falloff(pos,dcL,dcAxisL),falloff(pos,dcR,dcAxisR));
            float l = lum(rgb);
            float gate = smoothstep(0.16,0.34,l) * (1.0-smoothstep(0.62,0.86,l)) *
                         smoothstep(-0.04,0.06,rgb.r-rgb.b);
            rgb += vec3(0.26,0.21,0.14) * (m*gate*darkCircle*weight*0.36) * (1.0-rgb*0.45);
        }
        if (nasolabial > 0.001) {
            float m = max(falloff(pos,nlL,nlAxisL),falloff(pos,nlR,nlAxisR));
            float l = lum(rgb);
            float gate = smoothstep(0.14,0.32,l) * (1.0-smoothstep(0.55,0.80,l)) *
                         smoothstep(-0.02,0.08,rgb.r-rgb.b);
            rgb += vec3(0.24,0.20,0.16) * (m*gate*nasolabial*weight*0.32) * (1.0-rgb*0.40);
        }

        if (lipMask.r > 0.001 && lip.a > 0.001) {
            float detail = relief(y);
            float gleam = smoothstep(0.49,0.84,y+detail) * (1.0-smoothstep(0.07,0.24,warmth));
            float pigment = lipFinish == 2 ? 0.16*lipMask.r + 0.94*lipMask.g : lipMask.r;
            // Keep natural creases, the dark seam and white catchlights. A
            // little original lip colour remains even at maximum coverage.
            float gate = smoothstep(0.055,0.24,y) * (1.0-0.91*gleam);
            float k = weight * lip.a * gate * min(pigment,1.0);
            float depth = 0.021 + 0.19*(0.60-lum(lip.rgb)) + 0.045*lipMask.g;
            float light = min(y,1.0-y) * 2.0;
            vec3 dye = chroma(lip.rgb)*(0.53+0.39*light+0.13*lipMask.g);
            float grain = lipFinish == 0 ? 0.17 : 0.34;
            vec3 tint = rgb + 0.68*(dye-chroma(rgb)) - vec3(y*depth) + vec3(grain*detail);
            rgb = mix(rgb,clamp(tint,0.0,1.0),k);
            float reflection = smoothstep(0.28,0.77,y+detail*2.7);
            float spec = lipFinish == 1 ? 0.09+0.39*reflection : 0.044*reflection;
            rgb += (1.0-rgb)*vec3(1.0,0.91,0.89)*(spec*lipMask.b*weight*lip.a*gate);
        }
        if (lipMask.a > 0.001 && teeth > 0.001) {
            float sat = max(src.r,max(src.g,src.b)) - min(src.r,min(src.g,src.b));
            float tooth = smoothstep(0.32,0.58,y) * (1.0-smoothstep(0.18,0.40,sat)) *
                          smoothstep(-0.02,0.08,warmth);
            vec3 bright = mix(rgb, vec3(y*1.06+0.05), 0.55);
            bright.b += 0.045;
            rgb = mix(rgb,clamp(bright,0.0,1.0),lipMask.a*tooth*teeth*weight*0.72);
        }

        if (eyeArea) {
            vec4 eye = leftSide ? eyeL : eyeR;
            float aperture = max(-eyeMask.b,0.0);
            if (aperture > 0.001 && lens.a > 0.001) {
                float d = length(pos-eye.xy)/eye.z;
                float rim = smoothstep(0.68,0.92,d)*(1.0-smoothstep(0.92,1.02,d));
                float ring = smoothstep(0.22,0.44,d)*(1.0-smoothstep(0.76,0.96,d));
                vec3 tint = mix(rgb, lens.rgb*(0.7075+0.6175*y), ring*0.78)*(1.0-0.315*rim);
                float gate = (1.0-smoothstep(0.36,0.62,y))*(1.0-smoothstep(0.82,1.02,d));
                rgb = mix(rgb,tint,aperture*gate*lens.a*weight*0.76);
            }
            if (aperture > 0.001 && brightEye > 0.001) {
                vec3 lift = rgb + (1.0-rgb)*(0.22*smoothstep(0.20,0.70,lum(rgb)));
                lift = (lift-0.45)*(1.0+0.24*brightEye)+0.45;
                rgb = mix(rgb,clamp(lift,0.0,1.0),aperture*brightEye*weight*0.65);
            }
            float lid = mid*weight*(1.0-aperture);
            if (eyeMask.g > 0.001 && shadow.a > 0.001) {
                // Keep the lens and skin texture. Blend a muted taupe undertone
                // into each shade; coverage, not a colour threshold, sets opacity.
                vec3 base = clamp(rgb,0.0,1.0);
                vec3 shade = mix(vec3(0.57,0.436,0.385),shadow.rgb,0.55);
                vec3 powder = softLight(base,shade)*mix(vec3(1.0),shade,0.32);
                powder += 0.16*(chroma(shade)-chroma(base));
                rgb = mix(rgb,powder,lid*shadow.a*eyeMask.g);
            }
            // Signed A contains the independently scaled lid pearl, lower-lid
            // crest and softer shadow beneath it. Keep source light modulation.
            float light = eyeMask.a*lid;
            rgb += (1.0-rgb)*vec3(0.224,0.194,0.164)*max(0.0,light);
            rgb += rgb*vec3(0.085,0.101,0.110)*min(0.0,light);
            if (eyeMask.r > 0.0) {
                // The diffuse fringe picks up warm brown, while the dense
                // roots keep the selected ink. Never shift the lash line.
                vec3 ink = mix(vec3(0.028,0.016,0.014),vec3(0.17,0.112,0.092),brownLiner);
                float fringe = 1.0-smoothstep(0.18,0.86,eyeMask.r/inkScale);
                ink += vec3(0.128,0.063,0.034)*fringe;
                float root = eyeMask.r*weight*(1.0-aperture)*(1.0-smoothstep(0.76,0.96,y));
                rgb = mix(rgb,min(rgb,ink+rgb*0.052),root);
            }
            if (eyeMask.b > 0.001 && brow.a > 0.001) {
                // Dye the person's own brow. A hair is darker than the skin a
                // few pixels away; only those pixels take the full colour, so
                // nothing is drawn where there is no hair. Sparse gaps between
                // hairs get a faint powder that fills them without a new outline.
                vec2 sx = vec2(pixelStep.x*2.5,0.0), sy = vec2(0.0,pixelStep.y*2.5);
                float around = max(max(lum(texture2D(inputImageTexture,textureCoordinate+sy*2.0).rgb),
                                       lum(texture2D(inputImageTexture,textureCoordinate-sy*2.0).rgb)),
                                   max(lum(texture2D(inputImageTexture,textureCoordinate+sx).rgb),
                                       lum(texture2D(inputImageTexture,textureCoordinate-sx).rgb)));
                float hair = smoothstep(0.025,0.11,around-y);
                float k = eyeMask.b*brow.a*weight*smoothstep(0.035,0.16,y);
                float depth = clamp(0.55-lum(brow.rgb),0.0,0.40);
                vec3 dyed = rgb*(1.0-depth*(0.55+0.45*hair)) + chroma(brow.rgb)*(0.30+0.55*y);
                dyed = mix(rgb,dyed,0.22+0.78*hair);
                rgb = mix(rgb,clamp(dyed,0.0,1.0),k);
            }
        }
        gl_FragColor = vec4(clamp(rgb,0.0,1.0),src.a);
    }
)";
static_assert(sizeof(kMakeupShader) < 16384, "Split the GLSL literal before MSVC C2026");

struct Region {
    Point centre, radius, axis;
    void Set(gpupixel::GPUPixelGLProgram* prog, const char* name, const char* direction) const {
        prog->SetUniformValue(name, centre.x, centre.y, radius.x, radius.y);
        prog->SetUniformValue(direction, gpupixel::Vector2(axis.x,axis.y));
    }
};

void SetRetouch(gpupixel::GPUPixelGLProgram* prog, const Face& f, const NaturalMakeupParams& p) {
    auto mean = [&](std::initializer_list<int> ids) {
        Point centre{};
        for (int i : ids) centre = centre + f[i];
        return centre * (1.0f / float(ids.size()));
    };
    auto axis = [](Point d) {
        const float len = Length(d);
        return len > 1e-6f ? d*(1.0f/len) : Point{1,0};
    };
    for (int side = 0; side < 2; ++side) {
        const EyeIds& ids = kEyes[side];
        const Point d = f[ids.upper[8]] - f[ids.upper[0]];
        const float radius = std::max(0.006f, Length(d)*0.56f);
        const Point centre = mean({ids.upper[0], ids.upper[8], ids.upper[4], ids.lower[4]});
        prog->SetUniformValue(side ? "eyeR" : "eyeL", centre.x, centre.y,
                              std::max(0.004f,radius*0.46f), 0.0f);
        if (p.darkCircle > 0.001f) {
            const Point dc = side ? mean({346,347,348,349,253,254}) : mean({117,118,119,120,23,24});
            const Region circle{dc,{std::max(0.010f,radius*1.05f),std::max(0.006f,radius*0.44f)},axis(d)};
            circle.Set(prog,side ? "dcR" : "dcL",side ? "dcAxisR" : "dcAxisL");
        }
        if (p.nasolabial > 0.001f) {
            const Point nl = side ? mean({425,426,436,432}) : mean({205,206,216,212});
            const Point along = side ? f[432]-f[425] : f[212]-f[205];
            const float len = std::max(0.015f,Length(along));
            const Region fold{nl,{len*0.62f,len*0.25f},axis(along)};
            fold.Set(prog,side ? "nlR" : "nlL",side ? "nlAxisR" : "nlAxisL");
        }
    }
}

// Register each eye in a head-relative basis. The interocular baseline is
// less sensitive to blinks than a single lid. Reproject the reference through
// roll and scale changes rather than dropping its offset on every small turn.
struct EyeMotion {
    static constexpr int cols = 23, rows = 11;
    std::array<float,cols*rows> patch{};
    Point centre{}, offset{}, baseline{};
    float width = 0, exposure = 0;
    uint64_t seq = 0;

    void Reset() { width = 0; offset = {}; }

    Point Follow(const Frame& frame, const FaceLandmarks& lm, const EyeIds& ids, float& blink, bool reopening) {
        auto raw = [&](int i) { return Point{lm.pts[2*i]*frame.width, lm.pts[2*i+1]*frame.height}; };
        const Point a = raw(ids.upper[0]), b = raw(ids.upper[8]);
        const Point dir = b-a, head = raw(263)-raw(33);
        const float w = Length(dir), span = Length(head);
        const Point c = (a+b)*0.30f + raw(ids.upper[4])*0.40f;
        if (!(w >= 22 && w <= frame.width*0.48f && span > 1.5f*w && c.x > w && c.y > w &&
              c.x+w < frame.width-1 && c.y+w < frame.height-1)) {
            Reset();
            return {};
        }
        const Point right = dir*(1.0f/w);
        const Point normal{-right.y,right.x};
        const float sign = Dot(normal,raw(1)-raw(168)) < 0 ? -1.0f : 1.0f;
        auto luma = [&](Point p) {
            const int x = int(p.x), y = int(p.y);
            const float dx = p.x-x, dy = p.y-y;
            const uint8_t* row = frame.data.data()+size_t(y)*frame.stride+4*x;
            auto read = [](const uint8_t* px) { return (px[0]+2*px[1]+px[2])*0.25f; };
            const float top = read(row)*(1-dx)+read(row+4)*dx;
            row += frame.stride;
            return top*(1-dy)+(read(row)*(1-dx)+read(row+4)*dx)*dy;
        };
        const bool continuous = width > 0 && lm.seq >= seq && lm.seq-seq <= 3 &&
            Length(c-centre) < 0.52f*w && Dot(head,baseline) > 0;
        const float radius = std::min(16.0f,w*0.16f);
        const float size = continuous ? width*span/Length(baseline) : w;
        const float step = std::clamp(size,0.88f*w,1.12f*w)*0.052f;
        const Point dx = head*(step/span), dy{-dx.y,dx.x};
        // Patch radius <= 0.71*w plus <= 0.16*w of search, inside
        // the margin checked above even after roll and scale changes.
        auto sample = [&](int x, int y, Point delta) {
            return luma(c+dx*float(x-cols/2)+dy*float(y-rows/2)+delta);
        };
        float light = 0;
        for (int x = 0; x < cols; ++x)
            light += sample(x,0,{})+sample(x,rows-1,{});
        light /= 2*cols;
        centre = c;
        seq = lm.seq;
        if (continuous && !reopening) {
            const float bias = std::clamp(light-exposure,-28.0f,28.0f);
            auto cost = [&](Point shift) {
                float err = 0;
                for (int y = 0; y < rows; ++y) for (int x = 0; x < cols; ++x) {
                    const float d = sample(x,y,shift)-patch[y*cols+x]-bias;
                    err += std::min(d*d,625.0f);
                }
                return err/(cols*rows);
            };
            Point best{};
            float score = cost(best);
            offset = offset*std::min(1.0f,radius/std::max(0.001f,Length(offset)));
            const float prior = cost(offset);
            if (prior < score) { best = offset; score = prior; }
            for (float s = radius*0.5f; s >= 0.10f && score > 0.01f; s *= 0.5f) {
                const Point origin = best;
                for (int i = -1; i <= 1; ++i) for (int j = -1; j <= 1; ++j) {
                    if (!i && !j) continue;
                    const Point test = origin+Point{i*s,j*s};
                    if (Dot(test,test) > radius*radius) continue;
                    const float error = cost(test);
                    if (error < score) { score = error; best = test; }
                }
            }
            if (score < 105.0f && std::fabs(size-w) < 0.17f*w) {
                // Smooth only the uncertain residual. Large, well-matched
                // movements must reach this frame without another frame of lag.
                const float trust = Ramp(105,22,score);
                offset = Mix(offset,best,0.24f+0.76f*trust);
                return {Dot(offset,right)/w,sign*Dot(offset,normal)/w};
            }

            // On a mismatch, look for a closing lid before the mesh catches up.
            // Require a majority of the five stations to avoid a single reflection.
            const Point down = normal*sign;
            float falls[5]{};
            for (int i = 0; i < 5; ++i) {
                const Point lid = raw(ids.upper[i+2]);
                if (!(Length(lid-c) <= 0.59f*w)) continue;
                float peak = 9.0f;
                for (int k = -5; k <= 19; ++k) {
                    const Point v = lid+down*(k*w*0.01f);
                    const float edge = luma(v-down*(w*0.035f))-luma(v+down*(w*0.035f));
                    if (edge > peak) { peak = edge; falls[i] = k*0.01f; }
                }
            }
            std::sort(falls,falls+5);
            blink = Ramp(0.035f,0.087f,falls[2]);
        }
        // A closed lid is not a new registration target. Keep the last open
        // reference across the blink without carrying over a pupil offset.
        if (continuous && (reopening || blink > 0.45f)) {
            offset = {};
            return {};
        }
        // Refresh from the mesh on a turn, occlusion or scale change.
        exposure = light;
        baseline = head;
        width = step/0.052f;
        offset = continuous && blink < 0.1f ? offset*0.45f : Point{};
        for (int y = 0; y < rows; ++y) for (int x = 0; x < cols; ++x)
            patch[y*cols+x] = sample(x,y,offset);
        return {Dot(offset,right)/w,sign*Dot(offset,normal)/w};
    }
};

}  // namespace

struct NaturalMakeupFilter::Materials {
    std::shared_ptr<gpupixel::SourceImage> neutral, texture;
    Swatches maps;
    std::array<Tile,4> tiles;
    std::vector<Pixel> pixels;
    bool useTexture = false;
    bool pendingSubUpload = false;
    EyeMotion motion[2];

    bool Prepare(const Face& f, const NaturalMakeupParams& p, float& open,
                 const Frame& input, const FaceLandmarks& raw) {
        for (Tile& t : tiles) t.Clear();
        if (p.lipstick > 0.001f || p.whitenTeeth > 0.001f) open = BuildMouth(tiles[0],f,p);
        if (p.blusher > 0.001f || p.contour > 0.001f) BuildCheeks(tiles[1],f,p);
        for (int i = 0; i < 2; ++i) {
            Point offset{};
            float blink = 0;
            if (p.eyeMakeup > 0.001f && raw.valid && raw.yawFactor > 0.65f)
                offset = motion[i].Follow(input,raw,kEyes[i],blink,tiles[2+i].blinking);
            else motion[i].Reset();
            BuildEye(tiles[2+i],f,kEyes[i],p,offset,blink);
        }
        useTexture = false;
        pendingSubUpload = false;
        for (const Tile& t : tiles) useTexture |= !t.triangles.empty();
        if (useTexture) pixels.assign(kAtlasW*kAtlasH,Pixel{});
        for (int i = 0; i < 4; ++i) {
            const int offset = (i%2)*kTileW + (i/2)*kTileH*kAtlasW;
            tiles[i].Bake(useTexture ? pixels.data()+offset : nullptr, i>=2, maps);
        }
        if (!useTexture) return true;
        static_assert(sizeof(Pixel) == 4, "RGBA upload must be packed");
        if (texture && glfast::Ready()) {
            pendingSubUpload = true;
            return true;
        }
        texture = gpupixel::SourceImage::CreateFromBuffer(kAtlasW,kAtlasH,4,pixels.front().data());
        return texture != nullptr;
    }
};

bool NaturalMakeupFilter::Init(const std::string& name) {
    auto materials = std::make_shared<Materials>();
    materials->maps.PaintAll();
    const uint8_t clear[] = {0,0,0,0};
    materials->neutral = gpupixel::SourceImage::CreateFromBuffer(1,1,4,clear);
    if (!materials->neutral) return false;
    gpupixel::GPUPixelContext::GetInstance()->SyncRunWithContext([&] {
        // Do not subclass Filter across the gpupixel.dll boundary. As in the
        // other multi-input filters, the DLL creates both texture attributes.
        auto filter = gpupixel::Filter::CreateWithFragmentShaderString(gpupixel::kDefaultFragmentShader);
        if (!filter || !filter->InitWithFragmentShaderString(kMakeupShader,2)) return;
        auto* prog = filter->GetGlProgram();
        if (!prog || prog->GetUniformLocation("weight") == uint32_t(-1)) return;
        filter->SetFilterClassName(name);
        prog->SetUniformValue("weight",0.0f);
        materials_ = materials;
        filter_ = filter;
        wasActive_ = false;
    });
    return Ready();
}

void NaturalMakeupFilter::Shutdown() {
    if (!filter_ && !materials_) return;
    gpupixel::GPUPixelContext::GetInstance()->SyncRunWithContext([&] {
        materials_.reset();
        filter_.reset();
    });
    wasActive_ = false;
}

void NaturalMakeupFilter::RenderMaterialInput() {
    if (!filter_) return;
    const auto& src = wasActive_ && materials_->useTexture && materials_->texture
                    ? materials_->texture : materials_->neutral;
    // GPUPixel clears both inputs after rendering. Rebind even on bypass;
    // SetInputFramebuffer does not itself fire the video chain.
    filter_->SetInputFramebuffer(src->GetFramebuffer(), gpupixel::NoRotation, 1);
}

void NaturalMakeupFilter::SetImageSize(int width, int height) {
    if (width > 0 && height > 0) {
        if (width != width_ || height != height_) ResetEyeMotion();
        width_ = width;
        height_ = height;
    }
}

void NaturalMakeupFilter::ResetEyeMotion() {
    if (!materials_) return;
    for (int i = 0; i < 2; ++i) {
        materials_->motion[i].Reset();
        materials_->tiles[2+i].ResetBlink();
    }
}

void NaturalMakeupFilter::Update(const FaceLandmarks& lm, const TransformParams& xf,
                                 const NaturalMakeupParams& p, const Frame& input,
                                 const FaceLandmarks& raw, bool bypass) {
    if (!filter_) return;
    const bool want = p.lipstick > 0.001f || p.blusher > 0.001f || p.contour > 0.001f ||
                      p.eyeMakeup > 0.001f || p.aegyoSal > 0.001f ||
                      p.contactLens > 0.001f || p.brightEye > 0.001f || p.whitenTeeth > 0.001f ||
                      p.darkCircle > 0.001f || p.nasolabial > 0.001f || p.eyebrow > 0.001f;
    const float aspect = float(width_) / float(height_);
    bool on = want && lm.valid && lm.weight > 0.015f;
    Face face;
    float open = 0;
    if (on) {
        for (int i = 0; i < FaceLandmarks::kCount; ++i) {
            float x = lm.pts[i*2], y = lm.pts[i*2+1];
            TransformFilter::MapPointForward(xf,aspect,x,y);
            if (!std::isfinite(x) || !std::isfinite(y) || std::fabs(x)>32 || std::fabs(y)>32) {
                on = false;
                break;
            }
            face[i] = {x*aspect,y};
        }
        if (on) on = materials_->Prepare(face,p,open,input,raw);
    }
    // Split preview renders a second bypass pass for the same camera frame.
    if (!bypass && (!on || p.eyeMakeup <= 0.001f)) ResetEyeMotion();
    if (!on && !wasActive_) return;
    wasActive_ = on;
    gpupixel::GPUPixelContext::GetInstance()->SyncRunWithContext([&] {
        if (on && materials_->pendingSubUpload && materials_->texture) {
            auto fb = materials_->texture->GetFramebuffer();
            if (fb) {
                glfast::UploadRgbaSubImage(fb->GetTexture(), kAtlasW, kAtlasH,
                                           materials_->pixels.front().data());
            }
            materials_->pendingSubUpload = false;
        }
        auto* prog = filter_->GetGlProgram();
        prog->SetUniformValue("weight",on ? (lm.weight * lm.yawFactor) : 0.0f);
        if (!on) return;
        prog->SetUniformValue("aspect",aspect);
        const float step = std::clamp(Length(face[291]-face[61])*0.018f,1.0f/height_,3.5f/height_);
        prog->SetUniformValue("pixelStep",gpupixel::Vector2(step/aspect,step));
        const auto& tiles = materials_->tiles;
        tiles[0].SetRect(prog,"mouthRect",aspect);
        tiles[1].SetRect(prog,"cheekRect",aspect);
        tiles[2].SetRect(prog,"leftRect",aspect);
        tiles[3].SetRect(prog,"rightRect",aspect);
        auto pigment = [&](const char* key, const LipShade& shade, float amount) {
            prog->SetUniformValue(key,shade.r,shade.g,shade.b,amount);
        };
        static const LipShade blushes[] = {
            {"",0.93f,0.54f,0.56f}, {"",0.93f,0.48f,0.55f},
            {"",0.95f,0.60f,0.49f}, {"",0.85f,0.52f,0.45f}
        };
        const int style = p.blushStyle >= 0 && p.blushStyle < kBlushStyleCount ? p.blushStyle : 0;
        pigment("lip",GetLipShade(p.lipShade),p.lipstick);
        pigment("blush",blushes[style],p.blusher);
        pigment("brow",GetBrowColor(p.browColor),p.eyebrow);
        // Coverage already carries the staged strength of every eye layer.
        pigment("shadow",GetEyeStyle(p.eyeStyle),p.eyeMakeup > 0.001f ? 1.0f : 0.0f);
        pigment("lens",GetContactShade(p.contactShade),p.contactLens);
        prog->SetUniformValue("lipFinish",p.lipFinish);
        prog->SetUniformValue("teeth",p.whitenTeeth*open);
        prog->SetUniformValue("contour",p.contour);
        prog->SetUniformValue("noseFlush",style == 1 ? 1.0f : 0.0f);
        prog->SetUniformValue("inkScale",std::max(0.05f,p.eyeMakeup));
        prog->SetUniformValue("brownLiner",EyeRecipeFor(p.eyeStyle).brown);
        prog->SetUniformValue("brightEye",p.brightEye);
        prog->SetUniformValue("darkCircle",p.darkCircle);
        prog->SetUniformValue("nasolabial",p.nasolabial);
        SetRetouch(prog,face,p);
    });
}
