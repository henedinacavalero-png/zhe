// ------------------------------------------------------------------
// natural_makeup_filter.cc - Single-pass GPU Makeup Engine v2
// ------------------------------------------------------------------
#include "beauty/natural_makeup_filter.h"

#include <gpupixel/gpupixel.h>

#include "core/gpupixel_context.h"
#include "core/gpupixel_program.h"

#include <algorithm>
#include <cmath>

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

const LipShade& GetEyeshadowShade(int index) {
    static const LipShade kShades[kEyeshadowShadeCount] = {
        {"大地奶咖", 0.56f, 0.39f, 0.30f},
        {"纯欲蜜桃", 0.86f, 0.52f, 0.52f},
        {"玫瑰碎金", 0.78f, 0.45f, 0.49f},
        {"日落橘棕", 0.82f, 0.46f, 0.32f},
        {"温柔芋紫", 0.64f, 0.48f, 0.66f},
        {"轻甜烟熏", 0.40f, 0.33f, 0.38f},
    };
    if (index < 0 || index >= kEyeshadowShadeCount) return kShades[0];
    return kShades[index];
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

// Official MediaPipe 468 outer-lip contour (20 pts) & inner-mouth opening (12 pts).
constexpr int kOuterLipIds[20] = {61,  185, 40,  39,  37,  0,   267, 269, 270, 409,
                                  291, 375, 321, 405, 314, 17,  84,  181, 91,  146};
constexpr int kInnerLipIds[12] = {78, 191, 80, 82, 13, 312, 310, 308, 324, 317, 14, 87};
// Official MediaPipe 468 eyebrow contours (10 pts each, closed loop).
constexpr int kBrowLIds[10] = {70, 63, 105, 66, 107, 55, 65, 52, 53, 46};
constexpr int kBrowRIds[10] = {300, 293, 334, 296, 336, 285, 295, 282, 283, 276};
// Upper lash curves (6 pts from inner corner -> outer corner, plus computed wing tip at idx 6).
constexpr int kLashLIds[6] = {133, 173, 158, 159, 161, 33};
constexpr int kLashRIds[6] = {362, 398, 385, 386, 388, 263};

// Single-pass GLSL 1.20 (NEVER write `precision` or reserved word `active`!).
const char* kNaturalMakeupFragmentShader = R"(
    varying vec2 textureCoordinate;
    uniform sampler2D inputImageTexture;

    uniform float makeupActive;
    uniform float aspect;
    uniform float weight;

    // 1. Lipstick (matte / gloss / bite gradient) + Teeth whitening
    uniform float lipstick;
    uniform int lipFinish;
    uniform float whitenTeeth;
    uniform float lipR;
    uniform float lipG;
    uniform float lipB;
    uniform float mouthOpen;
    uniform float lipFeather;
    uniform vec4 lipBox;
    uniform vec2 lipGlossCenter;  // lower-lip center highlight pos in aspect space
    uniform float outerLip[40];
    uniform float innerLip[24];

    // 2. Blusher (4 styles + optional subtle nose flush)
    uniform float blusher;
    uniform float blushNose;
    uniform float blushR;
    uniform float blushG;
    uniform float blushB;
    uniform vec4 cheekL;
    uniform vec4 cheekR;
    uniform vec4 cheekNose;
    uniform float cheekAngleL;
    uniform float cheekAngleR;

    // 3. 3D Contour & Nose-Bridge Highlight
    uniform float contour;
    uniform vec4 noseShadeL;
    uniform vec4 noseShadeR;
    uniform vec4 noseHi;
    uniform vec4 cheekContL;
    uniform vec4 cheekContR;
    uniform float noseAngle;

    // 4. Eye aperture + Bright Eye + Colored Contacts
    uniform float brightEye;
    uniform float contactLens;
    uniform float contactR;
    uniform float contactG;
    uniform float contactB;
    uniform vec4 eyeL;
    uniform vec4 eyeR;
    uniform float eyeAngleL;
    uniform float eyeAngleR;

    // 5. Under-eye Dark Circle & Nasolabial
    uniform float darkCircle;
    uniform vec4 dcL;
    uniform vec4 dcR;
    uniform float dcAngleL;
    uniform float dcAngleR;
    uniform float nasolabial;
    uniform vec4 nlL;
    uniform vec4 nlR;
    uniform float nlAngleL;
    uniform float nlAngleR;

    // 6. Eyebrow (4 colors)
    uniform float eyebrow;
    uniform float browRCol;
    uniform float browGCol;
    uniform float browBCol;
    uniform float browFeather;
    uniform vec4 browBox;
    uniform float browL[20];
    uniform float browR[20];

    // 7. Two-zone Gradient Eyeshadow (base + outer-V depth + pearl shimmer)
    uniform float eyeshadow;
    uniform float esR;
    uniform float esG;
    uniform float esB;
    uniform vec4 esL;
    uniform vec4 esR_el;
    uniform vec4 esOutL;
    uniform vec4 esOutR;

    // 8. Precision Upper Eyeliner (7-pt polyline per eye incl. soft wing)
    uniform float eyeliner;
    uniform float linerDark;  // 0=black, 1=soft brown
    uniform float linerWidth;
    uniform vec4 eyeBox;
    uniform float lashL[14];
    uniform float lashR[14];

    // 9. Aegyo-Sal (Lying Silkworm highlight pillow + soft shadow crease)
    uniform float aegyoSal;
    uniform vec4 aegyoHiL;
    uniform vec4 aegyoHiR;
    uniform vec4 aegyoShL;
    uniform vec4 aegyoShR;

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

    // Distance to 7-pt upper lash polyline with natural width tapering (thin inner -> fuller outer -> wing tip)
    float lashMaskL(vec2 p, float baseW) {
        float best = 0.0;
        for (int i = 0; i < 6; ++i) {
            vec2 a = vec2(lashL[i * 2], lashL[i * 2 + 1]);
            vec2 b = vec2(lashL[(i + 1) * 2], lashL[(i + 1) * 2 + 1]);
            vec2 ab = b - a;
            float t = clamp(dot(p - a, ab) / max(dot(ab, ab), 1e-8), 0.0, 1.0);
            float dist = length(p - (a + ab * t));
            float u = (float(i) + t) / 6.0;
            // Taper: slender at inner corner (u=0), richest near outer lash (u=0.78), sharp wing tip (u=1)
            float thick = baseW * (0.42 + 0.95 * smoothstep(0.0, 0.72, u)) * (1.0 - 0.80 * smoothstep(0.78, 1.0, u));
            float m = smoothstep(thick * 1.65, thick * 0.25, dist);
            best = max(best, m);
        }
        return best;
    }

    float lashMaskR(vec2 p, float baseW) {
        float best = 0.0;
        for (int i = 0; i < 6; ++i) {
            vec2 a = vec2(lashR[i * 2], lashR[i * 2 + 1]);
            vec2 b = vec2(lashR[(i + 1) * 2], lashR[(i + 1) * 2 + 1]);
            vec2 ab = b - a;
            float t = clamp(dot(p - a, ab) / max(dot(ab, ab), 1e-8), 0.0, 1.0);
            float dist = length(p - (a + ab * t));
            float u = (float(i) + t) / 6.0;
            float thick = baseW * (0.42 + 0.95 * smoothstep(0.0, 0.72, u)) * (1.0 - 0.80 * smoothstep(0.78, 1.0, u));
            float m = smoothstep(thick * 1.65, thick * 0.25, dist);
            best = max(best, m);
        }
        return best;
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

        // ---- 1. Exact-polygon Lipstick (3 finishes) & Teeth Whitening ----
        if ((lipstick > 0.001 || whitenTeeth > 0.001) &&
            uv.x >= lipBox.x && uv.x <= lipBox.z &&
            uv.y >= lipBox.y && uv.y <= lipBox.w) {
            float sdOut = sdPoly20(ap);
            float fOut = max(lipFeather, 0.002);
            float outerMask = smoothstep(fOut, -fOut * 0.6, sdOut);

            if (outerMask > 0.001) {
                float sdIn = sdPoly12(ap);
                float openGate = smoothstep(0.035, 0.11, mouthOpen);
                float innerMask = smoothstep(fOut * 0.55, -fOut * 0.45, sdIn) * openGate;
                float lipMask = outerMask * (1.0 - innerMask);

                if (lipstick > 0.001 && lipMask > 0.001) {
                    vec3 shade = vec3(lipR, lipG, lipB);
                    float l = dot(rgb, vec3(0.299, 0.587, 0.114));
                    vec3 mulBlend = rgb * mix(vec3(1.0), shade * 1.30, 0.64);
                    vec3 tinted = mix(mulBlend, softLight(rgb, shade), 0.56);
                    float softMask = lipMask * lipMask * (3.0 - 2.0 * lipMask);

                    // Finish modulation
                    float finishMul = 1.0;
                    if (lipFinish == 2) {
                        // 渐变咬唇: richer near inner seam, feathered soft outward
                        float innerProx = 1.0 - smoothstep(0.0, fOut * 3.8, max(sdIn, 0.0));
                        finishMul = 0.28 + 0.92 * innerProx;
                    }
                    float specKeep = smoothstep(0.58, 0.88, l) * (lipFinish == 1 ? 0.25 : 0.48);
                    float alpha = softMask * lipstick * weight * 0.56 * finishMul * (1.0 - specKeep);
                    rgb = mix(rgb, clamp(tinted, 0.0, 1.0), clamp(alpha, 0.0, 0.85));

                    if (lipFinish == 1) {
                        // 水光唇釉: juicy specular highlight gleam on lower-lip plump center
                        vec2 gd = (ap - lipGlossCenter) / vec2(max(fOut * 3.2, 0.006), max(fOut * 1.15, 0.003));
                        float glossSpot = exp(-dot(gd, gd) * 1.45) * softMask * smoothstep(0.20, 0.55, l);
                        rgb = clamp(rgb + vec3(0.32, 0.27, 0.26) * glossSpot * lipstick * weight, 0.0, 1.0);
                    }
                }

                if (whitenTeeth > 0.001 && innerMask > 0.01) {
                    float l = dot(rgb, vec3(0.299, 0.587, 0.114));
                    float mx = max(rgb.r, max(rgb.g, rgb.b));
                    float mn = min(rgb.r, min(rgb.g, rgb.b));
                    float sat = mx - mn;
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

        // ---- 2. 3D Contour & Nose-Bridge Highlight (Sculpted studio depth) ----
        if (contour > 0.001) {
            float l = dot(rgb, vec3(0.299, 0.587, 0.114));
            float skinGate = smoothstep(-0.03, 0.07, rgb.r - rgb.b) *
                             smoothstep(0.16, 0.34, l) *
                             (1.0 - smoothstep(0.86, 0.97, l));
            if (skinGate > 0.001) {
                float nsL = smoothstep(1.0, 0.0, tiltedEllipse(ap, noseShadeL, noseAngle));
                float nsR = smoothstep(1.0, 0.0, tiltedEllipse(ap, noseShadeR, noseAngle));
                float ccL = smoothstep(1.0, 0.0, tiltedEllipse(ap, cheekContL, cheekAngleL));
                float ccR = smoothstep(1.0, 0.0, tiltedEllipse(ap, cheekContR, cheekAngleR));
                float shMask = max(max(nsL * nsL, nsR * nsR), max(ccL * ccL, ccR * ccR) * 0.78);
                if (shMask > 0.001) {
                    vec3 taupe = vec3(0.46, 0.36, 0.31);
                    vec3 shaded = mix(rgb * mix(vec3(1.0), taupe * 1.38, 0.55), softLight(rgb, taupe), 0.48);
                    rgb = mix(rgb, clamp(shaded, 0.0, 1.0), shMask * skinGate * contour * weight * 0.42);
                }
                float hiM = smoothstep(1.0, 0.0, tiltedEllipse(ap, noseHi, noseAngle));
                hiM = hiM * hiM;
                if (hiM > 0.001) {
                    rgb = clamp(rgb + vec3(0.24, 0.21, 0.18) * hiM * skinGate * contour * weight * (1.0 - l * 0.55),
                                0.0, 1.0);
                }
            }
        }

        // ---- 3. Wide Airbrushed Natural Blusher (4 styles + eye avoidance) ----
        if (blusher > 0.001) {
            float dL = tiltedEllipse(ap, cheekL, cheekAngleL);
            float dR = tiltedEllipse(ap, cheekR, cheekAngleR);
            float gL = exp(-dL * dL * 2.35) * smoothstep(1.0, 0.08, dL);
            float gR = exp(-dR * dR * 2.35) * smoothstep(1.0, 0.08, dR);
            float m = max(gL, gR);
            if (blushNose > 0.5) {
                float dn = tiltedEllipse(ap, cheekNose, cheekAngleL);
                float gn = exp(-dn * dn * 2.60) * smoothstep(1.0, 0.10, dn);
                m = max(m, gn * 0.48);
            }
            if (m > 0.001) {
                float eSafeL = smoothstep(1.05, 1.55, tiltedEllipse(ap, eyeL, eyeAngleL));
                float eSafeR = smoothstep(1.05, 1.55, tiltedEllipse(ap, eyeR, eyeAngleR));
                m *= eSafeL * eSafeR;
                float l = dot(rgb, vec3(0.299, 0.587, 0.114));
                float skinGate = smoothstep(-0.02, 0.08, rgb.r - rgb.b) *
                                 smoothstep(0.14, 0.34, l) *
                                 (1.0 - smoothstep(0.84, 0.96, l));
                vec3 bCol = vec3(blushR, blushG, blushB);
                vec3 mulTint = rgb * mix(vec3(1.0), bCol * 1.12, 0.52);
                vec3 bl = mix(mulTint, softLight(rgb, bCol), 0.62);
                float alpha = m * skinGate * blusher * weight * 0.42;
                rgb = mix(rgb, clamp(bl, 0.0, 1.0), alpha);
            }
        }

        // ---- 4. Under-eye Dark Circle Concealer & Nasolabial ----
        if (darkCircle > 0.001) {
            float mL = smoothstep(1.0, 0.0, tiltedEllipse(ap, dcL, dcAngleL));
            float mR = smoothstep(1.0, 0.0, tiltedEllipse(ap, dcR, dcAngleR));
            float m = max(mL * mL, mR * mR);
            if (m > 0.001) {
                float l = dot(rgb, vec3(0.299, 0.587, 0.114));
                float gate = smoothstep(0.16, 0.34, l) * (1.0 - smoothstep(0.62, 0.86, l)) *
                             smoothstep(-0.04, 0.06, rgb.r - rgb.b);
                float k = m * gate * darkCircle * weight * 0.36;
                rgb = clamp(rgb + vec3(0.26, 0.21, 0.14) * k * (1.0 - rgb * 0.45), 0.0, 1.0);
            }
        }
        if (nasolabial > 0.001) {
            float mL = smoothstep(1.0, 0.0, tiltedEllipse(ap, nlL, nlAngleL));
            float mR = smoothstep(1.0, 0.0, tiltedEllipse(ap, nlR, nlAngleR));
            float m = max(mL * mL, mR * mR);
            if (m > 0.001) {
                float l = dot(rgb, vec3(0.299, 0.587, 0.114));
                float gate = smoothstep(0.14, 0.32, l) * (1.0 - smoothstep(0.55, 0.80, l)) *
                             smoothstep(-0.02, 0.08, rgb.r - rgb.b);
                float k = m * gate * nasolabial * weight * 0.32;
                rgb = clamp(rgb + vec3(0.24, 0.20, 0.16) * k * (1.0 - rgb * 0.40), 0.0, 1.0);
            }
        }

        // ---- 5. Eye Zone (Contacts, Bright Eye, 2-Zone Eyeshadow, Eyeliner, Aegyo-Sal) ----
)";
static const char* kNaturalMakeupFragmentShaderPart2 = R"(
        if ((brightEye > 0.001 || contactLens > 0.001 || eyeshadow > 0.001 ||
             eyeliner > 0.001 || aegyoSal > 0.001) &&
            uv.x >= eyeBox.x && uv.x <= eyeBox.z &&
            uv.y >= eyeBox.y && uv.y <= eyeBox.w) {
            float eL = tiltedEllipse(ap, eyeL, eyeAngleL);
            float eR = tiltedEllipse(ap, eyeR, eyeAngleR);

            // 5a. Colored Contact Lenses (iris disk inside open eye aperture, keeps catchlights!)
            if (contactLens > 0.001) {
                float irisRadL = max(0.004, eyeL.z * 0.46);
                float irisRadR = max(0.004, eyeR.z * 0.46);
                float dIrisL = length(ap - eyeL.xy) / irisRadL;
                float dIrisR = length(ap - eyeR.xy) / irisRadR;
                float apL = smoothstep(0.95, 0.65, eL);
                float apR = smoothstep(0.95, 0.65, eR);
                float iMaskL = smoothstep(1.02, 0.82, dIrisL) * apL;
                float iMaskR = smoothstep(1.02, 0.82, dIrisR) * apR;
                float dIris = (iMaskL >= iMaskR) ? dIrisL : dIrisR;
                float iMask = max(iMaskL, iMaskR);
                if (iMask > 0.01) {
                    float l = dot(rgb, vec3(0.299, 0.587, 0.114));
                    // Strictly dark-iris gated: never tints white sclera or bright catchlight!
                    float darkIrisGate = (1.0 - smoothstep(0.36, 0.62, l));
                    // Dark limbal ring at outer edge (0.72..0.98) + colored iris mid-ring (0.30..0.78)
                    float limbal = smoothstep(0.68, 0.92, dIris) * (1.0 - smoothstep(0.92, 1.02, dIris));
                    float ring = smoothstep(0.22, 0.44, dIris) * (1.0 - smoothstep(0.76, 0.96, dIris));
                    vec3 lensCol = vec3(contactR, contactG, contactB);
                    vec3 tinted = mix(rgb, mix(lensCol * (0.55 + 0.95 * l), lensCol, 0.35), ring * 0.78);
                    tinted = mix(tinted, tinted * 0.55, limbal * 0.70);
                    rgb = mix(rgb, clamp(tinted, 0.0, 1.0), iMask * darkIrisGate * contactLens * weight * 0.76);
                }
            }

            // 5b. Bright Eye (crisp sclera + iris catchlight)
            if (brightEye > 0.001) {
                float em = max(smoothstep(1.0, 0.15, eL), smoothstep(1.0, 0.15, eR));
                if (em > 0.001) {
                    float l = dot(rgb, vec3(0.299, 0.587, 0.114));
                    vec3 lifted = rgb + (vec3(1.0) - rgb) * (0.22 * smoothstep(0.20, 0.70, l));
                    lifted = (lifted - vec3(0.45)) * (1.0 + 0.24 * brightEye) + vec3(0.45);
                    rgb = mix(rgb, clamp(lifted, 0.0, 1.0), em * brightEye * weight * 0.72);
                }
            }

            // 5c. Two-zone Gradient Eyeshadow (base wash + deeper outer-V + subtle pearl lid glow)
            if (eyeshadow > 0.001) {
                float mL = smoothstep(1.0, 0.05, tiltedEllipse(ap, esL, eyeAngleL));
                float mR = smoothstep(1.0, 0.05, tiltedEllipse(ap, esR_el, eyeAngleR));
                float oL = smoothstep(1.0, 0.05, tiltedEllipse(ap, esOutL, eyeAngleL));
                float oR = smoothstep(1.0, 0.05, tiltedEllipse(ap, esOutR, eyeAngleR));
                float eOutL = smoothstep(0.68, 1.02, eL);
                float eOutR = smoothstep(0.68, 1.02, eR);
                float baseM = max(mL * mL * eOutL, mR * mR * eOutR);
                float outM = max(oL * oL * eOutL, oR * oR * eOutR);
                if (baseM > 0.001 || outM > 0.001) {
                    float l = dot(rgb, vec3(0.299, 0.587, 0.114));
                    float skinGate = smoothstep(0.16, 0.34, l) * (1.0 - smoothstep(0.84, 0.96, l));
                    vec3 esCol = vec3(esR, esG, esB);
                    vec3 deepCol = esCol * 0.68;
                    vec3 tinted = mix(rgb * mix(vec3(1.0), esCol * 1.24, 0.66), softLight(rgb, esCol), 0.54);
                    rgb = mix(rgb, clamp(tinted, 0.0, 1.0), baseM * skinGate * eyeshadow * weight * 0.54);
                    if (outM > 0.001) {
                        vec3 deepT = mix(rgb * mix(vec3(1.0), deepCol * 1.20, 0.65), softLight(rgb, deepCol), 0.50);
                        rgb = mix(rgb, clamp(deepT, 0.0, 1.0), outM * skinGate * eyeshadow * weight * 0.42);
                    }
                    // Subtle champagne pearl shimmer at center lid
                    float pearlM = max(mL * mL * mL * (1.0 - oL * 0.6) * eOutL,
                                       mR * mR * mR * (1.0 - oR * 0.6) * eOutR);
                    rgb = clamp(rgb + vec3(0.14, 0.12, 0.10) * pearlM * skinGate * eyeshadow * weight, 0.0, 1.0);
                }
            }

            // 5d. Aegyo-Sal (Natural tightly-hugged lower-lid sheen + subtle diffused crease)
            if (aegyoSal > 0.001) {
                float eOutL = smoothstep(0.88, 1.12, eL);
                float eOutR = smoothstep(0.88, 1.12, eR);
                float dhL = tiltedEllipse(ap, aegyoHiL, eyeAngleL);
                float dhR = tiltedEllipse(ap, aegyoHiR, eyeAngleR);
                float dsL = tiltedEllipse(ap, aegyoShL, eyeAngleL);
                float dsR = tiltedEllipse(ap, aegyoShR, eyeAngleR);
                float hL = exp(-dhL * dhL * 2.8) * smoothstep(1.0, 0.10, dhL) * eOutL;
                float hR = exp(-dhR * dhR * 2.8) * smoothstep(1.0, 0.10, dhR) * eOutR;
                float sL = exp(-dsL * dsL * 3.0) * smoothstep(1.0, 0.12, dsL) * eOutL;
                float sR = exp(-dsR * dsR * 3.0) * smoothstep(1.0, 0.12, dsR) * eOutR;
                float hiM = max(hL, hR);
                float shM = max(sL, sR) * (1.0 - hiM * 0.75);
                if (hiM > 0.001 || shM > 0.001) {
                    float l = dot(rgb, vec3(0.299, 0.587, 0.114));
                    float skinGate = smoothstep(0.16, 0.34, l) * (1.0 - smoothstep(0.84, 0.96, l));
                    float k = skinGate * aegyoSal * weight;
                    vec3 puff = rgb * (1.0 + 0.14 * hiM * k) +
                                vec3(0.055, 0.048, 0.042) * hiM * k * (1.0 - l * 0.55);
                    rgb = clamp(puff, 0.0, 1.0);
                    vec3 creaseCol = rgb * vec3(0.90, 0.85, 0.82);
                    rgb = mix(rgb, creaseCol, shM * k * 0.24);
                }
            }

            // 5e. Precision Upper Eyeliner (exact lash curve + subtle tapered outer wing)
            if (eyeliner > 0.001) {
                float lm = max(lashMaskL(ap, linerWidth), lashMaskR(ap, linerWidth));
                if (lm > 0.005) {
                    vec3 lCol = mix(vec3(0.08, 0.07, 0.08), vec3(0.24, 0.16, 0.13), linerDark);
                    float alpha = lm * eyeliner * weight * 0.78;
                    rgb = mix(rgb, lCol, alpha);
                }
            }
        }

        // ---- 6. Natural Feathered Eyebrow (4 brow colors) ----
        if (eyebrow > 0.001 &&
            uv.x >= browBox.x && uv.x <= browBox.z &&
            uv.y >= browBox.y && uv.y <= browBox.w) {
            float sdB = min(sdPoly10L(ap), sdPoly10R(ap));
            float bf = max(browFeather, 0.003);
            float bm = smoothstep(bf, -bf * 0.5, sdB);
            if (bm > 0.001) {
                float l = dot(rgb, vec3(0.299, 0.587, 0.114));
                vec3 browTint = vec3(browRCol, browGCol, browBCol);
                vec3 darkened = mix(rgb * mix(vec3(1.0), browTint * 2.0, 0.58),
                                    softLight(rgb, browTint), 0.48);
                float softBm = bm * bm * (3.0 - 2.0 * bm);
                float hairBias = 0.65 + 0.35 * (1.0 - smoothstep(0.25, 0.65, l));
                float alpha = softBm * eyebrow * weight * 0.48 * hairBias;
                rgb = mix(rgb, clamp(darkened, 0.0, 1.0), alpha);
            }
        }

        gl_FragColor = vec4(clamp(rgb, 0.0, 1.0), col.a);
    }
)";

}  // namespace

bool NaturalMakeupFilter::Init(const std::string& name) {
    bool ok = false;
    gpupixel::GPUPixelContext::GetInstance()->SyncRunWithContext([&] {
        const std::string frag =
            std::string(kNaturalMakeupFragmentShader) + kNaturalMakeupFragmentShaderPart2;
        filter_ = gpupixel::Filter::CreateWithFragmentShaderString(frag);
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
    const bool want = p.lipstick > 0.001f || p.blusher > 0.001f || p.contour > 0.001f ||
                      p.eyeshadow > 0.001f || p.eyeliner > 0.001f || p.aegyoSal > 0.001f ||
                      p.contactLens > 0.001f || p.brightEye > 0.001f || p.whitenTeeth > 0.001f ||
                      p.darkCircle > 0.001f || p.nasolabial > 0.001f || p.eyebrow > 0.001f;
    const bool isOn = want && lm.valid && lm.weight > 0.015f;

    if (!isOn) {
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

    // ---- 1. Lip polygon contours + gloss highlight center ----
    float outerArr[40], innerArr[24];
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
    float l61x, l61y, l291x, l291y, l13x, l13y, l14x, l14y, l17x, l17y;
    pt(61, l61x, l61y);
    pt(291, l291x, l291y);
    pt(13, l13x, l13y);
    pt(14, l14x, l14y);
    pt(17, l17x, l17y);
    const float lipW = std::hypot((l291x - l61x) * aspect, l291y - l61y);
    const float mouthGap = std::hypot((l14x - l13x) * aspect, l14y - l13y);
    const float mouthOpen = (lipW > 0.005f) ? (mouthGap / lipW) : 0.0f;
    const float lipFeather = std::max(0.004f, lipW * 0.068f);
    const float padX = lipFeather * 2.5f / aspect;
    const float padY = lipFeather * 2.5f;
    const float glossX = (l14x * 0.45f + l17x * 0.55f) * aspect;
    const float glossY = (l14y * 0.45f + l17y * 0.55f);

    // ---- 2. Eye ellipses & combined eye AABB ----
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
    float iod = std::hypot(eyeRArr[0] - eyeLArr[0], eyeRArr[1] - eyeLArr[1]);
    if (iod < 0.02f) iod = 0.10f;
    const float faceAng = std::atan2(eyeRArr[1] - eyeLArr[1], eyeRArr[0] - eyeLArr[0]);
    const float mirrorSign = (eyeRArr[0] >= eyeLArr[0]) ? 1.0f : -1.0f;

    // Face downward unit vector (perpendicular to eye line)
    float downX = -std::sin(faceAng) * mirrorSign;
    float downY = std::cos(faceAng) * mirrorSign;
    if (downY < 0.0f) {
        downX = -downX;
        downY = -downY;
    }

    // ---- 3. Blusher (4 wide diffused studio styles) ----
    float blushR = 0.93f, blushG = 0.54f, blushB = 0.56f;
    float blushNose = 0.0f;
    float cLArr[4], cRArr[4], cNoseArr[4];
    float cAngL = faceAng, cAngR = faceAng;
    avgPt({1, 4, 195}, cNoseArr[0], cNoseArr[1]);
    cNoseArr[2] = iod * 0.28f;
    cNoseArr[3] = iod * 0.18f;

    if (p.blushStyle == 1) {
        // 日系微醺: broad under-eye flush + subtle nose bridge glow
        blushR = 0.93f; blushG = 0.48f; blushB = 0.55f;
        blushNose = 1.0f;
        avgPt({117, 118, 119, 50}, cLArr[0], cLArr[1]);
        avgPt({346, 347, 348, 280}, cRArr[0], cRArr[1]);
        cLArr[2] = cRArr[2] = iod * 0.68f;
        cLArr[3] = cRArr[3] = iod * 0.38f;
    } else if (p.blushStyle == 2) {
        // 纯欲杏桃: soft wide warm apricot cheek wash
        blushR = 0.95f; blushG = 0.60f; blushB = 0.49f;
        avgPt({118, 50, 101, 205}, cLArr[0], cLArr[1]);
        avgPt({347, 280, 330, 425}, cRArr[0], cRArr[1]);
        cLArr[2] = cRArr[2] = iod * 0.64f;
        cLArr[3] = cRArr[3] = iod * 0.46f;
    } else if (p.blushStyle == 3) {
        // 斜扫氛围: wide outer cheekbone sculpted terracotta sweep
        blushR = 0.85f; blushG = 0.52f; blushB = 0.45f;
        avgPt({123, 50, 205, 187}, cLArr[0], cLArr[1]);
        avgPt({352, 280, 425, 411}, cRArr[0], cRArr[1]);
        cLArr[2] = cRArr[2] = iod * 0.68f;
        cLArr[3] = cRArr[3] = iod * 0.40f;
        cAngL = faceAng - 0.32f * mirrorSign;
        cAngR = faceAng + 0.32f * mirrorSign;
    } else {
        // 元气苹果肌: generous airy rose-peach cheek diffusion
        blushR = 0.93f; blushG = 0.54f; blushB = 0.56f;
        avgPt({118, 50, 205, 101}, cLArr[0], cLArr[1]);
        avgPt({347, 280, 425, 330}, cRArr[0], cRArr[1]);
        cLArr[2] = cRArr[2] = iod * 0.62f;
        cLArr[3] = cRArr[3] = iod * 0.48f;
    }

    // ---- 4. 3D Contour & Nose-Bridge Highlight ----
    float nTopX, nTopY, nTipX, nTipY;
    pt(6, nTopX, nTopY);
    pt(1, nTipX, nTipY);
    const float ndx = (nTipX - nTopX) * aspect;
    const float ndy = (nTipY - nTopY);
    const float noseLen = std::max(0.015f, std::hypot(ndx, ndy));
    const float noseAng = std::atan2(ndy, ndx);
    float noseHiArr[4] = {(nTopX + nTipX) * 0.5f * aspect, (nTopY + nTipY) * 0.5f,
                          noseLen * 0.58f, std::max(0.004f, iod * 0.068f)};
    float noseShL[4], noseShR[4];
    avgPt({198, 217, 174}, noseShL[0], noseShL[1]);
    avgPt({420, 437, 399}, noseShR[0], noseShR[1]);
    noseShL[2] = noseShR[2] = noseLen * 0.62f;
    noseShL[3] = noseShR[3] = std::max(0.005f, iod * 0.090f);
    float chContL[4], chContR[4];
    avgPt({147, 213, 192}, chContL[0], chContL[1]);
    avgPt({376, 433, 416}, chContR[0], chContR[1]);
    chContL[2] = chContR[2] = iod * 0.38f;
    chContL[3] = chContR[3] = iod * 0.22f;

    // ---- 5. Under-eye Dark Circle & Nasolabial ----
    float dcLArr[4], dcRArr[4];
    avgPt({117, 118, 119, 120, 23, 24}, dcLArr[0], dcLArr[1]);
    avgPt({346, 347, 348, 349, 253, 254}, dcRArr[0], dcRArr[1]);
    dcLArr[2] = std::max(0.010f, eyeLArr[2] * 1.05f);
    dcLArr[3] = std::max(0.006f, eyeLArr[2] * 0.44f);
    dcRArr[2] = std::max(0.010f, eyeRArr[2] * 1.05f);
    dcRArr[3] = std::max(0.006f, eyeRArr[2] * 0.44f);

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

    // ---- 6. Eyebrow 10-pt polygons ----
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

    // ---- 7. Two-zone Gradient Eyeshadow (base + outer-V) ----
    float esLArr[4], esRArr[4], esOutLArr[4], esOutRArr[4];
    avgPt({247, 30, 29, 27, 28, 56, 159}, esLArr[0], esLArr[1]);
    avgPt({467, 260, 259, 257, 258, 286, 386}, esRArr[0], esRArr[1]);
    esLArr[2] = std::max(0.012f, eyeLArr[2] * 1.18f);
    esLArr[3] = std::max(0.007f, eyeLArr[2] * 0.50f);
    esRArr[2] = std::max(0.012f, eyeRArr[2] * 1.18f);
    esRArr[3] = std::max(0.007f, eyeRArr[2] * 0.50f);
    avgPt({33, 246, 247, 30}, esOutLArr[0], esOutLArr[1]);
    avgPt({263, 466, 467, 260}, esOutRArr[0], esOutRArr[1]);
    esOutLArr[2] = std::max(0.008f, eyeLArr[2] * 0.65f);
    esOutLArr[3] = std::max(0.005f, eyeLArr[2] * 0.42f);
    esOutRArr[2] = std::max(0.008f, eyeRArr[2] * 0.65f);
    esOutRArr[3] = std::max(0.005f, eyeRArr[2] * 0.42f);

    // ---- 8. Precision Upper Eyeliner (6 lash pts + soft outer wing tip) ----
    float lashLArr[14], lashRArr[14];
    for (int i = 0; i < 6; ++i) {
        float x, y;
        pt(kLashLIds[i], x, y);
        lashLArr[i * 2 + 0] = x * aspect;
        lashLArr[i * 2 + 1] = y;
        pt(kLashRIds[i], x, y);
        lashRArr[i * 2 + 0] = x * aspect;
        lashRArr[i * 2 + 1] = y;
    }
    // Outer wing tip extends 14% of eye width outward & subtly upward
    auto addWing = [&](float arr[14], float eyeW) {
        const float dx = arr[10] - arr[0];
        const float dy = arr[11] - arr[1];
        const float len = std::max(0.005f, std::hypot(dx, dy));
        const float ux = dx / len, uy = dy / len;
        arr[12] = arr[10] + ux * (eyeW * 0.22f) - downX * (eyeW * 0.08f);
        arr[13] = arr[11] + uy * (eyeW * 0.22f) - downY * (eyeW * 0.08f);
    };
    addWing(lashLArr, eyeLArr[2]);
    addWing(lashRArr, eyeRArr[2]);
    const float linerWidth = std::max(0.0016f, iod * 0.017f);

    // ---- 9. Aegyo-Sal (Tight natural lower-lid puff + subtle lower shadow) ----
    float aegyoHiL[4], aegyoHiR[4], aegyoShL[4], aegyoShR[4];
    float bLx, bLy, bRx, bRy;
    pt(145, bLx, bLy);
    pt(374, bRx, bRy);
    aegyoHiL[0] = bLx * aspect + downX * (eyeLArr[2] * 0.15f);
    aegyoHiL[1] = bLy + downY * (eyeLArr[2] * 0.15f);
    aegyoHiL[2] = eyeLArr[2] * 0.66f;
    aegyoHiL[3] = std::max(0.0026f, eyeLArr[2] * 0.13f);
    aegyoHiR[0] = bRx * aspect + downX * (eyeRArr[2] * 0.15f);
    aegyoHiR[1] = bRy + downY * (eyeRArr[2] * 0.15f);
    aegyoHiR[2] = eyeRArr[2] * 0.66f;
    aegyoHiR[3] = std::max(0.0026f, eyeRArr[2] * 0.13f);

    aegyoShL[0] = bLx * aspect + downX * (eyeLArr[2] * 0.285f);
    aegyoShL[1] = bLy + downY * (eyeLArr[2] * 0.285f);
    aegyoShL[2] = eyeLArr[2] * 0.54f;
    aegyoShL[3] = std::max(0.0020f, eyeLArr[2] * 0.085f);
    aegyoShR[0] = bRx * aspect + downX * (eyeRArr[2] * 0.285f);
    aegyoShR[1] = bRy + downY * (eyeRArr[2] * 0.285f);
    aegyoShR[2] = eyeRArr[2] * 0.54f;
    aegyoShR[3] = std::max(0.0020f, eyeRArr[2] * 0.085f);

    // Combined eye zone AABB in UV for fast fragment reject
    const float ePadX = std::max(eyeLArr[2], eyeRArr[2]) * 1.9f / aspect;
    const float ePadY = std::max(eyeLArr[2], eyeRArr[2]) * 1.4f;
    const float eMinX = std::min(eyeLArr[0], eyeRArr[0]) / aspect - ePadX;
    const float eMaxX = std::max(eyeLArr[0], eyeRArr[0]) / aspect + ePadX;
    const float eMinY = std::min(eyeLArr[1], eyeRArr[1]) - ePadY;
    const float eMaxY = std::max(eyeLArr[1], eyeRArr[1]) + ePadY;

    const LipShade& shade = GetLipShade(p.lipShade);
    const LipShade& esShade = GetEyeshadowShade(p.eyeshadowShade);
    const LipShade& brShade = GetBrowColor(p.browColor);
    const LipShade& ctShade = GetContactShade(p.contactShade);

    gpupixel::GPUPixelContext::GetInstance()->SyncRunWithContext([&] {
        gpupixel::GPUPixelGLProgram* prog = filter_->GetGlProgram();
        if (!prog) return;
        prog->SetUniformValue("makeupActive", 1.0f);
        prog->SetUniformValue("aspect", aspect);
        prog->SetUniformValue("weight", lm.weight);
        prog->SetUniformValue("lipstick", p.lipstick);
        prog->SetUniformValue("lipFinish", p.lipFinish);
        prog->SetUniformValue("whitenTeeth", p.whitenTeeth);
        prog->SetUniformValue("lipR", shade.r);
        prog->SetUniformValue("lipG", shade.g);
        prog->SetUniformValue("lipB", shade.b);
        prog->SetUniformValue("mouthOpen", mouthOpen);
        prog->SetUniformValue("lipFeather", lipFeather);
        prog->SetUniformValue("lipBox", minX - padX, minY - padY, maxX + padX, maxY + padY);
        prog->SetUniformValue("lipGlossCenter", gpupixel::Vector2(glossX, glossY));
        prog->SetUniformValue("outerLip", outerArr, 40);
        prog->SetUniformValue("innerLip", innerArr, 24);
        prog->SetUniformValue("blusher", p.blusher);
        prog->SetUniformValue("blushNose", blushNose);
        prog->SetUniformValue("blushR", blushR);
        prog->SetUniformValue("blushG", blushG);
        prog->SetUniformValue("blushB", blushB);
        prog->SetUniformValue("cheekL", cLArr[0], cLArr[1], cLArr[2], cLArr[3]);
        prog->SetUniformValue("cheekR", cRArr[0], cRArr[1], cRArr[2], cRArr[3]);
        prog->SetUniformValue("cheekNose", cNoseArr[0], cNoseArr[1], cNoseArr[2], cNoseArr[3]);
        prog->SetUniformValue("cheekAngleL", cAngL);
        prog->SetUniformValue("cheekAngleR", cAngR);
        prog->SetUniformValue("contour", p.contour);
        prog->SetUniformValue("noseShadeL", noseShL[0], noseShL[1], noseShL[2], noseShL[3]);
        prog->SetUniformValue("noseShadeR", noseShR[0], noseShR[1], noseShR[2], noseShR[3]);
        prog->SetUniformValue("noseHi", noseHiArr[0], noseHiArr[1], noseHiArr[2], noseHiArr[3]);
        prog->SetUniformValue("cheekContL", chContL[0], chContL[1], chContL[2], chContL[3]);
        prog->SetUniformValue("cheekContR", chContR[0], chContR[1], chContR[2], chContR[3]);
        prog->SetUniformValue("noseAngle", noseAng);
        prog->SetUniformValue("brightEye", p.brightEye);
        prog->SetUniformValue("contactLens", p.contactLens);
        prog->SetUniformValue("contactR", ctShade.r);
        prog->SetUniformValue("contactG", ctShade.g);
        prog->SetUniformValue("contactB", ctShade.b);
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
        prog->SetUniformValue("browRCol", brShade.r);
        prog->SetUniformValue("browGCol", brShade.g);
        prog->SetUniformValue("browBCol", brShade.b);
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
        prog->SetUniformValue("esOutL", esOutLArr[0], esOutLArr[1], esOutLArr[2], esOutLArr[3]);
        prog->SetUniformValue("esOutR", esOutRArr[0], esOutRArr[1], esOutRArr[2], esOutRArr[3]);
        prog->SetUniformValue("eyeliner", p.eyeliner);
        prog->SetUniformValue("linerDark", p.eyelinerColor == 1 ? 1.0f : 0.0f);
        prog->SetUniformValue("linerWidth", linerWidth);
        prog->SetUniformValue("eyeBox", eMinX, eMinY, eMaxX, eMaxY);
        prog->SetUniformValue("lashL", lashLArr, 14);
        prog->SetUniformValue("lashR", lashRArr, 14);
        prog->SetUniformValue("aegyoSal", p.aegyoSal);
        prog->SetUniformValue("aegyoHiL", aegyoHiL[0], aegyoHiL[1], aegyoHiL[2], aegyoHiL[3]);
        prog->SetUniformValue("aegyoHiR", aegyoHiR[0], aegyoHiR[1], aegyoHiR[2], aegyoHiR[3]);
        prog->SetUniformValue("aegyoShL", aegyoShL[0], aegyoShL[1], aegyoShL[2], aegyoShL[3]);
        prog->SetUniformValue("aegyoShR", aegyoShR[0], aegyoShR[1], aegyoShR[2], aegyoShR[3]);
    });
}
