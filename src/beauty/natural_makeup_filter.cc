// ------------------------------------------------------------------
// natural_makeup_filter.cc
// ------------------------------------------------------------------
#include "beauty/natural_makeup_filter.h"

#include <gpupixel/gpupixel.h>

#include "core/gpupixel_context.h"
#include "core/gpupixel_program.h"

#include <algorithm>
#include <cmath>

const LipShade& GetLipShade(int index) {
    static const LipShade kShades[kLipShadeCount] = {
        {"自然豆沙", 0.74f, 0.36f, 0.42f},
        {"活力珊瑚", 0.86f, 0.42f, 0.38f},
        {"元气橘粉", 0.88f, 0.48f, 0.40f},
        {"丝绒正红", 0.72f, 0.16f, 0.22f},
        {"温柔奶茶", 0.76f, 0.48f, 0.42f},
        {"显白莓果", 0.66f, 0.20f, 0.38f},
    };
    if (index < 0 || index >= kLipShadeCount) return kShades[0];
    return kShades[index];
}

const char* BlushStyleNameZh(int index) {
    static const char* const kNames[kBlushStyleCount] = {
        "元气苹果肌",
        "微醺日系",
        "氛围修容",
    };
    if (index < 0 || index >= kBlushStyleCount) return kNames[0];
    return kNames[index];
}

const LipShade& GetEyeshadowShade(int index) {
    static const LipShade kShades[kEyeshadowShadeCount] = {
        {"大地棕", 0.54f, 0.37f, 0.28f},
        {"蜜桃粉", 0.84f, 0.50f, 0.50f},
        {"玫瑰金", 0.78f, 0.46f, 0.48f},
        {"轻烟熏", 0.38f, 0.32f, 0.36f},
    };
    if (index < 0 || index >= kEyeshadowShadeCount) return kShades[0];
    return kShades[index];
}

namespace {

// Official MediaPipe 468 outer-lip contour (20 pts) & inner-mouth opening (12 pts).
constexpr int kOuterLipIds[20] = {61,  185, 40,  39,  37,  0,   267, 269, 270, 409,
                                  291, 375, 321, 405, 314, 17,  84,  181, 91,  146};
constexpr int kInnerLipIds[12] = {78, 191, 80, 82, 13, 312, 310, 308, 324, 317, 14, 87};
// Official MediaPipe 468 eyebrow contours (10 pts each, closed loop).
constexpr int kBrowLIds[10] = {70, 63, 105, 66, 107, 55, 65, 52, 53, 46};
constexpr int kBrowRIds[10] = {300, 293, 334, 296, 336, 285, 295, 282, 283, 276};

// Single-pass GLSL 1.20 (NEVER write `precision`!).
const char* kNaturalMakeupFragmentShader = R"(
    varying vec2 textureCoordinate;
    uniform sampler2D inputImageTexture;

    uniform float makeupActive;
    uniform float aspect;
    uniform float weight;  // 0..1 smoothed presence & yaw gate

    // Lipstick + Teeth whitening
    uniform float lipstick;
    uniform float whitenTeeth;
    uniform float lipR;
    uniform float lipG;
    uniform float lipB;
    uniform float mouthOpen;    // 0..1 normalised vertical mouth aperture
    uniform float lipFeather;   // aspect-space edge softness
    uniform vec4 lipBox;        // (minX, minY, maxX, maxY) in raw uv for fast reject
    uniform float outerLip[40]; // 20 x (x*aspect, y)
    uniform float innerLip[24]; // 12 x (x*aspect, y)

    // Blusher
    uniform float blusher;
    uniform float blushR;
    uniform float blushG;
    uniform float blushB;
    uniform vec4 cheekL;  // (cx, cy, rx, ry) in aspect-scaled space
    uniform vec4 cheekR;
    uniform float cheekAngleL;
    uniform float cheekAngleR;

    // Bright eye
    uniform float brightEye;
    uniform vec4 eyeL;    // (cx, cy, rx, ry) in aspect-scaled space
    uniform vec4 eyeR;
    uniform float eyeAngleL;
    uniform float eyeAngleR;

    // Dark-circle under-eye concealer
    uniform float darkCircle;
    uniform vec4 dcL;
    uniform vec4 dcR;
    uniform float dcAngleL;
    uniform float dcAngleR;

    // Nasolabial fold shadow lift
    uniform float nasolabial;
    uniform vec4 nlL;
    uniform vec4 nlR;
    uniform float nlAngleL;
    uniform float nlAngleR;

    // Natural eyebrow fill (10-pt polygons + AABB fast reject)
    uniform float eyebrow;
    uniform float browFeather;
    uniform vec4 browBox;
    uniform float browL[20];
    uniform float browR[20];

    // Natural upper-eyelid eyeshadow (4 shades, excludes eyeball & dark rims)
    uniform float eyeshadow;
    uniform float esR;
    uniform float esG;
    uniform float esB;
    uniform vec4 esL;
    uniform vec4 esR_el;

    // Exact signed distance to a 20-vertex polygon (negative = inside).
    float sdPoly20(vec2 p) {
        vec2 v0 = vec2(outerLip[0], outerLip[1]);
        float d = dot(p - v0, p - v0);
        float s = 1.0;
        vec2 prev = vec2(outerLip[38], outerLip[39]);
        for (int i = 0; i < 20; ++i) {
            vec2 curr = vec2(outerLip[i * 2], outerLip[i * 2 + 1]);
            vec2 e = prev - curr;
            vec2 w = p - curr;
            vec2 b = w - e * clamp(dot(w, e) / max(dot(e, e), 1e-8), 0.0, 1.0);
            d = min(d, dot(b, b));
            bool c1 = (p.y >= curr.y);
            bool c2 = (p.y < prev.y);
            bool c3 = (e.x * w.y > e.y * w.x);
            if ((c1 && c2 && c3) || (!c1 && !c2 && !c3)) s = -s;
            prev = curr;
        }
        return s * sqrt(d);
    }

    // Exact signed distance to a 12-vertex inner mouth polygon (negative = inside).
    float sdPoly12(vec2 p) {
        vec2 v0 = vec2(innerLip[0], innerLip[1]);
        float d = dot(p - v0, p - v0);
        float s = 1.0;
        vec2 prev = vec2(innerLip[22], innerLip[23]);
        for (int i = 0; i < 12; ++i) {
            vec2 curr = vec2(innerLip[i * 2], innerLip[i * 2 + 1]);
            vec2 e = prev - curr;
            vec2 w = p - curr;
            vec2 b = w - e * clamp(dot(w, e) / max(dot(e, e), 1e-8), 0.0, 1.0);
            d = min(d, dot(b, b));
            bool c1 = (p.y >= curr.y);
            bool c2 = (p.y < prev.y);
            bool c3 = (e.x * w.y > e.y * w.x);
            if ((c1 && c2 && c3) || (!c1 && !c2 && !c3)) s = -s;
            prev = curr;
        }
        return s * sqrt(d);
    }

    float sdPoly10L(vec2 p) {
        vec2 v0 = vec2(browL[0], browL[1]);
        float d = dot(p - v0, p - v0);
        float s = 1.0;
        vec2 prev = vec2(browL[18], browL[19]);
        for (int i = 0; i < 10; ++i) {
            vec2 curr = vec2(browL[i * 2], browL[i * 2 + 1]);
            vec2 e = prev - curr;
            vec2 w = p - curr;
            vec2 b = w - e * clamp(dot(w, e) / max(dot(e, e), 1e-8), 0.0, 1.0);
            d = min(d, dot(b, b));
            bool c1 = (p.y >= curr.y);
            bool c2 = (p.y < prev.y);
            bool c3 = (e.x * w.y > e.y * w.x);
            if ((c1 && c2 && c3) || (!c1 && !c2 && !c3)) s = -s;
            prev = curr;
        }
        return s * sqrt(d);
    }

    float sdPoly10R(vec2 p) {
        vec2 v0 = vec2(browR[0], browR[1]);
        float d = dot(p - v0, p - v0);
        float s = 1.0;
        vec2 prev = vec2(browR[18], browR[19]);
        for (int i = 0; i < 10; ++i) {
            vec2 curr = vec2(browR[i * 2], browR[i * 2 + 1]);
            vec2 e = prev - curr;
            vec2 w = p - curr;
            vec2 b = w - e * clamp(dot(w, e) / max(dot(e, e), 1e-8), 0.0, 1.0);
            d = min(d, dot(b, b));
            bool c1 = (p.y >= curr.y);
            bool c2 = (p.y < prev.y);
            bool c3 = (e.x * w.y > e.y * w.x);
            if ((c1 && c2 && c3) || (!c1 && !c2 && !c3)) s = -s;
            prev = curr;
        }
        return s * sqrt(d);
    }

    float tiltedEllipse(vec2 p, vec4 el, float ang) {
        vec2 d = p - el.xy;
        float ca = cos(ang), sa = sin(ang);
        vec2 r = vec2(ca * d.x + sa * d.y, -sa * d.x + ca * d.y);
        return length(vec2(r.x / max(el.z, 0.002), r.y / max(el.w, 0.002)));
    }

    vec3 softLight(vec3 base, vec3 blend) {
        return mix(base - (1.0 - 2.0 * blend) * base * (1.0 - base),
                   base + (2.0 * blend - 1.0) * (sqrt(max(base, vec3(0.0001))) - base),
                   step(vec3(0.5), blend));
    }

    void main() {
        vec4 col = texture2D(inputImageTexture, textureCoordinate);
        if (makeupActive < 0.5 || weight <= 0.01) {
            gl_FragColor = col;
            return;
        }

        vec3 rgb = col.rgb;
        vec2 uv = textureCoordinate;
        vec2 ap = vec2(uv.x * aspect, uv.y);

        // ---- 1. Exact-polygon Lipstick & Open-Mouth Teeth Whitening ----
        if ((lipstick > 0.001 || whitenTeeth > 0.001) &&
            uv.x >= lipBox.x && uv.x <= lipBox.z &&
            uv.y >= lipBox.y && uv.y <= lipBox.w) {
            float sdOut = sdPoly20(ap);
            float fOut = max(lipFeather, 0.002);
            float outerMask = smoothstep(fOut, -fOut * 0.6, sdOut);

            if (outerMask > 0.001) {
                float sdIn = sdPoly12(ap);
                // When mouth is closed, don't cut out a gap inside the lip seal.
                float openGate = smoothstep(0.035, 0.11, mouthOpen);
                float innerMask = smoothstep(fOut * 0.55, -fOut * 0.45, sdIn) * openGate;
                float lipMask = outerMask * (1.0 - innerMask);

                if (lipstick > 0.001 && lipMask > 0.001) {
                    vec3 shade = vec3(lipR, lipG, lipB);
                    // Natural translucent lip tint: soft-feathered edge + luminance/crease
                    // preservation + glossy highlight keep so it never looks like flat paint.
                    float l = dot(rgb, vec3(0.299, 0.587, 0.114));
                    vec3 mulBlend = rgb * mix(vec3(1.0), shade * 1.32, 0.62);
                    vec3 tinted = mix(mulBlend, softLight(rgb, shade), 0.55);
                    float softMask = lipMask * lipMask * (3.0 - 2.0 * lipMask);
                    float specKeep = smoothstep(0.55, 0.88, l) * 0.45;
                    float alpha = softMask * lipstick * weight * 0.50 * (1.0 - specKeep);
                    rgb = mix(rgb, clamp(tinted, 0.0, 1.0), alpha);
                }

                if (whitenTeeth > 0.001 && innerMask > 0.01) {
                    float l = dot(rgb, vec3(0.299, 0.587, 0.114));
                    float mx = max(rgb.r, max(rgb.g, rgb.b));
                    float mn = min(rgb.r, min(rgb.g, rgb.b));
                    float sat = mx - mn;
                    // Target bright/warm teeth pixels; ignore dark mouth interior & red tongue.
                    float toothMask = smoothstep(0.32, 0.58, l) *
                                      (1.0 - smoothstep(0.18, 0.40, sat)) *
                                      smoothstep(-0.02, 0.08, rgb.r - rgb.b);
                    float tw = innerMask * toothMask * whitenTeeth * weight;
                    if (tw > 0.001) {
                        vec3 bright = mix(rgb, vec3(l * 1.06 + 0.05), 0.55);
                        bright.b = clamp(bright.b + 0.045, 0.0, 1.0);
                        rgb = mix(rgb, clamp(bright, 0.0, 1.0), tw * 0.72);
                    }
                }
            }
        }

        // ---- 2. Skin-gated Natural Blusher ----
        if (blusher > 0.001) {
            float dL = tiltedEllipse(ap, cheekL, cheekAngleL);
            float dR = tiltedEllipse(ap, cheekR, cheekAngleR);
            float mL = smoothstep(1.0, 0.0, dL);
            float mR = smoothstep(1.0, 0.0, dR);
            // Airy cubic falloff eliminates any visible outer circle edge.
            float m = max(mL * mL * mL, mR * mR * mR);
            if (m > 0.001) {
                float l = dot(rgb, vec3(0.299, 0.587, 0.114));
                // Skin warmth + brightness gate prevents tinting dark hair/glasses/whiteboard.
                float skinGate = smoothstep(-0.02, 0.08, rgb.r - rgb.b) *
                                 smoothstep(0.14, 0.34, l) *
                                 (1.0 - smoothstep(0.84, 0.96, l));
                vec3 bCol = vec3(blushR, blushG, blushB);
                vec3 bl = mix(rgb * mix(vec3(1.0), bCol * 1.18, 0.65), softLight(rgb, bCol), 0.56);
                float alpha = m * skinGate * blusher * weight * 0.62;
                rgb = mix(rgb, clamp(bl, 0.0, 1.0), alpha);
            }
        }

        // ---- 3. Elliptical Aperture Bright Eye ----
        if (brightEye > 0.001) {
            float eL = tiltedEllipse(ap, eyeL, eyeAngleL);
            float eR = tiltedEllipse(ap, eyeR, eyeAngleR);
            float mL = smoothstep(1.0, 0.15, eL);
            float mR = smoothstep(1.0, 0.15, eR);
            float em = max(mL, mR);
            if (em > 0.001) {
                float l = dot(rgb, vec3(0.299, 0.587, 0.114));
                // Subtle sclera brightening + crisp iris catchlight boost.
                vec3 lifted = rgb + (vec3(1.0) - rgb) * (0.22 * smoothstep(0.20, 0.70, l));
                lifted = (lifted - vec3(0.45)) * (1.0 + 0.24 * brightEye) + vec3(0.45);
                rgb = mix(rgb, clamp(lifted, 0.0, 1.0), em * brightEye * weight * 0.72);
            }
        }

        // ---- 4. Under-eye Dark Circle Concealer (shadow + cool-cast lift) ----
        if (darkCircle > 0.001) {
            float dL = tiltedEllipse(ap, dcL, dcAngleL);
            float dR = tiltedEllipse(ap, dcR, dcAngleR);
            float mL = smoothstep(1.0, 0.0, dL);
            float mR = smoothstep(1.0, 0.0, dR);
            float m = max(mL * mL, mR * mR);
            if (m > 0.001) {
                float l = dot(rgb, vec3(0.299, 0.587, 0.114));
                // Exclude dark glasses rims/lashes (l<0.16) and bright highlights (l>0.86)
                float gate = smoothstep(0.16, 0.34, l) * (1.0 - smoothstep(0.62, 0.86, l)) *
                             smoothstep(-0.04, 0.06, rgb.r - rgb.b);
                float k = m * gate * darkCircle * weight * 0.36;
                vec3 lift = vec3(0.26, 0.21, 0.14) * k;
                rgb = clamp(rgb + lift * (1.0 - rgb * 0.45), 0.0, 1.0);
            }
        }

        // ---- 5. Nasolabial Fold Softening (strictly shadow-gated) ----
        if (nasolabial > 0.001) {
            float dL = tiltedEllipse(ap, nlL, nlAngleL);
            float dR = tiltedEllipse(ap, nlR, nlAngleR);
            float mL = smoothstep(1.0, 0.0, dL);
            float mR = smoothstep(1.0, 0.0, dR);
            float m = max(mL * mL, mR * mR);
            if (m > 0.001) {
                float l = dot(rgb, vec3(0.299, 0.587, 0.114));
                float gate = smoothstep(0.14, 0.32, l) * (1.0 - smoothstep(0.55, 0.80, l)) *
                             smoothstep(-0.02, 0.08, rgb.r - rgb.b);
                float k = m * gate * nasolabial * weight * 0.32;
                rgb = clamp(rgb + vec3(0.24, 0.20, 0.16) * k * (1.0 - rgb * 0.40), 0.0, 1.0);
            }
        }

        // ---- 6. Natural Eyebrow Definition (exact 10-pt polygons + AABB) ----
        if (eyebrow > 0.001 &&
            uv.x >= browBox.x && uv.x <= browBox.z &&
            uv.y >= browBox.y && uv.y <= browBox.w) {
            float sdB = min(sdPoly10L(ap), sdPoly10R(ap));
            float bf = max(browFeather, 0.003);
            float bm = smoothstep(bf, -bf * 0.5, sdB);
            if (bm > 0.001) {
                float l = dot(rgb, vec3(0.299, 0.587, 0.114));
                vec3 browTint = vec3(0.26, 0.21, 0.19);
                vec3 darkened = mix(rgb * mix(vec3(1.0), browTint * 2.1, 0.55),
                                    softLight(rgb, browTint), 0.45);
                float softBm = bm * bm * (3.0 - 2.0 * bm);
                float hairBias = 0.65 + 0.35 * (1.0 - smoothstep(0.25, 0.65, l));
                float alpha = softBm * eyebrow * weight * 0.46 * hairBias;
                rgb = mix(rgb, clamp(darkened, 0.0, 1.0), alpha);
            }
        }

        // ---- 7. Natural Upper-Eyelid Eyeshadow (protects eyeball & glasses) ----
        if (eyeshadow > 0.001) {
            float dL = tiltedEllipse(ap, esL, eyeAngleL);
            float dR = tiltedEllipse(ap, esR_el, eyeAngleR);
            float mL = smoothstep(1.0, 0.05, dL);
            float mR = smoothstep(1.0, 0.05, dR);
            // Cut out the open eye aperture so eyeshadow never tints sclera/iris.
            float eOutL = smoothstep(0.62, 1.02, tiltedEllipse(ap, eyeL, eyeAngleL));
            float eOutR = smoothstep(0.62, 1.02, tiltedEllipse(ap, eyeR, eyeAngleR));
            float em = max(mL * mL * eOutL, mR * mR * eOutR);
            if (em > 0.001) {
                float l = dot(rgb, vec3(0.299, 0.587, 0.114));
                float skinGate = smoothstep(0.16, 0.34, l) * (1.0 - smoothstep(0.84, 0.96, l));
                vec3 esCol = vec3(esR, esG, esB);
                vec3 tinted = mix(rgb * mix(vec3(1.0), esCol * 1.25, 0.65),
                                  softLight(rgb, esCol), 0.52);
                float alpha = em * skinGate * eyeshadow * weight * 0.56;
                rgb = mix(rgb, clamp(tinted, 0.0, 1.0), alpha);
            }
        }

        gl_FragColor = vec4(clamp(rgb, 0.0, 1.0), col.a);
    }
)";

}  // namespace

bool NaturalMakeupFilter::Init(const std::string& name) {
    bool ok = false;
    gpupixel::GPUPixelContext::GetInstance()->SyncRunWithContext([&] {
        filter_ = gpupixel::Filter::CreateWithFragmentShaderString(kNaturalMakeupFragmentShader);
        if (filter_) {
            filter_->SetFilterClassName(name);
            ok = true;
        }
    });
    if (!ok) filter_.reset();
    return ok;
}

void NaturalMakeupFilter::Shutdown() {
    if (!filter_) return;
    auto f = filter_;
    filter_.reset();
    gpupixel::GPUPixelContext::GetInstance()->SyncRunWithContext([&] { f.reset(); });
}

void NaturalMakeupFilter::SetImageSize(int width, int height) {
    if (width > 0 && height > 0) {
        width_ = width;
        height_ = height;
    }
}

void NaturalMakeupFilter::Update(const FaceLandmarks& lm, const TransformParams& xf,
                                 const NaturalMakeupParams& p) {
    if (!filter_) return;
    const bool want = p.lipstick > 0.001f || p.blusher > 0.001f || p.eyeshadow > 0.001f ||
                      p.brightEye > 0.001f || p.whitenTeeth > 0.001f || p.darkCircle > 0.001f ||
                      p.nasolabial > 0.001f || p.eyebrow > 0.001f;
    const bool active = want && lm.valid && lm.weight > 0.015f;

    if (!active) {
        if (wasActive_) {
            wasActive_ = false;
            gpupixel::GPUPixelContext::GetInstance()->SyncRunWithContext([&] {
                gpupixel::GPUPixelGLProgram* prog = filter_->GetGlProgram();
                if (prog) prog->SetUniformValue("makeupActive", 0.0f);
            });
        }
        return;
    }
    wasActive_ = true;

    const float aspect = (float)width_ / (float)std::max(1, height_);
    auto pt = [&](int id, float& ox, float& oy) {
        ox = lm.pts[id * 2 + 0];
        oy = lm.pts[id * 2 + 1];
        TransformFilter::MapPointForward(xf, aspect, ox, oy);
    };

    // ---- 1. Lip polygon contours (aspect-scaled) + fast AABB ----
    float outerArr[40];
    float innerArr[24];
    float minX = 1.0f, minY = 1.0f, maxX = 0.0f, maxY = 0.0f;
    for (int i = 0; i < 20; ++i) {
        float x = 0.0f, y = 0.0f;
        pt(kOuterLipIds[i], x, y);
        outerArr[i * 2 + 0] = x * aspect;
        outerArr[i * 2 + 1] = y;
        if (x < minX) minX = x;
        if (x > maxX) maxX = x;
        if (y < minY) minY = y;
        if (y > maxY) maxY = y;
    }
    for (int i = 0; i < 12; ++i) {
        float x = 0.0f, y = 0.0f;
        pt(kInnerLipIds[i], x, y);
        innerArr[i * 2 + 0] = x * aspect;
        innerArr[i * 2 + 1] = y;
    }

    float l61x, l61y, l291x, l291y, l13x, l13y, l14x, l14y;
    pt(61, l61x, l61y);
    pt(291, l291x, l291y);
    pt(13, l13x, l13y);
    pt(14, l14x, l14y);
    const float lipW = std::hypot((l291x - l61x) * aspect, l291y - l61y);
    const float mouthGap = std::hypot((l14x - l13x) * aspect, l14y - l13y);
    const float mouthOpen = (lipW > 0.005f) ? (mouthGap / lipW) : 0.0f;
    const float lipFeather = std::max(0.004f, lipW * 0.068f);
    const float padX = lipFeather * 2.5f / aspect;
    const float padY = lipFeather * 2.5f;

    // ---- 2. Eye ellipses (left & right) ----
    auto buildEye = [&](int c0, int c1, int top, int bot, float out[4], float& ang) {
        float x0, y0, x1, y1, xt, yt, xb, yb;
        pt(c0, x0, y0);
        pt(c1, x1, y1);
        pt(top, xt, yt);
        pt(bot, xb, yb);
        const float cx = (x0 + x1 + xt + xb) * 0.25f * aspect;
        const float cy = (y0 + y1 + yt + yb) * 0.25f;
        const float dx = (x1 - x0) * aspect;
        const float dy = (y1 - y0);
        const float rx = std::max(0.006f, std::hypot(dx, dy) * 0.56f);
        const float ry = std::max(0.004f, std::hypot((xb - xt) * aspect, yb - yt) * 0.72f);
        out[0] = cx;
        out[1] = cy;
        out[2] = rx;
        out[3] = ry;
        ang = std::atan2(dy, dx);
    };
    float eyeLArr[4], eyeRArr[4];
    float eyeAngL = 0.0f, eyeAngR = 0.0f;
    buildEye(33, 133, 159, 145, eyeLArr, eyeAngL);
    buildEye(362, 263, 386, 374, eyeRArr, eyeAngR);

    // ---- 3. Cheek ellipses (3 styles) ----
    float iod = std::hypot(eyeRArr[0] - eyeLArr[0], eyeRArr[1] - eyeLArr[1]);
    if (iod < 0.02f) iod = 0.10f;
    float blushR = 0.95f, blushG = 0.48f, blushB = 0.52f;
    float cLArr[4], cRArr[4];
    float cAngL = 0.0f, cAngR = 0.0f;
    auto avgPt = [&](std::initializer_list<int> ids, float& ax, float& ay) {
        ax = ay = 0.0f;
        for (int id : ids) {
            float tx, ty;
            pt(id, tx, ty);
            ax += tx * aspect;
            ay += ty;
        }
        const float n = (float)ids.size();
        ax /= n;
        ay /= n;
    };
    const float faceAng = std::atan2(eyeRArr[1] - eyeLArr[1], eyeRArr[0] - eyeLArr[0]);
    if (p.blushStyle == 1) {
        // 微醺日系: higher & horizontally wider flush right under eyes
        blushR = 0.94f; blushG = 0.44f; blushB = 0.54f;
        avgPt({117, 118, 119, 50}, cLArr[0], cLArr[1]);
        avgPt({346, 347, 348, 280}, cRArr[0], cRArr[1]);
        cLArr[2] = cRArr[2] = iod * 0.42f;
        cLArr[3] = cRArr[3] = iod * 0.24f;
        cAngL = cAngR = faceAng;
    } else if (p.blushStyle == 2) {
        // 氛围修容: outer cheekbone warm terracotta sculpt
        blushR = 0.84f; blushG = 0.48f; blushB = 0.40f;
        avgPt({123, 50, 205, 187}, cLArr[0], cLArr[1]);
        avgPt({352, 280, 425, 411}, cRArr[0], cRArr[1]);
        cLArr[2] = cRArr[2] = iod * 0.40f;
        cLArr[3] = cRArr[3] = iod * 0.26f;
        const float mirrorSign = (eyeRArr[0] >= eyeLArr[0]) ? 1.0f : -1.0f;
        cAngL = faceAng - 0.35f * mirrorSign;
        cAngR = faceAng + 0.35f * mirrorSign;
    } else {
        // 元气苹果肌: soft natural apple cheeks
        blushR = 0.94f; blushG = 0.48f; blushB = 0.52f;
        avgPt({118, 50, 205, 101}, cLArr[0], cLArr[1]);
        avgPt({347, 280, 425, 330}, cRArr[0], cRArr[1]);
        cLArr[2] = cRArr[2] = iod * 0.36f;
        cLArr[3] = cRArr[3] = iod * 0.30f;
        cAngL = cAngR = faceAng;
    }

    // ---- 4. Under-eye Dark Circle ellipses (below eyelashes) ----
    float dcLArr[4], dcRArr[4];
    avgPt({117, 118, 119, 120, 23, 24}, dcLArr[0], dcLArr[1]);
    avgPt({346, 347, 348, 349, 253, 254}, dcRArr[0], dcRArr[1]);
    dcLArr[2] = std::max(0.010f, eyeLArr[2] * 1.05f);
    dcLArr[3] = std::max(0.006f, eyeLArr[2] * 0.44f);
    dcRArr[2] = std::max(0.010f, eyeRArr[2] * 1.05f);
    dcRArr[3] = std::max(0.006f, eyeRArr[2] * 0.44f);

    // ---- 5. Nasolabial fold tilted capsules ----
    auto buildFold = [&](int topId, int botId, std::initializer_list<int> mids, float out[4],
                         float& ang) {
        avgPt(mids, out[0], out[1]);
        float tx, ty, bx, by;
        pt(topId, tx, ty);
        pt(botId, bx, by);
        const float dx = (bx - tx) * aspect;
        const float dy = (by - ty);
        const float len = std::max(0.015f, std::hypot(dx, dy));
        out[2] = len * 0.62f;
        out[3] = len * 0.25f;
        ang = std::atan2(dy, dx);
    };
    float nlLArr[4], nlRArr[4];
    float nlAngL = 0.0f, nlAngR = 0.0f;
    buildFold(205, 212, {205, 206, 216, 212}, nlLArr, nlAngL);
    buildFold(425, 432, {425, 426, 436, 432}, nlRArr, nlAngR);

    // ---- 6. Eyebrow 10-pt polygons + combined AABB ----
    float browLArr[20], browRArr[20];
    float bMinX = 1.0f, bMinY = 1.0f, bMaxX = 0.0f, bMaxY = 0.0f;
    for (int i = 0; i < 10; ++i) {
        float x = 0.0f, y = 0.0f;
        pt(kBrowLIds[i], x, y);
        browLArr[i * 2 + 0] = x * aspect;
        browLArr[i * 2 + 1] = y;
        if (x < bMinX) bMinX = x;
        if (x > bMaxX) bMaxX = x;
        if (y < bMinY) bMinY = y;
        if (y > bMaxY) bMaxY = y;

        pt(kBrowRIds[i], x, y);
        browRArr[i * 2 + 0] = x * aspect;
        browRArr[i * 2 + 1] = y;
        if (x < bMinX) bMinX = x;
        if (x > bMaxX) bMaxX = x;
        if (y < bMinY) bMinY = y;
        if (y > bMaxY) bMaxY = y;
    }
    const float browFeather = std::max(0.003f, iod * 0.032f);
    const float bPadX = browFeather * 2.5f / aspect;
    const float bPadY = browFeather * 2.5f;

    // ---- 7. Upper-eyelid eyeshadow ellipses ----
    float esLArr[4], esRArr[4];
    avgPt({247, 30, 29, 27, 28, 56, 159}, esLArr[0], esLArr[1]);
    avgPt({467, 260, 259, 257, 258, 286, 386}, esRArr[0], esRArr[1]);
    esLArr[2] = std::max(0.012f, eyeLArr[2] * 1.15f);
    esLArr[3] = std::max(0.007f, eyeLArr[2] * 0.48f);
    esRArr[2] = std::max(0.012f, eyeRArr[2] * 1.15f);
    esRArr[3] = std::max(0.007f, eyeRArr[2] * 0.48f);

    const LipShade& shade = GetLipShade(p.lipShade);
    const LipShade& esShade = GetEyeshadowShade(p.eyeshadowShade);

    gpupixel::GPUPixelContext::GetInstance()->SyncRunWithContext([&] {
        gpupixel::GPUPixelGLProgram* prog = filter_->GetGlProgram();
        if (!prog) return;
        prog->SetUniformValue("makeupActive", 1.0f);
        prog->SetUniformValue("aspect", aspect);
        prog->SetUniformValue("weight", lm.weight);
        prog->SetUniformValue("lipstick", p.lipstick);
        prog->SetUniformValue("whitenTeeth", p.whitenTeeth);
        prog->SetUniformValue("lipR", shade.r);
        prog->SetUniformValue("lipG", shade.g);
        prog->SetUniformValue("lipB", shade.b);
        prog->SetUniformValue("mouthOpen", mouthOpen);
        prog->SetUniformValue("lipFeather", lipFeather);
        prog->SetUniformValue("lipBox", minX - padX, minY - padY, maxX + padX, maxY + padY);
        prog->SetUniformValue("outerLip", outerArr, 40);
        prog->SetUniformValue("innerLip", innerArr, 24);
        prog->SetUniformValue("blusher", p.blusher);
        prog->SetUniformValue("blushR", blushR);
        prog->SetUniformValue("blushG", blushG);
        prog->SetUniformValue("blushB", blushB);
        prog->SetUniformValue("cheekL", cLArr[0], cLArr[1], cLArr[2], cLArr[3]);
        prog->SetUniformValue("cheekR", cRArr[0], cRArr[1], cRArr[2], cRArr[3]);
        prog->SetUniformValue("cheekAngleL", cAngL);
        prog->SetUniformValue("cheekAngleR", cAngR);
        prog->SetUniformValue("brightEye", p.brightEye);
        prog->SetUniformValue("eyeL", eyeLArr[0], eyeLArr[1], eyeLArr[2], eyeLArr[3]);
        prog->SetUniformValue("eyeR", eyeRArr[0], eyeRArr[1], eyeRArr[2], eyeRArr[3]);
        prog->SetUniformValue("eyeAngleL", eyeAngL);
        prog->SetUniformValue("eyeAngleR", eyeAngR);
        prog->SetUniformValue("darkCircle", p.darkCircle);
        prog->SetUniformValue("dcL", dcLArr[0], dcLArr[1], dcLArr[2], dcLArr[3]);
        prog->SetUniformValue("dcR", dcRArr[0], dcRArr[1], dcRArr[2], dcRArr[3]);
        prog->SetUniformValue("dcAngleL", eyeAngL);
        prog->SetUniformValue("dcAngleR", eyeAngR);
        prog->SetUniformValue("nasolabial", p.nasolabial);
        prog->SetUniformValue("nlL", nlLArr[0], nlLArr[1], nlLArr[2], nlLArr[3]);
        prog->SetUniformValue("nlR", nlRArr[0], nlRArr[1], nlRArr[2], nlRArr[3]);
        prog->SetUniformValue("nlAngleL", nlAngL);
        prog->SetUniformValue("nlAngleR", nlAngR);
        prog->SetUniformValue("eyebrow", p.eyebrow);
        prog->SetUniformValue("browFeather", browFeather);
        prog->SetUniformValue("browBox", bMinX - bPadX, bMinY - bPadY, bMaxX + bPadX,
                              bMaxY + bPadY);
        prog->SetUniformValue("browL", browLArr, 20);
        prog->SetUniformValue("browR", browRArr, 20);
        prog->SetUniformValue("eyeshadow", p.eyeshadow);
        prog->SetUniformValue("esR", esShade.r);
        prog->SetUniformValue("esG", esShade.g);
        prog->SetUniformValue("esB", esShade.b);
        prog->SetUniformValue("esL", esLArr[0], esLArr[1], esLArr[2], esLArr[3]);
        prog->SetUniformValue("esR_el", esRArr[0], esRArr[1], esRArr[2], esRArr[3]);
    });
}
