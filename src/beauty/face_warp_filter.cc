// ------------------------------------------------------------------
// face_warp_filter.cc - GPU 16-bit Dense Displacement Field Face Sculpting Engine
// ------------------------------------------------------------------
#include "beauty/face_warp_filter.h"
#include "beauty/gl_fast_ops.h"

#include <gpupixel/gpupixel.h>

#include "core/gpupixel_context.h"
#include "core/gpupixel_program.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>

namespace {

const char* kPassthroughFrag = R"(
    varying vec2 textureCoordinate;
    uniform sampler2D inputImageTexture;
    void main() {
        gl_FragColor = texture2D(inputImageTexture, textureCoordinate);
    }
)";

// 2-input GLSL 1.20 Dense Displacement Field Warp (NEVER write `precision` or `active`!).
// Slot 0 = inputImageTexture  (live transformed video frame)
// Slot 1 = inputImageTexture1 (256x144 RGBA8 16-bit encoded backward displacement field)
// Because 256*hi + lo is strictly linear, GL_LINEAR interpolation is mathematically exact
// across byte carry boundaries (127,255 -> 128,0) with zero quantization banding!
const char* kFaceWarpDispFragmentShader = R"(
    varying vec2 textureCoordinate;
    varying vec2 textureCoordinate1;
    uniform sampler2D inputImageTexture;
    uniform sampler2D inputImageTexture1;

    uniform float warpOn;
    uniform float maxDisp;

    void main() {
        vec2 uv = textureCoordinate;
        if (warpOn < 0.5) {
            gl_FragColor = texture2D(inputImageTexture, uv);
            return;
        }
        vec4 enc = texture2D(inputImageTexture1, uv);
        float dx = ((enc.r * 65280.0 + enc.g * 255.0) - 32768.0) / 32767.0 * maxDisp;
        float dy = ((enc.b * 65280.0 + enc.a * 255.0) - 32768.0) / 32767.0 * maxDisp;
        vec2 sampleUv = clamp(uv + vec2(dx, dy), vec2(0.0), vec2(1.0));
        gl_FragColor = texture2D(inputImageTexture, sampleUv);
    }
)";

inline float ClampF(float v, float lo, float hi) {
    return v < lo ? lo : (v > hi ? hi : v);
}

inline float SmoothStep01(float t) {
    t = ClampF(t, 0.0f, 1.0f);
    return t * t * (3.0f - 2.0f * t);
}

// Near-linear response: fine control at the low end without hiding the
// middle of the slider. Ceilings live in the per-control gains below.
inline float SoftCurve(float x) {
    const float a = std::fabs(x);
    if (a < 1e-5f) return 0.0f;
    const float s = 0.80f * a + 0.20f * a * a;
    return x < 0.0f ? -s : s;
}

struct Vec2 {
    float x = 0.0f;
    float y = 0.0f;
};

inline Vec2 operator+(Vec2 a, Vec2 b) { return {a.x + b.x, a.y + b.y}; }
inline Vec2 operator-(Vec2 a, Vec2 b) { return {a.x - b.x, a.y - b.y}; }
inline Vec2 operator*(Vec2 a, float s) { return {a.x * s, a.y * s}; }
inline float Dot(Vec2 a, Vec2 b) { return a.x * b.x + a.y * b.y; }
inline float Len(Vec2 a) { return std::hypot(a.x, a.y); }

}  // namespace

bool FaceWarpFilter::Init(const std::string& name) {
    bool ok = false;
    gpupixel::GPUPixelContext::GetInstance()->SyncRunWithContext([&] {
        filter_ = gpupixel::Filter::CreateWithFragmentShaderString(kPassthroughFrag);
        if (filter_ && filter_->InitWithFragmentShaderString(kFaceWarpDispFragmentShader, 2)) {
            filter_->SetFilterClassName(name);
            ok = true;
        }
    });
    if (!ok) {
        filter_.reset();
        return false;
    }

    // Neutral 1x1 displacement texture (0x80, 0x00, 0x80, 0x00 -> exact 0.0 displacement)
    const uint8_t zeroPx[4] = {128, 0, 128, 0};
    dummyDispSource_ = gpupixel::SourceImage::CreateFromBuffer(1, 1, 4, zeroPx);
    if (dummyDispSource_) dummyDispSource_->AddSink(filter_, 1);

    dispX_.assign((size_t)kGridW * kGridH, 0.0f);
    dispY_.assign((size_t)kGridW * kGridH, 0.0f);
    scratch_.resize(dispX_.size());
    dispRgba_.assign((size_t)kGridW * kGridH * 4, 0);
    return true;
}

void FaceWarpFilter::Shutdown() {
    if (!filter_ && !dispSource_ && !dummyDispSource_) return;
    auto f = filter_;
    auto ds = dispSource_;
    auto dm = dummyDispSource_;
    filter_.reset();
    dispSource_.reset();
    dummyDispSource_.reset();
    activeNow_ = false;
    wasActive_ = false;
    gpupixel::GPUPixelContext::GetInstance()->SyncRunWithContext([&] {
        ds.reset();
        dm.reset();
        f.reset();
    });
}

void FaceWarpFilter::SetImageSize(int width, int height) {
    if (width > 0 && height > 0) {
        width_ = width;
        height_ = height;
    }
}

void FaceWarpFilter::RenderDispInput() {
    if (!filter_) return;
    auto& src = (activeNow_ && dispSource_) ? dispSource_ : dummyDispSource_;
    if (src) src->Render();
}

void FaceWarpFilter::BindDispInputOnGlThread() {
    if (!filter_) return;
    auto& src = (activeNow_ && dispSource_) ? dispSource_ : dummyDispSource_;
    if (src) filter_->SetInputFramebuffer(src->GetFramebuffer(), gpupixel::NoRotation, 1);
}

void FaceWarpFilter::Update(const FaceLandmarks& lm, const TransformParams& xf,
                            const FaceWarpParams& p) {
    if (!filter_) return;

    const float aspect = (float)width_ / (float)std::max(1, height_);

    // Build transformed screen-space landmarks (used both for warp synthesis and
    // for downstream makeup/sticker alignment).
    warpedScreenLm_ = lm;
    if (lm.valid) {
        for (int i = 0; i < FaceLandmarks::kCount; ++i) {
            float x = lm.pts[(size_t)i * 2 + 0];
            float y = lm.pts[(size_t)i * 2 + 1];
            TransformFilter::MapPointForward(xf, aspect, x, y);
            warpedScreenLm_.pts[(size_t)i * 2 + 0] = x;
            warpedScreenLm_.pts[(size_t)i * 2 + 1] = y;
        }
    }

    const bool on = p.AnyActive() && lm.valid && lm.weight > 0.015f;
    activeNow_ = on;

    if (!on) {
        if (wasActive_) {
            wasActive_ = false;
            if (dummyDispSource_) dummyDispSource_->AddSink(filter_, 1);
            gpupixel::GPUPixelContext::GetInstance()->SyncRunWithContext([&] {
                gpupixel::GPUPixelGLProgram* prog = filter_->GetGlProgram();
                if (prog) {
                    prog->SetUniformValue("warpOn", 0.0f);
                    prog->SetUniformValue("maxDisp", kMaxDisp);
                }
            });
        }
        return;
    }
    wasActive_ = true;

    // Aspect-corrected landmark lookup (x*aspect, y) from already-transformed points
    auto pt = [&](int id) -> Vec2 {
        return {warpedScreenLm_.pts[(size_t)id * 2 + 0] * aspect,
                warpedScreenLm_.pts[(size_t)id * 2 + 1]};
    };

    // Anatomical axes follow the transformed face, including reflections.
    const Vec2 pGlab = pt(168);
    const Vec2 pChin = pt(152);
    const Vec2 pFhC = pt(10);
    const Vec2 pNoseTip = pt(1);
    const Vec2 pNoseBase = pt(2);

    Vec2 axisD = pChin - pFhC;
    const float axisLen = Len(axisD);
    const float faceH = std::max(0.05f, axisLen);
    axisD = axisLen > 1e-6f ? axisD * (1.0f / axisLen) : Vec2{0.0f, 1.0f};
    // Positive R always goes from 33 towards 263, not necessarily screen right.
    Vec2 axisR = {axisD.y, -axisD.x};
    if (Dot(pt(263) - pt(33), axisR) < 0.0f) {
        axisR = {-axisR.x, -axisR.y};
    }
    const float faceW = std::max(0.04f, Len(pt(454) - pt(234)));
    const float wt = ClampF(lm.weight, 0.0f, 1.0f);
    auto strength = [&](float x) { return SoftCurve(ClampF(x, -1.0f, 1.0f)) * wt; };
    auto paired = [&](float global, float local) {
        return ClampF(SoftCurve(ClampF(global, -1.0f, 1.0f)) +
                      0.65f * SoftCurve(ClampF(local, -1.0f, 1.0f)), -1.4f, 1.4f) * wt;
    };

    // FaceTracker already smooths the mesh with One-Euro. Rebuild only from this
    // snapshot: blending screen-space fields drags old eyes across moving faces.
    std::fill(dispX_.begin(), dispX_.end(), 0.0f);
    std::fill(dispY_.begin(), dispY_.end(), 0.0f);
    constexpr float invW = 1.0f / kGridW;
    constexpr float invH = 1.0f / kGridH;
    const float stepX = aspect * invW;
    const float stepY = invH;
    // A grid sample lives at a GL texel centre. All kernels, the border envelope
    // and CPU inversion use this convention; the shader simply samples at uv.
    auto visit = [&](Vec2 c, float halfX, float halfY, auto apply) {
        const int x0 = std::max(0, (int)std::floor((c.x - halfX) / stepX));
        const int x1 = std::min(kGridW - 1, (int)std::floor((c.x + halfX) / stepX));
        const int y0 = std::max(0, (int)std::floor((c.y - halfY) / stepY));
        const int y1 = std::min(kGridH - 1, (int)std::floor((c.y + halfY) / stepY));
        for (int y = y0; y <= y1; ++y) {
            for (int x = x0; x <= x1; ++x) {
                const Vec2 q{(x + 0.5f) * stepX, (y + 0.5f) * stepY};
                apply((size_t)y * kGridW + x, q - c);
            }
        }
    };
    // Overall sculpt strength. Big eye keeps its own calibration: the eye
    // block runs at 1.0 and scales its other controls itself.
    constexpr float kSculptGain = 0.6f;
    float gain = kSculptGain;
    auto move = [&](size_t i, Vec2 delta) {
        dispX_[i] -= delta.x * gain;
        dispY_[i] -= delta.y * gain;
    };
    auto ellipse = [&](Vec2 c, float rx, float ry, auto apply) {
        rx = std::max(0.006f, rx);
        ry = std::max(0.006f, ry);
        const float r = std::max(rx, ry);
        const float ix = 1.0f / (rx * rx), iy = 1.0f / (ry * ry);
        visit(c, r, r, [&](size_t i, Vec2 q) {
            const float u = Dot(q, axisR), v = Dot(q, axisD);
            const float t = 1.0f - u * u * ix - v * v * iy;
            if (t > 0.0f) apply(i, u, v, t * t);
        });
    };
    auto addPull = [&](Vec2 c, Vec2 delta, float rx, float ry) {
        if (Dot(delta, delta) < 1e-12f) return;
        ellipse(c, rx, ry, [&](size_t i, float, float, float w) { move(i, delta * w); });
    };
    auto addScale = [&](Vec2 c, float sx, float sy, float rx, float ry) {
        ellipse(c, rx, ry, [&](size_t i, float u, float v, float w) {
            move(i, (axisR * (u * sx) + axisD * (v * sy)) * w);
        });
    };
    // Rotate in anatomical coordinates so positive tilt has the same meaning
    // after mirror, vertical flip or a quarter turn.
    auto addRotate = [&](Vec2 c, float angleRad, float rad) {
        ellipse(c, rad, rad, [&](size_t i, float u, float v, float w) {
            const float a = -angleRad * w;
            const float ca = std::cos(a), sa = std::sin(a);
            move(i, axisR * (u * (1.0f - ca) + v * sa) + axisD * (v * (1.0f - ca) - u * sa));
        });
    };

    // ===================================================================
    // 1. 比例 (PROPORTION): 头包脸 / 高颅顶 / 宽颅顶(L/R) / 中庭 / 人中 / 下庭
    //    Calibrated to match midFace's subtle, identity-preserving broadcast
    //    micro-sculpting range (accounting for multi-kernel overlap on addPull).
    // ===================================================================
    const Vec2 faceCenter = (pFhC + pChin) * 0.5f;
    // 头包脸: subtly refine inner face while gently puffing outer crown/hair silhouette
    if (p.headShrink > 0.002f) {
        const float s = SoftCurve(ClampF(p.headShrink, 0.0f, 1.0f)) * wt;
        addScale(faceCenter + axisD * (faceH * 0.05f), -0.060f * s, -0.034f * s,
                 faceW * 0.62f, faceH * 0.62f);
        const Vec2 crownTop = pFhC - axisD * (faceH * 0.22f);
        addPull(crownTop, axisD * (-0.036f * faceH * s), faceW * 0.72f, faceH * 0.34f);
        addPull(pFhC - axisR * (faceW * 0.48f) - axisD * (faceH * 0.06f),
                axisR * (-0.030f * faceW * s), faceW * 0.38f, faceH * 0.42f);
        addPull(pFhC + axisR * (faceW * 0.48f) - axisD * (faceH * 0.06f),
                axisR * (+0.030f * faceW * s), faceW * 0.38f, faceH * 0.42f);
    }

    // 高颅顶: lift hair/crown region above hairline (pt 10 / 109 / 338)
    if (std::fabs(p.crownHeight) > 0.002f) {
        const float s = strength(p.crownHeight);
        const Vec2 crownC = pFhC - axisD * (faceH * 0.24f);
        const Vec2 crownL = pt(109) - axisD * (faceH * 0.20f) - axisR * (faceW * 0.08f);
        const Vec2 crownR = pt(338) - axisD * (faceH * 0.20f) + axisR * (faceW * 0.08f);
        addPull(crownC, axisD * (-0.050f * faceH * s), faceW * 0.62f, faceH * 0.36f);
        addPull(crownL, axisD * (-0.030f * faceH * s), faceW * 0.42f, faceH * 0.30f);
        addPull(crownR, axisD * (-0.030f * faceH * s), faceW * 0.42f, faceH * 0.30f);
    }

    // 宽颅顶 (+ 左/右独立): expand/narrow upper-head temporal hair volume
    {
        const float kwL = paired(p.crownWidth, p.crownWidthL);
        const float kwR = paired(p.crownWidth, p.crownWidthR);
        if (std::fabs(kwL) > 0.002f) {
            const Vec2 cL = pt(127) - axisD * (faceH * 0.22f) - axisR * (faceW * 0.10f);
            addPull(cL, axisR * (-0.045f * faceW * kwL), faceW * 0.40f, faceH * 0.44f);
        }
        if (std::fabs(kwR) > 0.002f) {
            const Vec2 cR = pt(356) - axisD * (faceH * 0.22f) + axisR * (faceW * 0.10f);
            addPull(cR, axisR * (+0.045f * faceW * kwR), faceW * 0.40f, faceH * 0.44f);
        }
    }

    // 中庭 (Mid-face vertical length: golden benchmark kept unchanged!)
    if (std::fabs(p.midFace) > 0.002f) {
        const float s = strength(p.midFace);
        const Vec2 midC = (pGlab + pNoseBase) * 0.5f;
        addScale(midC, 0.0f, 0.360f * s, faceW * 0.52f, faceH * 0.28f);
    }

    // 人中 (Philtrum length between nose base pt 2 and upper lip pt 0)
    if (std::fabs(p.philtrum) > 0.002f) {
        const float s = strength(p.philtrum);
        const Vec2 philC = (pNoseBase + pt(0)) * 0.5f;
        addPull(pt(0), axisD * (0.050f * faceH * s), faceW * 0.28f, faceH * 0.14f);
        addScale(philC, 0.0f, 0.200f * s, faceW * 0.24f, faceH * 0.10f);
    }

    // 下庭 (Lower-face length: nose base -> chin)
    if (std::fabs(p.lowerFace) > 0.002f) {
        const float s = strength(p.lowerFace);
        const Vec2 lowC = (pNoseBase + pChin) * 0.5f + axisD * (faceH * 0.04f);
        addScale(lowC, 0.0f, 0.240f * s, faceW * 0.50f, faceH * 0.30f);
    }

    // ===================================================================
    // 2. 脸型 (FACE SHAPE): 瘦脸 / 小脸 / 削脸 / V脸 / 窄脸 / 颧骨(L/R) / 下颌骨(L/R) / 下巴 / 发际线
    // ===================================================================
    // One target polyline from temple to temple. Profile knots correspond to
    // anatomical landmarks, not rows of an idealised ellipse. The two sides
    // meet at 152, whose horizontal position is pinned even for unilateral edits.
    const float slim = strength(std::max(0.0f, p.slimFace));
    const float smallFace = strength(std::max(0.0f, p.smallFace));
    const float carve = strength(std::max(0.0f, p.carveFace));
    const float vLine = strength(std::max(0.0f, p.vFace));
    const float narrow = strength(std::max(0.0f, p.narrowFace));
    const float chin = strength(p.chin);
    const float cheek[] = {paired(p.cheekbone, p.cheekboneL), paired(p.cheekbone, p.cheekboneR)};
    const float jaw[] = {paired(p.jawbone, p.jawboneL), paired(p.jawbone, p.jawboneR)};
    if (slim || smallFace || carve || vLine || narrow || chin || cheek[0] || cheek[1] || jaw[0] || jaw[1]) {
        struct Knot {
            int id[2];
            float slim, v, narrow, cheek, jaw, chin;
            float shrink = 0.0f, lift = 0.0f, carve = 0.0f;
        };
        static constexpr Knot profile[] = {
            // left/right   slim    V      narrow cheek  jaw    chin   shrink lift   carve
            {{109, 338}, 0.00f, 0.00f, 0.00f, 0.00f, 0.00f, 0.00f},
            {{ 67, 297}, 0.04f, 0.00f, 0.22f, 0.00f, 0.00f, 0.00f},
            {{103, 332}, 0.15f, 0.00f, 0.55f, 0.00f, 0.00f, 0.00f},
            {{ 54, 284}, 0.28f, 0.00f, 0.73f, 0.00f, 0.00f, 0.00f},
            {{ 21, 251}, 0.38f, 0.00f, 0.81f, 0.08f, 0.00f, 0.00f},
            {{162, 389}, 0.46f, 0.00f, 0.86f, 0.32f, 0.00f, 0.00f},
            {{127, 356}, 0.53f, 0.00f, 0.89f, 0.68f, 0.00f, 0.00f},
            {{234, 454}, 0.62f, 0.03f, 0.93f, 1.00f, 0.00f, 0.00f, 0.08f, 0.00f, 0.00f},
            {{ 93, 323}, 0.71f, 0.12f, 0.96f, 1.00f, 0.04f, 0.00f, 0.37f, 0.04f, 0.00f},
            {{132, 361}, 0.83f, 0.28f, 0.99f, 0.68f, 0.22f, 0.00f, 0.76f, 0.17f, 0.16f},
            {{ 58, 288}, 0.94f, 0.51f, 1.00f, 0.27f, 0.65f, 0.00f, 1.00f, 0.37f, 0.66f},
            {{172, 397}, 1.00f, 0.75f, 1.00f, 0.04f, 1.00f, 0.00f, 0.96f, 0.58f, 1.00f},
            {{136, 365}, 0.96f, 0.93f, 0.96f, 0.00f, 1.00f, 0.06f, 0.85f, 0.73f, 0.77f},
            {{150, 379}, 0.79f, 1.00f, 0.84f, 0.00f, 0.76f, 0.19f, 0.71f, 0.83f, 0.37f},
            {{149, 378}, 0.59f, 0.90f, 0.67f, 0.00f, 0.45f, 0.37f, 0.56f, 0.90f, 0.10f},
            {{176, 400}, 0.35f, 0.68f, 0.44f, 0.00f, 0.19f, 0.64f, 0.39f, 0.96f, 0.00f},
            {{148, 377}, 0.15f, 0.36f, 0.21f, 0.00f, 0.04f, 0.89f, 0.21f, 0.99f, 0.00f},
            {{152, 152}, 0.00f, 0.00f, 0.00f, 0.00f, 0.00f, 1.00f, 0.00f, 1.00f, 0.00f},
        };
        constexpr int last = (int)(sizeof(profile) / sizeof(profile[0])) - 1;
        struct Segment {
            Vec2 origin, edge, delta, change;
            float invLen2;
        };
        std::array<Segment, 2 * last> segments;
        Vec2 lo = pChin, hi = pChin;
        for (int side = 0; side < 2; ++side) {
            const float sign = side ? 1.0f : -1.0f;
            const Vec2 cheekDir = pNoseTip - (pt(profile[7].id[side]) + pt(profile[8].id[side])) * 0.5f;
            const Vec2 jawDir = pt(17) - (pt(profile[11].id[side]) + pt(profile[12].id[side])) * 0.5f;
            // 削脸 follows the inward normal of the jaw angle (58 -> 136),
            // rather than pulling the chin into a V or tracking lip motion.
            const Vec2 jawEdge = pt(profile[12].id[side]) - pt(profile[10].id[side]);
            const float angle = ClampF(-sign * Dot(jawEdge, axisR) /
                                       std::max(0.04f * faceH, Dot(jawEdge, axisD)), 0.25f, 1.0f);
            const Vec2 bevel = (axisR * -sign - axisD * angle) *
                               (0.048f * faceW * carve / std::sqrt(1.0f + angle * angle));
            Vec2 prev{}, prevDelta{};
            for (int j = 0; j <= last; ++j) {
                const Knot& k = profile[j];
                Vec2 q = pt(k.id[side]);
                if (j > 0 && j < last) {
                    q = q * 0.70f + (pt(profile[j-1].id[side]) + pt(profile[j+1].id[side])) * 0.15f;
                }
                const float inward = faceW * (0.080f * slim * k.slim +
                                               0.075f * vLine * k.v +
                                               0.88f * 0.058f * narrow * k.narrow);
                Vec2 delta = axisR * (-sign * inward) + axisD * (0.050f * faceH * chin * k.chin) +
                             cheekDir * (0.100f * cheek[side] * k.cheek) +
                             jawDir * (0.110f * jaw[side] * k.jaw);
                // 小脸 starts below the glasses, then trades horizontal travel
                // for lift towards the chin. Both sides meet with the same lift.
                if (smallFace) {
                    delta = delta - axisR * (sign * 0.055f * faceW * smallFace * k.shrink)
                                  - axisD * (0.035f * faceH * smallFace * k.lift);
                }
                if (carve) delta = delta + bevel * k.carve;
                // Stacked shape controls share one travel budget per contour knot.
                const float travel = Len(delta), cap = 0.085f * faceW;
                if (travel > cap) delta = delta * (cap / travel);
                // Interpolate the inverse map on the *destination* contour so
                // the peak movement of a silhouette is not lost to falloff.
                const Vec2 dst = q + delta;
                lo = {std::min(lo.x, dst.x), std::min(lo.y, dst.y)};
                hi = {std::max(hi.x, dst.x), std::max(hi.y, dst.y)};
                if (j) {
                    const Vec2 edge = dst - prev;
                    segments[side * last + j - 1] = {prev, edge, prevDelta, delta - prevDelta,
                                                     1.0f / std::max(1e-12f, Dot(edge, edge))};
                }
                prev = dst;
                prevDelta = delta;
            }
        }
        const Vec2 center = (lo + hi) * 0.5f;
        const float band = 0.26f * faceW;
        const Vec2 lips = (pt(61) + pt(291)) * 0.5f;
        const float lipRx = 0.5f * Len(pt(61) - pt(291)) + 0.018f * faceW;
        const float lipRy = 0.5f * Len(pt(0) - pt(17)) + 0.035f * faceH;
        const Vec2 corners[] = {pt(33), pt(263)};
        visit(center, 0.5f * (hi.x - lo.x) + band, 0.5f * (hi.y - lo.y) + band,
              [&](size_t i, Vec2 offset) {
            const Vec2 q = center + offset;
            float best = band * band;
            Vec2 delta{};
            bool outside = false;
            for (const Segment& seg : segments) {
                const Vec2 d = q - seg.origin;
                const float t = ClampF(Dot(d, seg.edge) * seg.invLen2, 0.0f, 1.0f);
                const Vec2 distance = d - seg.edge * t;
                const float d2 = Dot(distance, distance);
                if (d2 < best) {
                    best = d2;
                    delta = seg.delta + seg.change * t;
                    outside = Dot(distance, faceCenter - seg.origin) < 0.0f;
                }
            }
            if (Dot(delta, delta) == 0.0f) return;
            // Use only a short transition strip on the background side. Include
            // the travel distance in its width so stacked edits don't fold it.
            const float reach = outside ? 0.065f * faceW + 1.9f * std::sqrt(Dot(delta, delta)) : band;
            float w = 1.0f - SmoothStep01(std::sqrt(best) / reach);
            const float x = Dot(q - lips, axisR) / lipRx, y = Dot(q - lips, axisD) / lipRy;
            w *= SmoothStep01((x * x + y * y - 1.0f) / 1.35f);
            for (Vec2 corner : corners) {
                const Vec2 d = q - corner;
                w *= SmoothStep01((Dot(d, d) / (faceW * faceW) - 0.0009f) / 0.0135f);
            }
            move(i, delta * w);
        });
    }

    // 发际线 (-低 / +高). One curved band, not overlapping pulls. The mesh
    // ends at the forehead, so taper into the hair above the estimated line.
    if (std::fabs(p.forehead) > 0.002f) {
        const float travel = 0.041f * faceH * strength(p.forehead);
        const auto height = [&](int id) { return Dot(pt(id) - pFhC, axisD) / faceH; };
        const float browTop = std::min({height(107), height(66), height(105), height(63), height(70),
                                        height(336), height(296), height(334), height(293), height(300)});
        struct Temple { float invSpan, depth; };
        const auto templeAt = [&](int id) {
            const float span = std::fabs(Dot(pt(id) - pFhC, axisR));
            return Temple{1.0f / ClampF(span, 0.24f * faceW, 0.44f * faceW),
                          ClampF(height(id), 0.045f, 0.13f)};
        };
        const Temple temples[] = {templeAt(54), templeAt(284)};
        const float rx = 0.56f * faceW, ry = 0.38f * faceH;
        visit(pFhC, std::fabs(axisR.x) * rx + std::fabs(axisD.x) * ry,
                    std::fabs(axisR.y) * rx + std::fabs(axisD.y) * ry, [&](size_t i, Vec2 q) {
            const float x = Dot(q, axisR), y = Dot(q, axisD) / faceH;
            const Temple& temple = temples[x > 0.0f];
            const float u = std::fabs(x) * temple.invSpan;
            if (u >= 1.27f || y >= browTop - 0.025f) return;
            const float corner = SmoothStep01((u - 0.42f) / 0.68f);
            const float arc = temple.depth * u * u;
            // Carry the fringe with the hairline and progressively less of the
            // crown. Fade to zero above the highest brow, including its tail.
            const float hair = SmoothStep01((y - arc + 0.30f) / 0.28f);
            const float brow = SmoothStep01((browTop - 0.025f - y) / std::max(0.08f, 0.14f - arc));
            const float w = hair * brow * (1.0f - SmoothStep01((u - 0.72f) / 0.55f));
            const float outward = (x > 0.0f ? 1.0f : -1.0f) * 0.32f * corner;
            move(i, (axisR * outward - axisD) * (travel * w));
        });
    }

    // ===================================================================
    // 3. 眼睛 (EYES): 大眼(L/R) / 眼高 / 眼宽 / 眼距 / 眼位 / 内眼角(L/R) /
    //                 外眼角(L/R) / 眼倾斜 / 眼睑下至(L/R)
    // ===================================================================
    // Both rings are indexed outer -> inner on the upper arc, then back
    // along the lower arc. Project onto each eye's own canthus line, not the
    // screen horizontal. Shared end points keep closed lids and corners joined.
    static constexpr int eyeRing[2][16] = {
        {33, 246, 161, 160, 159, 158, 157, 173, 133, 155, 154, 153, 145, 144, 163, 7},
        {263, 466, 388, 387, 386, 385, 384, 398, 362, 382, 381, 380, 374, 373, 390, 249}
    };
    struct EyeFrame {
        Vec2 center;
        float width;
    };
    EyeFrame eyes[2];
    gain = 1.0f;
    for (int side = 0; side < 2; ++side) {
        const int* ids = eyeRing[side];
        const Vec2 outer = pt(ids[0]), inner = pt(ids[8]);
        const Vec2 center = (outer + inner) * 0.5f;
        const float width = Len(outer - inner);
        const float sign = side ? 1.0f : -1.0f;
        const Vec2 outward = width > 1e-6f ? (outer - inner) * (1.0f / width) : axisR * sign;
        Vec2 down{-outward.y, outward.x};
        if (Dot(down, axisD) < 0.0f) down = down * -1.0f;
        eyes[side] = {center, std::max(0.014f, width)};
        if (width < 1e-5f) continue;

        const float big = ClampF(SoftCurve(ClampF(p.bigEye, 0.0f, 1.0f)) + 0.45f *
            SoftCurve(ClampF(side ? p.bigEyeR : p.bigEyeL, -1.0f, 1.0f)), -0.45f, 1.25f) * wt;
        const float sx = 0.250f * big + kSculptGain * 0.120f * strength(p.eyeWidth);
        const float sy = 0.290f * big + kSculptGain * 0.150f * strength(p.eyeHeight);
        const float innerPull = kSculptGain * paired(p.innerCorner, side ? p.innerCornerR : p.innerCornerL);
        const float outerPull = kSculptGain * paired(p.outerCorner, side ? p.outerCornerR : p.outerCornerL);
        const float lower = kSculptGain * paired(p.lowerLid, side ? p.lowerLidR : p.lowerLidL);
        const float tilt = kSculptGain * 0.100f * strength(p.eyeTilt);
        const Vec2 shift = (axisR * (sign * 0.095f * strength(p.eyeDist)) - axisD * (0.090f * strength(p.eyePosY))) * kSculptGain;
        if (!sx && !sy && !innerPull && !outerPull && !lower && !tilt && !Dot(shift, shift)) continue;

        // Two monotonic, smoothed graphs in eye-width units. Projection can
        // reverse a short segment during a blink or on the far eye in profile.
        const float invEye = 1.0f / width;
        Vec2 arc[2][9]{};
        for (int lid = 0; lid < 2; ++lid) {
            arc[lid][0] = {-0.5f, 0.0f};
            arc[lid][8] = { 0.5f, 0.0f};
            for (int j = 1; j < 8; ++j) {
                const int k = lid ? 8 + j : 8 - j;
                const Vec2 q = (pt(ids[k]) * 0.70f + (pt(ids[k-1]) + pt(ids[(k+1)%16])) * 0.15f - center) * invEye;
                arc[lid][j] = {ClampF(Dot(q, outward), arc[lid][j-1].x + 0.01f, 0.5f - (8-j) * 0.01f),
                               Dot(q, down)};
            }
        }
        auto lidAt = [&](int lid, float x) {
            int j = 1;
            while (j < 8 && x > arc[lid][j].x) ++j;
            const Vec2 a = arc[lid][j-1], b = arc[lid][j];
            return a.y + (b.y - a.y) * ((x - a.x) / (b.x - a.x));
        };
        const float aperture = std::max(0.0f, lidAt(1, 0.0f) - lidAt(0, 0.0f));
        const float open = SmoothStep01((aperture - 0.025f) / 0.10f);
        const float ca = std::cos(tilt), sa = std::sin(tilt);
        const Vec2 translated = center + shift * width;
        visit(translated, 1.25f * width, 1.25f * width, [&](size_t i, Vec2 offset) {
            const float u = Dot(offset, outward) * invEye, v = Dot(offset, down) * invEye;
            // Backward rotation in a frame pointing out of the eye. Positive
            // tilt raises both tails, independent of the screen handedness.
            const float x = ca * u - sa * v, y = sa * u + ca * v;
            const float along = ClampF(x, -0.5f, 0.5f);
            const float top = lidAt(0, along), bottom = lidAt(1, along);
            const float mid = 0.5f * (top + bottom);
            const float half = std::max(0.0f, (bottom - top) * 0.5f);
            const float dx = (x - along) / 0.52f;
            const float dy = std::max(0.0f, std::fabs(y - mid) - half) / (y < mid ? 0.38f : 0.58f);
            const float r2 = dx * dx + dy * dy;
            if (r2 >= 1.0f) return;
            const float envelope = 1.0f - SmoothStep01(std::sqrt(r2));
            // Give the central iris a common magnification. Redistribute the
            // independent height/width adjustment towards the lids/canthi,
            // reaching the original sx/sy there instead of stretching the iris.
            const float edgeX = SmoothStep01((std::fabs(x) - 0.08f) / 0.39f);
            const float edgeY = SmoothStep01(std::fabs(y - mid) / std::max(0.06f, half));
            const float iris = 0.250f * big;
            const float scaleX = iris + (sx - iris) * edgeX;
            const float scaleY = (iris + (sy - iris) * edgeY) * open;
            const float innerW = SmoothStep01((-x - 0.02f) / 0.48f);
            const float outerW = SmoothStep01((x + 0.06f) / 0.56f);
            const float lidW = SmoothStep01((y - mid) / std::max(0.075f, half)) *
                               (1.0f - SmoothStep01(std::fabs(x - 0.09f) / 0.41f)) * open;
            const float du = (u - x) + x * scaleX + 0.105f * outerPull * outerW -
                             0.095f * innerPull * innerW;
            const float dv = (v - y) + (y - mid) * scaleY - 0.022f * outerPull * outerW +
                             0.088f * lower * lidW;
            move(i, (shift + outward * du + down * dv) * (width * envelope));
        });
    }

    gain = kSculptGain;

    // ===================================================================
    // 4. 鼻子 (NOSE): 瘦鼻 / 瘦鼻翼(L/R) / 窄鼻梁 / 鼻尖 / 正鼻 / 鼻位
    // ===================================================================
    const Vec2 nWingL = pt(129), nWingR = pt(358);
    const float noseW = std::max(0.016f, Len(nWingR - nWingL));
    const Vec2 nBridge = pt(6);

    // 瘦鼻: move both sidewalls toward a centreline through the bridge
    // and tip. Preserve the tip centre and fade before the nostril floor.
    if (p.noseSlim > 0.002f) {
        const float s = 0.160f * strength(p.noseSlim);
        const Vec2 span = pNoseTip - nBridge;
        const float height = std::max(0.35f * noseW, Dot(span, axisD));
        const float radius = Len(span) * 0.5f + 1.15f * noseW;
        const Vec2 center = (pNoseTip + nBridge) * 0.5f;
        visit(center, radius, radius, [&](size_t i, Vec2 offset) {
            const Vec2 q = center + offset - nBridge;
            const float y = Dot(q, axisD);
            const float t = ClampF(y / height, 0.0f, 1.0f);
            const float x = Dot(q - span * t, axisR);
            const float w = SmoothStep01((y / noseW + 0.18f) / 0.55f) *
                            SmoothStep01(((height - y) / noseW + 0.38f) / 0.56f) *
                            (1.0f - SmoothStep01((std::fabs(x) / noseW - 0.48f) / 0.48f));
            move(i, axisR * (-x * s * w));
        });
    }
    // 鼻翼: local alar pulls independent of sidewall and bridge controls.
    for (int side = 0; side < 2; ++side) {
        const float wing = ClampF(SoftCurve(ClampF(p.noseWing, -1.0f, 1.0f)) + 0.65f *
            SoftCurve(ClampF(side ? p.noseWingR : p.noseWingL, -1.0f, 1.0f)), -1.1f, 1.3f) * wt;
        const Vec2 anchor = side ? nWingR : nWingL;
        const Vec2 delta = (pNoseBase - anchor) * (0.140f * wing);
        addPull(anchor + delta, delta, noseW * 0.46f, noseW * 0.38f);
    }

    // 窄鼻梁 (narrows bridge sides pt 198 / 420 toward pt 6 / 197)
    if (std::fabs(p.noseBridge) > 0.002f) {
        const float s = strength(p.noseBridge);
        const Vec2 bL = pt(198), bR = pt(420), bC = pt(197);
        addPull(bL, (bC - bL) * (0.130f * s), noseW * 0.52f, faceH * 0.16f);
        addPull(bR, (bC - bR) * (0.130f * s), noseW * 0.52f, faceH * 0.16f);
    }

    // 鼻尖 (positive refines/sharpens tip slightly; negative widens)
    if (std::fabs(p.noseTip) > 0.002f) {
        const float s = strength(p.noseTip);
        addScale(pNoseTip, -0.120f * s, -0.078f * s, noseW * 0.56f, noseW * 0.52f);
    }

    // 正鼻 (horizontal correction of nose center)
    if (std::fabs(p.noseShiftX) > 0.002f) {
        const float s = strength(p.noseShiftX);
        const Vec2 nMid = (nBridge + pNoseTip) * 0.5f;
        addPull(nMid, axisR * (0.080f * noseW * s), noseW * 0.95f, faceH * 0.26f);
    }

    // 鼻位 (vertical position: positive raises nose shorter; negative lowers longer)
    if (std::fabs(p.nosePosY) > 0.002f) {
        const float s = strength(p.nosePosY);
        addPull(pNoseTip, axisD * (-0.040f * faceH * s), noseW * 0.95f, faceH * 0.22f);
    }

    // ===================================================================
    // 5. 嘴巴 (MOUTH): 嘴巴大小 / 丰唇(上/下) / 微笑唇 / 嘴倾斜 / 嘴平移 / 嘴位
    // ===================================================================
    const Vec2 mL = pt(61), mR = pt(291), mTop = pt(0), mBot = pt(17);
    const Vec2 mouthC = (mL + mR + mTop + mBot) * 0.25f;
    const float mouthW = std::max(0.024f, Len(mR - mL));
    const float mouthH = std::max(0.012f, Len(mBot - mTop));

    // 嘴巴大小 (overall width & height)
    if (std::fabs(p.mouthSize) > 0.002f) {
        const float s = strength(p.mouthSize);
        addScale(mouthC, 0.120f * s, 0.090f * s, mouthW * 0.85f, mouthH * 1.45f);
    }

    // 丰唇 (+ 上唇 / 下唇独立)
    {
        const float up = paired(p.lipPlump, p.lipPlumpUpper);
        const float lo = paired(p.lipPlump, p.lipPlumpLower);
        if (std::fabs(up) > 0.002f) {
            const Vec2 uC = (mTop + pt(13)) * 0.5f;
            addScale(uC, 0.0f, 0.150f * up, mouthW * 0.56f, mouthH * 0.72f);
        }
        if (std::fabs(lo) > 0.002f) {
            const Vec2 lC = (mBot + pt(14)) * 0.5f;
            addScale(lC, 0.0f, 0.150f * lo, mouthW * 0.56f, mouthH * 0.76f);
        }
    }

    // 微笑唇 (mouth corners lifted gently upward & slightly outward)
    if (p.smile > 0.002f) {
        const float s = SoftCurve(ClampF(p.smile, 0.0f, 1.0f)) * wt;
        addPull(mL, axisD * (-0.080f * mouthW * s) - axisR * (0.024f * mouthW * s),
                mouthW * 0.36f, mouthW * 0.34f);
        addPull(mR, axisD * (-0.080f * mouthW * s) + axisR * (0.024f * mouthW * s),
                mouthW * 0.36f, mouthW * 0.34f);
    }

    // 嘴倾斜
    if (std::fabs(p.mouthTilt) > 0.002f) {
        const float s = strength(p.mouthTilt);
        addRotate(mouthC, 0.080f * s, mouthW * 0.88f);
    }

    // 嘴平移 (horizontal correction)
    if (std::fabs(p.mouthShiftX) > 0.002f) {
        const float s = strength(p.mouthShiftX);
        addPull(mouthC, axisR * (0.065f * mouthW * s), mouthW * 0.90f, mouthH * 1.45f);
    }

    // 嘴位 (vertical position: positive raises mouth, negative lowers)
    if (std::fabs(p.mouthPosY) > 0.002f) {
        const float s = strength(p.mouthPosY);
        addPull(mouthC, axisD * (-0.035f * faceH * s), mouthW * 0.92f, mouthH * 1.50f);
    }

    // ===================================================================
    // 6. 眉毛 (EYEBROWS): 眉粗 / 眉长(L/R) / 眉距 / 眉倾斜 / 眉位 / 眉峰(L/R)
    // ===================================================================
    const Vec2 bL_in = pt(107), bL_mid = pt(105), bL_out = pt(70);
    const Vec2 bR_in = pt(336), bR_mid = pt(334), bR_out = pt(300);
    const float browLW = std::max(0.018f, Len(bL_in - bL_out));
    const float browRW = std::max(0.018f, Len(bR_out - bR_in));

    // 眉粗 (vertical thickening/thinning along brow arch)
    if (std::fabs(p.browThick) > 0.002f) {
        const float s = strength(p.browThick);
        addScale(bL_mid, 0.0f, 0.150f * s, browLW * 0.70f, browLW * 0.30f);
        addScale(bR_mid, 0.0f, 0.150f * s, browRW * 0.70f, browRW * 0.30f);
    }

    // 眉长 (+ 左/右独立: pulls outer brow tail outward/inward)
    {
        const float blL = paired(p.browLength, p.browLengthL);
        const float blR = paired(p.browLength, p.browLengthR);
        if (std::fabs(blL) > 0.002f) {
            addPull(bL_out, axisR * (-0.095f * browLW * blL), browLW * 0.50f, browLW * 0.34f);
        }
        if (std::fabs(blR) > 0.002f) {
            addPull(bR_out, axisR * (+0.095f * browRW * blR), browRW * 0.50f, browRW * 0.34f);
        }
    }

    // 眉距 (positive widens gap between inner brows, negative narrows)
    if (std::fabs(p.browDist) > 0.002f) {
        const float s = strength(p.browDist);
        addPull(bL_in, axisR * (-0.095f * browLW * s), browLW * 0.52f, browLW * 0.38f);
        addPull(bR_in, axisR * (+0.095f * browRW * s), browRW * 0.52f, browRW * 0.38f);
    }

    // 眉倾斜 (positive raises brow tails, negative droops)
    if (std::fabs(p.browTilt) > 0.002f) {
        const float s = strength(p.browTilt);
        addRotate(bL_mid, +0.095f * s, browLW * 0.76f);
        addRotate(bR_mid, -0.095f * s, browRW * 0.76f);
    }

    // 眉位 (vertical height of whole eyebrows)
    if (std::fabs(p.browPosY) > 0.002f) {
        const float s = strength(p.browPosY);
        addPull(bL_mid, axisD * (-0.085f * browLW * s), browLW * 0.76f, browLW * 0.42f);
        addPull(bR_mid, axisD * (-0.085f * browRW * s), browRW * 0.76f, browRW * 0.42f);
    }

    // 眉峰 (+ 左/右独立: lifts/flattens arch peak)
    {
        const float baL = paired(p.browArch, p.browArchL);
        const float baR = paired(p.browArch, p.browArchR);
        if (std::fabs(baL) > 0.002f) {
            addPull(bL_mid, axisD * (-0.095f * browLW * baL), browLW * 0.44f, browLW * 0.34f);
        }
        if (std::fabs(baR) > 0.002f) {
            addPull(bR_mid, axisD * (-0.095f * browRW * baR), browRW * 0.44f, browRW * 0.34f);
        }
    }

    // Post-processing below must not be rescaled.
    gain = 1.0f;

    // No RGB/segmentation input here: estimate a rounded frame from the eye
    // pair. Lock rim, bridge and temple strips AFTER composing all controls,
    // not just bigEye. The lens interior and jaw below it are free to move.
    if (p.glassesProtect) {
        const Vec2 across = eyes[1].center - eyes[0].center;
        const float spacing = Len(across);
        const Vec2 right = spacing > 1e-6f ? across * (1.0f / spacing) : axisR;
        Vec2 down{-right.y, right.x};
        if (Dot(down, axisD) < 0.0f) down = down * -1.0f;
        for (int side = 0; side < 2; ++side) {
            const float width = eyes[side].width;
            const float inv = 1.0f / width;
            const float extent = std::max(1.60f * width, 0.5f * spacing + 0.4f * width);
            visit(eyes[side].center, extent, extent, [&](size_t i, Vec2 q) {
                const float x = Dot(q, right) * (side ? inv : -inv);
                const float y = Dot(q, down) * inv;
                const float u = x / 0.86f, v = (y - 0.055f) / 0.57f;
                const float r = std::sqrt(std::sqrt(u*u*u*u + v*v*v*v));
                const float rim = SmoothStep01((r - 0.58f) / 0.37f) *
                                  (1.0f - SmoothStep01((r - 1.05f) / 0.39f));
                const float bar = SmoothStep01((std::fabs(x) - 0.52f) / 0.30f) *
                                  (1.0f - SmoothStep01((std::fabs(y + 0.10f) - 0.08f) / 0.23f));
                const float end = x < 0.0f ? 0.5f * spacing * inv : 1.25f;
                const float mask = 1.0f - std::max(rim, bar * (1.0f - SmoothStep01((std::fabs(x) - end) / 0.30f)));
                dispX_[i] *= mask;
                dispY_[i] *= mask;
            });
        }
    }

    // One spatial pass only. Do not mix the screen-space fields of different
    // poses, crops, mirror settings or parameter snapshots.
    for (std::vector<float>* f : {&dispX_, &dispY_}) {
        for (int y = 0; y < kGridH; ++y) {
            const size_t row = (size_t)y * kGridW;
            for (int x = 0; x < kGridW; ++x) {
                scratch_[row+x] = ((*f)[row+std::max(0, x-1)] + 2.0f * (*f)[row+x] +
                                   (*f)[row+std::min(kGridW-1, x+1)]) * 0.25f;
            }
        }
        for (int y = 0; y < kGridH; ++y) {
            const size_t row = (size_t)y * kGridW;
            const size_t up = (size_t)std::max(0, y-1) * kGridW;
            const size_t dn = (size_t)std::min(kGridH-1, y+1) * kGridW;
            for (int x = 0; x < kGridW; ++x) {
                (*f)[row+x] = (scratch_[up+x] + 2.0f * scratch_[row+x] + scratch_[dn+x]) * 0.25f;
            }
        }
    }

    // Lock only actual picture edges (including free-crop placement). True 4:3
    // is cropped after the warp and may pan anywhere across the full frame.
    // Leave one full texel inside each edge fixed so bilinear taps cannot leak.
    Vec2 lo{}, hi{1.0f, 1.0f};
    if (!xf.FrameIdentity()) {
        const Vec2 half{(1.0f - xf.cropL - xf.cropR) * xf.canvasScale * 0.5f,
                        (1.0f - xf.cropT - xf.cropB) * xf.canvasScale * 0.5f};
        const Vec2 center{0.5f + xf.canvasOffX, 0.5f + xf.canvasOffY};
        lo = {std::max(0.0f, center.x - half.x), std::max(0.0f, center.y - half.y)};
        hi = {std::min(1.0f, center.x + half.x), std::min(1.0f, center.y + half.y)};
    }
    for (int y = 0; y < kGridH; ++y) {
        const float v = (y + 0.5f) * invH;
        const float ey = SmoothStep01((std::min(v - lo.y, hi.y - v) - invH) / 0.05f);
        for (int x = 0; x < kGridW; ++x) {
            const float u = (x + 0.5f) * invW;
            const float env = ey * SmoothStep01((std::min(u - lo.x, hi.x - u) - invW) / 0.05f);
            const size_t i = (size_t)y * kGridW + x;
            dispX_[i] *= env;
            dispY_[i] *= env;
            scratch_[i] = env;
        }
    }

    // Relax only steep vector differences, measured against the actual grid
    // pitch. Target column norms < 1/sqrt(2) to avoid folded bilinear cells.
    // Limit the passes for real time; ordinary edits exit on the first scan.
    for (int pass = 0; pass < 5; ++pass) {
        bool changed = false;
        auto relax = [&](size_t a, size_t b, float step) {
            const Vec2 d{dispX_[b] - dispX_[a], dispY_[b] - dispY_[a]};
            const float d2 = Dot(d, d);
            const float limit = 0.62f * step;
            if (d2 <= limit * limit) return;
            const Vec2 excess = d * (1.0f - limit / std::sqrt(d2));
            const float share = scratch_[a] == 0.0f ? 0.0f : (scratch_[b] == 0.0f ? 1.0f : 0.5f);
            move(a, excess * -share);
            move(b, excess * (1.0f - share));
            changed = true;
        };
        for (int y = 0; y < kGridH; ++y) {
            for (int x = 0; x < kGridW; ++x) {
                const size_t i = (size_t)y * kGridW + x;
                if (x + 1 < kGridW) relax(i, i + 1, stepX);
                if (y + 1 < kGridH) relax(i, i + kGridW, stepY);
            }
        }
        if (!changed) break;
    }

    if (std::getenv("WARP_DEBUG")) {
        float mx = 0.0f, my = 0.0f;
        for (float v : dispX_) mx = std::max(mx, std::fabs(v));
        for (float v : dispY_) my = std::max(my, std::fabs(v));
        std::printf("[WARP] vface=%.3f slim=%.3f narrow=%.3f wt=%.3f maxAbsX=%.5f maxAbsY=%.5f\n",
                    p.vFace, p.slimFace, p.narrowFace, wt, mx, my);
        std::fflush(stdout);
    }

    // Use the same saturated, quantised UV samples on CPU and GPU.
    auto encode = [](float uv) {
        return (int)std::lround(32768.0f + ClampF(uv / kMaxDisp, -1.0f, 1.0f) * 32767.0f);
    };
    const float invAspect = 1.0f / aspect;
    const float wF = (float)width_;
    const float hF = (float)height_;
    float maxShiftSq = 0.0f;
    for (size_t i = 0; i < dispX_.size(); ++i) {
        uint8_t* dst = dispRgba_.data() + i * 4;
        if (dispX_[i] == 0.0f && dispY_[i] == 0.0f) {
            dst[0] = 128;
            dst[1] = 0;
            dst[2] = 128;
            dst[3] = 0;
            continue;
        }
        const int qx = encode(dispX_[i] * invAspect), qy = encode(dispY_[i]);
        const float dx = (qx - 32768) * (kMaxDisp / 32767.0f);
        const float dy = (qy - 32768) * (kMaxDisp / 32767.0f);
        dispX_[i] = dx;
        dispY_[i] = dy;
        const float sx = dx * wF, sy = dy * hF;
        const float s2 = sx * sx + sy * sy;
        if (s2 > maxShiftSq) maxShiftSq = s2;
        dst[0] = (uint8_t)(qx >> 8);
        dst[1] = (uint8_t)(qx & 0xFF);
        dst[2] = (uint8_t)(qy >> 8);
        dst[3] = (uint8_t)(qy & 0xFF);
    }
    maxShiftPx_ = std::sqrt(maxShiftSq);

    // Invert q + D(q) = source. Newton uses the exact bilinear derivatives
    // within the cell. Keep the best residual across cell crossings, and never
    // clamp off-screen landmarks onto the border when zoomed/cropped.
    auto sample = [&](size_t i) { return Vec2{dispX_[i], dispY_[i]}; };
    for (int id = 0; id < FaceLandmarks::kCount; ++id) {
        const Vec2 source{warpedScreenLm_.pts[id * 2], warpedScreenLm_.pts[id * 2 + 1]};
        if (source.x <= lo.x || source.x >= hi.x || source.y <= lo.y || source.y >= hi.y) continue;
        Vec2 q = source, best = source;
        float bestError = 1e30f;
        for (int it = 0; it < 6; ++it) {
            const float fx = ClampF(q.x * kGridW - 0.5f, 0.0f, (float)(kGridW - 1));
            const float fy = ClampF(q.y * kGridH - 0.5f, 0.0f, (float)(kGridH - 1));
            const int x = std::min(kGridW - 2, (int)fx), y = std::min(kGridH - 2, (int)fy);
            const float tx = fx - x, ty = fy - y;
            const size_t i = (size_t)y * kGridW + x;
            const Vec2 a = sample(i), b = sample(i+1), c = sample(i+kGridW), d = sample(i+kGridW+1);
            const Vec2 top = a + (b-a) * tx, bot = c + (d-c) * tx;
            const Vec2 residual = q + top + (bot-top) * ty - source;
            const float error = std::max(std::fabs(residual.x) * width_, std::fabs(residual.y) * height_);
            if (error < bestError) {
                best = q;
                bestError = error;
            }
            if (error <= 0.02f) break;
            const Vec2 du = Vec2{1,0} + ((b-a) * (1.0f-ty) + (d-c) * ty) * kGridW;
            const Vec2 dv = Vec2{0,1} + (bot-top) * kGridH;
            const float det = du.x * dv.y - du.y * dv.x;
            Vec2 correction = residual;
            if (det > 0.15f) {
                correction = {(dv.y * residual.x - dv.x * residual.y) / det,
                              (du.x * residual.y - du.y * residual.x) / det};
            }
            q = q - correction;
        }
        warpedScreenLm_.pts[id * 2] = best.x;
        warpedScreenLm_.pts[id * 2 + 1] = best.y;
    }

    // Reuse persistent 256x144 displacement SourceImage via glTexSubImage2D inside
    // the same SyncRunWithContext as the uniforms (saves per-frame alloc + 1 thread hop).
    bool needCreate = (!dispSource_ || !glfast::Ready());
    if (needCreate) {
        auto src = gpupixel::SourceImage::CreateFromBuffer(kGridW, kGridH, 4, dispRgba_.data());
        if (!src) {
            activeNow_ = false;
            dispSource_.reset();
            if (dummyDispSource_) dummyDispSource_->AddSink(filter_, 1);
        } else {
            src->AddSink(filter_, 1);
            dispSource_ = src;
        }
    }

    gpupixel::GPUPixelContext::GetInstance()->SyncRunWithContext([&] {
        if (!needCreate && dispSource_) {
            auto fb = dispSource_->GetFramebuffer();
            if (!fb || !glfast::UploadRgbaSubImage(fb->GetTexture(), kGridW, kGridH, dispRgba_.data())) {
                activeNow_ = false;
            }
        }
        gpupixel::GPUPixelGLProgram* prog = filter_->GetGlProgram();
        if (prog) {
            prog->SetUniformValue("warpOn", activeNow_ ? 1.0f : 0.0f);
            prog->SetUniformValue("maxDisp", kMaxDisp);
        }
    });
}
