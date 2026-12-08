// ------------------------------------------------------------------
// face_warp_filter.cc - GPU 16-bit Dense Displacement Field Face Sculpting Engine
// ------------------------------------------------------------------
#include "beauty/face_warp_filter.h"

#include <gpupixel/gpupixel.h>

#include "core/gpupixel_context.h"
#include "core/gpupixel_program.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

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
// Slot 1 = inputImageTexture1 (160x90 RGBA8 16-bit encoded backward displacement field)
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

// Gentle progressive response curve (lipstick-grade micro-adjustment feel):
// Delicate, non-twitchy fine control across 0..50%, smoothly reaching a
// natural, identity-preserving ceiling at 100%.
inline float SoftCurve(float x) {
    const float a = std::fabs(x);
    if (a < 1e-5f) return 0.0f;
    const float s = 0.50f * a + 0.50f * std::pow(a, 1.85f);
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
        hasPrevDisp_ = false;  // all shaping zeroed: drop the EMA state so the
                               // next activation starts from a clean field
        if (wasActive_) {
            wasActive_ = false;
            dispSource_.reset();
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

    // Orthonormal face frame (R = viewer-right along eye line, D = downward along nose->chin)
    const Vec2 pGlab = pt(168);
    const Vec2 pChin = pt(152);
    const Vec2 pFhC = pt(10);
    const Vec2 pNoseTip = pt(1);
    const Vec2 pNoseBase = pt(2);

    Vec2 axisD = pChin - pFhC;
    const float faceH = std::max(0.05f, Len(axisD));
    axisD = axisD * (1.0f / faceH);
    // Viewer-right perpendicular to axisD (so right eye 263 has positive dot with axisR)
    Vec2 axisR = {axisD.y, -axisD.x};
    if (Dot(pt(263) - pt(33), axisR) < 0.0f) {
        axisR = {-axisR.x, -axisR.y};
    }
    const float faceW = std::max(0.04f, Len(pt(454) - pt(234)));
    const float wt = ClampF(lm.weight, 0.0f, 1.0f);
    // Glasses protection mode tightens eye/cheekbone kernel spread to safeguard rims.
    const float gMul = p.glassesProtect ? 0.76f : 1.0f;

    // Clear displacement grid (stored in aspect-corrected space, converted to UV at encode time)
    std::fill(dispX_.begin(), dispX_.end(), 0.0f);
    std::fill(dispY_.begin(), dispY_.end(), 0.0f);

    const float invW = 1.0f / (float)(kGridW - 1);
    const float invH = 1.0f / (float)(kGridH - 1);

    // Helper 1: Anisotropic C2 elliptical pull in face-aligned coordinates.
    // Visual feature moves by `+delta` => backward sample displacement adds `-delta * w`.
    auto addPull = [&](Vec2 c, Vec2 delta, float rx, float ry) {
        if (std::fabs(delta.x) < 1e-6f && std::fabs(delta.y) < 1e-6f) return;
        rx = std::max(0.006f, rx);
        ry = std::max(0.006f, ry);
        const float maxR = std::max(rx, ry);
        const int gx0 = std::max(0, (int)std::floor(((c.x - maxR) / aspect) * (kGridW - 1)));
        const int gx1 = std::min(kGridW - 1, (int)std::ceil(((c.x + maxR) / aspect) * (kGridW - 1)));
        const int gy0 = std::max(0, (int)std::floor((c.y - maxR) * (kGridH - 1)));
        const int gy1 = std::min(kGridH - 1, (int)std::ceil((c.y + maxR) * (kGridH - 1)));
        const float invRx2 = 1.0f / (rx * rx);
        const float invRy2 = 1.0f / (ry * ry);

        for (int gy = gy0; gy <= gy1; ++gy) {
            const float py = (float)gy * invH;
            const size_t row = (size_t)gy * kGridW;
            for (int gx = gx0; gx <= gx1; ++gx) {
                const float px = (float)gx * invW * aspect;
                const float dx = px - c.x;
                const float dy = py - c.y;
                const float u = dx * axisR.x + dy * axisR.y;
                const float v = dx * axisD.x + dy * axisD.y;
                const float r2 = u * u * invRx2 + v * v * invRy2;
                if (r2 >= 1.0f) continue;
                const float t = 1.0f - r2;
                const float w = t * t;
                dispX_[row + (size_t)gx] -= delta.x * w;
                dispY_[row + (size_t)gx] -= delta.y * w;
            }
        }
    };

    // Helper 2: Anisotropic local scale (sx > 0 magnifies along R, sy > 0 magnifies along D).
    auto addScale = [&](Vec2 c, float sx, float sy, float rx, float ry) {
        if (std::fabs(sx) < 1e-5f && std::fabs(sy) < 1e-5f) return;
        rx = std::max(0.006f, rx);
        ry = std::max(0.006f, ry);
        const float maxR = std::max(rx, ry);
        const int gx0 = std::max(0, (int)std::floor(((c.x - maxR) / aspect) * (kGridW - 1)));
        const int gx1 = std::min(kGridW - 1, (int)std::ceil(((c.x + maxR) / aspect) * (kGridW - 1)));
        const int gy0 = std::max(0, (int)std::floor((c.y - maxR) * (kGridH - 1)));
        const int gy1 = std::min(kGridH - 1, (int)std::ceil((c.y + maxR) * (kGridH - 1)));
        const float invRx2 = 1.0f / (rx * rx);
        const float invRy2 = 1.0f / (ry * ry);

        for (int gy = gy0; gy <= gy1; ++gy) {
            const float py = (float)gy * invH;
            const size_t row = (size_t)gy * kGridW;
            for (int gx = gx0; gx <= gx1; ++gx) {
                const float px = (float)gx * invW * aspect;
                const float dx = px - c.x;
                const float dy = py - c.y;
                const float u = dx * axisR.x + dy * axisR.y;
                const float v = dx * axisD.x + dy * axisD.y;
                const float r2 = u * u * invRx2 + v * v * invRy2;
                if (r2 >= 1.0f) continue;
                const float t = 1.0f - r2;
                const float w = t * t;
                // Magnify (+s) pulls sample inward toward c (-u * s * w)
                const float du = -u * sx * w;
                const float dv = -v * sy * w;
                dispX_[row + (size_t)gx] += du * axisR.x + dv * axisD.x;
                dispY_[row + (size_t)gx] += du * axisR.y + dv * axisD.y;
            }
        }
    };

    // Helper 3b: regional narrowing along the face symmetry axis.
    // The whole oval contracts toward the midline. Backward sampling means a
    // contraction needs POSITIVE du (sample further out); magnitude stays
    // proportional to |u| so the field is monotone and cannot fold. The inner
    // band (eyes / nose / mouth) is faded out so features are not squeezed.
    auto addNarrow = [&](Vec2 c, float rx, float ry, float gain, float innerLo, float innerHi,
                         float topMul) {
        if (std::fabs(gain) < 1e-5f) return;
        rx = std::max(0.01f, rx);
        ry = std::max(0.01f, ry);
        const float maxR = std::max(rx, ry);
        const int gx0 = std::max(0, (int)std::floor(((c.x - maxR) / aspect) * (kGridW - 1)));
        const int gx1 = std::min(kGridW - 1, (int)std::ceil(((c.x + maxR) / aspect) * (kGridW - 1)));
        const int gy0 = std::max(0, (int)std::floor((c.y - maxR) * (kGridH - 1)));
        const int gy1 = std::min(kGridH - 1, (int)std::ceil((c.y + maxR) * (kGridH - 1)));
        const float invRx2 = 1.0f / (rx * rx);
        const float invRy2 = 1.0f / (ry * ry);
        const float bandSpan = std::max(1e-3f, innerHi - innerLo);
        for (int gy = gy0; gy <= gy1; ++gy) {
            const float py = (float)gy * invH;
            const size_t row = (size_t)gy * kGridW;
            for (int gx = gx0; gx <= gx1; ++gx) {
                const float px = (float)gx * invW * aspect;
                const float dx = px - c.x;
                const float dy = py - c.y;
                const float u = dx * axisR.x + dy * axisR.y;
                const float v = dx * axisD.x + dy * axisD.y;
                const float r2 = u * u * invRx2 + v * v * invRy2;
                if (r2 >= 1.0f) continue;
                // Plateau falloff, NOT a (1-r2)^2 bell. The bell peaks in the
                // middle of the cheek, where a smooth skin region shifted by a
                // few pixels is invisible, and drops to ~0 exactly at the jaw
                // line -- the only edge the eye can actually read. Measured on
                // the bell version: 瘦脸 full power gave maxAbsX = 0.004 (~4 px)
                // and only ~2 px at the silhouette, i.e. literally nothing.
                // Flat across the cheek plus a short rim taper keeps the field
                // monotone (no fold) while moving the whole contour.
                const float a = std::fabs(u) / rx;
                const float w = 1.0f - SmoothStep01((a - 0.78f) * (1.0f / 0.22f));
                // 1 at the rim, 0 inside the protected feature band
                const float m = SmoothStep01((std::fabs(u) / rx - innerLo) / bandSpan);
                // Vertical taper: full strength toward the jaw, `topMul` at the
                // temple, so the face reads as a reshaped contour instead of the
                // whole head being squeezed sideways.
                const float vt = ClampF(v / ry, -1.0f, 1.0f);
                const float vw = topMul + (1.0f - topMul) * SmoothStep01((vt + 1.0f) * 0.5f);
                // Constant magnitude across the plateau (scaled by rx, not by
                // |u|), so the cheek translates inward as a block and the jaw
                // line moves with it. m -> 0 at u = 0 keeps it continuous.
                const float du = (u < 0.0f ? -1.0f : 1.0f) * rx * gain * w * m * vw;
                dispX_[row + (size_t)gx] += du * axisR.x;
                dispY_[row + (size_t)gx] += du * axisR.y;
            }
        }
    };

    // Helper 3c: local scale with different radii above / below the centre.
    // Used by 大眼 so the magnification decays before it reaches the brow.
    // ry is chosen by the sign of v, and at v == 0 the weight is independent of
    // ry, so the two halves join without a seam.
    auto addScaleAsym = [&](Vec2 c, float sx, float sy, float rx, float ryUp, float ryDown) {
        if (std::fabs(sx) < 1e-5f && std::fabs(sy) < 1e-5f) return;
        rx = std::max(0.006f, rx);
        ryUp = std::max(0.006f, ryUp);
        ryDown = std::max(0.006f, ryDown);
        const float maxR = std::max(rx, std::max(ryUp, ryDown));
        const int gx0 = std::max(0, (int)std::floor(((c.x - maxR) / aspect) * (kGridW - 1)));
        const int gx1 = std::min(kGridW - 1, (int)std::ceil(((c.x + maxR) / aspect) * (kGridW - 1)));
        const int gy0 = std::max(0, (int)std::floor((c.y - maxR) * (kGridH - 1)));
        const int gy1 = std::min(kGridH - 1, (int)std::ceil((c.y + maxR) * (kGridH - 1)));
        const float invRx2 = 1.0f / (rx * rx);
        for (int gy = gy0; gy <= gy1; ++gy) {
            const float py = (float)gy * invH;
            const size_t row = (size_t)gy * kGridW;
            for (int gx = gx0; gx <= gx1; ++gx) {
                const float px = (float)gx * invW * aspect;
                const float dx = px - c.x;
                const float dy = py - c.y;
                const float u = dx * axisR.x + dy * axisR.y;
                const float v = dx * axisD.x + dy * axisD.y;
                const float ry = (v < 0.0f) ? ryUp : ryDown;
                const float r2 = u * u * invRx2 + v * v / (ry * ry);
                if (r2 >= 1.0f) continue;
                const float t = 1.0f - r2;
                const float w = t * t;
                const float du = -u * sx * w;
                const float dv = -v * sy * w;
                dispX_[row + (size_t)gx] += du * axisR.x + dv * axisD.x;
                dispY_[row + (size_t)gx] += du * axisR.y + dv * axisD.y;
            }
        }
    };

    // Helper 3: Local C2 smooth rotation around center c (angleRad > 0 rotates CW in screen space).
    auto addRotate = [&](Vec2 c, float angleRad, float rad) {
        if (std::fabs(angleRad) < 1e-5f) return;
        rad = std::max(0.008f, rad);
        const int gx0 = std::max(0, (int)std::floor(((c.x - rad) / aspect) * (kGridW - 1)));
        const int gx1 = std::min(kGridW - 1, (int)std::ceil(((c.x + rad) / aspect) * (kGridW - 1)));
        const int gy0 = std::max(0, (int)std::floor((c.y - rad) * (kGridH - 1)));
        const int gy1 = std::min(kGridH - 1, (int)std::ceil((c.y + rad) * (kGridH - 1)));
        const float invR2 = 1.0f / (rad * rad);

        for (int gy = gy0; gy <= gy1; ++gy) {
            const float py = (float)gy * invH;
            const size_t row = (size_t)gy * kGridW;
            for (int gx = gx0; gx <= gx1; ++gx) {
                const float px = (float)gx * invW * aspect;
                const float dx = px - c.x;
                const float dy = py - c.y;
                const float r2 = (dx * dx + dy * dy) * invR2;
                if (r2 >= 1.0f) continue;
                const float t = 1.0f - r2;
                const float a = -angleRad * t * t;  // backward rotation
                const float ca = std::cos(a), sa = std::sin(a);
                const float nx = dx * ca - dy * sa;
                const float ny = dx * sa + dy * ca;
                dispX_[row + (size_t)gx] += (nx - dx);
                dispY_[row + (size_t)gx] += (ny - dy);
            }
        }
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
        addScale(faceCenter + axisD * (faceH * 0.05f), -0.016f * s, -0.009f * s,
                 faceW * 0.62f, faceH * 0.62f);
        const Vec2 crownTop = pFhC - axisD * (faceH * 0.22f);
        addPull(crownTop, axisD * (-0.011f * faceH * s), faceW * 0.72f, faceH * 0.34f);
        addPull(pFhC - axisR * (faceW * 0.48f) - axisD * (faceH * 0.06f),
                axisR * (-0.010f * faceW * s), faceW * 0.38f, faceH * 0.42f);
        addPull(pFhC + axisR * (faceW * 0.48f) - axisD * (faceH * 0.06f),
                axisR * (+0.010f * faceW * s), faceW * 0.38f, faceH * 0.42f);
    }

    // 高颅顶: lift hair/crown region above hairline (pt 10 / 109 / 338)
    if (std::fabs(p.crownHeight) > 0.002f) {
        const float s = SoftCurve(ClampF(p.crownHeight, -1.0f, 1.0f)) * wt;
        const Vec2 crownC = pFhC - axisD * (faceH * 0.24f);
        const Vec2 crownL = pt(109) - axisD * (faceH * 0.20f) - axisR * (faceW * 0.08f);
        const Vec2 crownR = pt(338) - axisD * (faceH * 0.20f) + axisR * (faceW * 0.08f);
        addPull(crownC, axisD * (-0.016f * faceH * s), faceW * 0.62f, faceH * 0.36f);
        addPull(crownL, axisD * (-0.010f * faceH * s), faceW * 0.42f, faceH * 0.30f);
        addPull(crownR, axisD * (-0.010f * faceH * s), faceW * 0.42f, faceH * 0.30f);
    }

    // 宽颅顶 (+ 左/右独立): expand/narrow upper-head temporal hair volume
    {
        const float kwL = ClampF(SoftCurve(ClampF(p.crownWidth, -1.0f, 1.0f)) +
                                     0.65f * SoftCurve(ClampF(p.crownWidthL, -1.0f, 1.0f)),
                                 -1.4f, 1.4f) *
                          wt;
        const float kwR = ClampF(SoftCurve(ClampF(p.crownWidth, -1.0f, 1.0f)) +
                                     0.65f * SoftCurve(ClampF(p.crownWidthR, -1.0f, 1.0f)),
                                 -1.4f, 1.4f) *
                          wt;
        if (std::fabs(kwL) > 0.002f) {
            const Vec2 cL = pt(127) - axisD * (faceH * 0.22f) - axisR * (faceW * 0.10f);
            addPull(cL, axisR * (-0.015f * faceW * kwL), faceW * 0.40f, faceH * 0.44f);
        }
        if (std::fabs(kwR) > 0.002f) {
            const Vec2 cR = pt(356) - axisD * (faceH * 0.22f) + axisR * (faceW * 0.10f);
            addPull(cR, axisR * (+0.015f * faceW * kwR), faceW * 0.40f, faceH * 0.44f);
        }
    }

    // 中庭 (Mid-face vertical length: golden benchmark kept unchanged!)
    if (std::fabs(p.midFace) > 0.002f) {
        const float s = SoftCurve(ClampF(p.midFace, -1.0f, 1.0f)) * wt;
        const Vec2 midC = (pGlab + pNoseBase) * 0.5f;
        addScale(midC, 0.0f, 0.046f * s, faceW * 0.52f, faceH * 0.28f);
    }

    // 人中 (Philtrum length between nose base pt 2 and upper lip pt 0)
    if (std::fabs(p.philtrum) > 0.002f) {
        const float s = SoftCurve(ClampF(p.philtrum, -1.0f, 1.0f)) * wt;
        const Vec2 philC = (pNoseBase + pt(0)) * 0.5f;
        addPull(pt(0), axisD * (0.006f * faceH * s), faceW * 0.28f, faceH * 0.14f);
        addScale(philC, 0.0f, 0.022f * s, faceW * 0.24f, faceH * 0.10f);
    }

    // 下庭 (Lower-face length: nose base -> chin)
    if (std::fabs(p.lowerFace) > 0.002f) {
        const float s = SoftCurve(ClampF(p.lowerFace, -1.0f, 1.0f)) * wt;
        const Vec2 lowC = (pNoseBase + pChin) * 0.5f + axisD * (faceH * 0.04f);
        addScale(lowC, 0.0f, 0.026f * s, faceW * 0.50f, faceH * 0.30f);
    }

    // ===================================================================
    // 2. 脸型 (FACE SHAPE): 瘦脸 / V脸 / 窄脸 / 颧骨(L/R) / 下颌骨(L/R) / 下巴 / 发际线
    // ===================================================================
    // 瘦脸 (Symmetric narrowing of the whole face oval: zygoma rim -> jaw line)
    // Was 8 point-to-point jaw pulls, which left the widest part of the face
    // untouched and folded at high strength. A monotone regional contraction
    // narrows the entire silhouette smoothly and cannot crease.
    if (p.slimFace > 0.002f) {
        const float s = SoftCurve(ClampF(p.slimFace, 0.0f, 1.0f)) * wt;
        // Restrained natural slimming (~6.5 px/side at full 100): smooth whole-face
        // contour refinement without looking over-sculpted even at max slider.
        addNarrow(faceCenter + axisD * (faceH * 0.08f), faceW * 0.78f, faceH * 0.55f,
                  0.026f * s, 0.30f, 0.55f, 0.40f);
    }

    if (p.vFace > 0.002f) {
        const float s = SoftCurve(ClampF(p.vFace, 0.0f, 1.0f)) * wt;
        // Smooth restrained lower-face V-line: zero upper-face pull, gentle taper
        // toward jaw/chin with no cheek bulges.
        addNarrow(faceCenter + axisD * (faceH * 0.16f), faceW * 0.72f, faceH * 0.46f,
                  0.036f * s, 0.14f, 0.46f, 0.00f);
        addNarrow(pChin, faceW * 0.26f, faceH * 0.16f, 0.015f * s, 0.05f, 0.50f, 0.60f);
    }

    // 窄脸 (Whole-face narrowing, wider oval than 瘦脸)
    // Was a single addScale over 68% x 60% of the face, which squashed eyes,
    // nose and mouth horizontally along with the cheeks. Same regional
    // contraction as 瘦脸 but broader and gentler, with the feature band protected.
    if (p.narrowFace > 0.002f) {
        const float s = SoftCurve(ClampF(p.narrowFace, 0.0f, 1.0f)) * wt;
        // Broader than 瘦脸 (wider oval, temples kept at 80% instead of 40%) so
        // the two read as different tools: 瘦脸 reshapes the jaw and lower
        // cheek, 窄脸 narrows the whole face evenly.
        addNarrow(faceCenter + axisD * (faceH * 0.05f), faceW * 0.88f, faceH * 0.62f,
                  0.058f * s, 0.18f, 0.42f, 0.80f);
    }

    // 瘦颧骨 (+ 左/右独立: pt 234/93 left, pt 454/323 right)
    {
        const float cL = ClampF(SoftCurve(ClampF(p.cheekbone, -1.0f, 1.0f)) +
                                    0.65f * SoftCurve(ClampF(p.cheekboneL, -1.0f, 1.0f)),
                                -1.4f, 1.4f) *
                         wt;
        const float cR = ClampF(SoftCurve(ClampF(p.cheekbone, -1.0f, 1.0f)) +
                                    0.65f * SoftCurve(ClampF(p.cheekboneR, -1.0f, 1.0f)),
                                -1.4f, 1.4f) *
                         wt;
        if (std::fabs(cL) > 0.002f) {
            const Vec2 pL = (pt(234) + pt(93)) * 0.5f;
            const Vec2 v = pNoseTip - pL;
            const float hw = std::max(0.02f, Len(v));
            addPull(pL + v * 0.10f, v * (0.020f * cL), hw * 0.54f * gMul, hw * 0.48f * gMul);
        }
        if (std::fabs(cR) > 0.002f) {
            const Vec2 pR = (pt(454) + pt(323)) * 0.5f;
            const Vec2 v = pNoseTip - pR;
            const float hw = std::max(0.02f, Len(v));
            addPull(pR + v * 0.10f, v * (0.020f * cR), hw * 0.54f * gMul, hw * 0.48f * gMul);
        }
    }

    // 瘦下颌骨 (+ 左/右独立: pt 172/136 left, pt 397/365 right)
    {
        const float jL = ClampF(SoftCurve(ClampF(p.jawbone, -1.0f, 1.0f)) +
                                    0.65f * SoftCurve(ClampF(p.jawboneL, -1.0f, 1.0f)),
                                -1.4f, 1.4f) *
                         wt;
        const float jR = ClampF(SoftCurve(ClampF(p.jawbone, -1.0f, 1.0f)) +
                                    0.65f * SoftCurve(ClampF(p.jawboneR, -1.0f, 1.0f)),
                                -1.4f, 1.4f) *
                         wt;
        if (std::fabs(jL) > 0.002f) {
            const Vec2 pL = (pt(172) + pt(136)) * 0.5f;
            const Vec2 v = pt(17) - pL;
            const float hw = std::max(0.02f, Len(v));
            addPull(pL + v * 0.10f, v * (0.022f * jL), hw * 0.58f, hw * 0.52f);
        }
        if (std::fabs(jR) > 0.002f) {
            const Vec2 pR = (pt(397) + pt(365)) * 0.5f;
            const Vec2 v = pt(17) - pR;
            const float hw = std::max(0.02f, Len(v));
            addPull(pR + v * 0.10f, v * (0.022f * jR), hw * 0.58f, hw * 0.52f);
        }
    }

    // 下巴长短 (-短 / +长)
    if (std::fabs(p.chin) > 0.002f) {
        const float s = SoftCurve(ClampF(p.chin, -1.0f, 1.0f)) * wt;
        addPull(pChin - axisD * (0.04f * faceH), axisD * (0.015f * faceH * s),
                faceW * 0.36f, faceH * 0.28f);
    }

    // 发际线 (-低 / +高)
    if (std::fabs(p.forehead) > 0.002f) {
        const float s = SoftCurve(ClampF(p.forehead, -1.0f, 1.0f)) * wt;
        const Vec2 d = axisD * (-0.014f * faceH * s);
        addPull(pFhC, d, faceW * 0.44f, faceH * 0.26f);
        addPull(pt(109), d * 0.65f, faceW * 0.34f, faceH * 0.22f);
        addPull(pt(338), d * 0.65f, faceW * 0.34f, faceH * 0.22f);
    }

    // ===================================================================
    // 3. 眼睛 (EYES): 大眼(L/R) / 眼高 / 眼宽 / 眼距 / 眼位 / 内眼角(L/R) /
    //                 外眼角(L/R) / 眼倾斜 / 眼睑下至(L/R)
    // ===================================================================
    const Vec2 eL_out = pt(33), eL_in = pt(133), eL_top = pt(159), eL_bot = pt(145);
    const Vec2 eR_in = pt(362), eR_out = pt(263), eR_top = pt(386), eR_bot = pt(374);
    const Vec2 eyeLC = (eL_out + eL_in + eL_top + eL_bot) * 0.25f;
    const Vec2 eyeRC = (eR_in + eR_out + eR_top + eR_bot) * 0.25f;
    const float eyeLW = std::max(0.014f, Len(eL_in - eL_out));
    const float eyeRW = std::max(0.014f, Len(eR_out - eR_in));
    const float eyeRadMul = p.glassesProtect ? 0.86f : 0.96f;

    // 大眼 + 眼高 + 眼宽 (anisotropic eye scaling per eye!)
    {
        const float sL = ClampF(SoftCurve(ClampF(p.bigEye, 0.0f, 1.0f)) +
                                    0.45f * SoftCurve(ClampF(p.bigEyeL, -1.0f, 1.0f)),
                                -0.45f, 1.25f) *
                         wt;
        const float sR = ClampF(SoftCurve(ClampF(p.bigEye, 0.0f, 1.0f)) +
                                    0.45f * SoftCurve(ClampF(p.bigEyeR, -1.0f, 1.0f)),
                                -0.45f, 1.25f) *
                         wt;
        const float eH = SoftCurve(ClampF(p.eyeHeight, -1.0f, 1.0f)) * wt;
        const float eW = SoftCurve(ClampF(p.eyeWidth, -1.0f, 1.0f)) * wt;
        const float sxL = 0.115f * sL + 0.072f * eW;
        const float syL = 0.135f * sL + 0.095f * eH;
        const float sxR = 0.115f * sR + 0.072f * eW;
        const float syR = 0.135f * sR + 0.095f * eH;
        // Asymmetric radius: the field dies out before it reaches the brow
        // (0.55) but reaches further below (1.00), so mid-strength gains visible
        // brightness/openness without pushing the eyebrows up.
        if (std::fabs(sxL) > 0.002f || std::fabs(syL) > 0.002f) {
            addScaleAsym(eyeLC, sxL, syL, eyeLW * eyeRadMul, eyeLW * eyeRadMul * 0.55f,
                         eyeLW * eyeRadMul * 1.00f);
        }
        if (std::fabs(sxR) > 0.002f || std::fabs(syR) > 0.002f) {
            addScaleAsym(eyeRC, sxR, syR, eyeRW * eyeRadMul, eyeRW * eyeRadMul * 0.55f,
                         eyeRW * eyeRadMul * 1.00f);
        }
    }

    // 眼距 (positive widens spacing, negative narrows spacing)
    if (std::fabs(p.eyeDist) > 0.002f) {
        const float s = SoftCurve(ClampF(p.eyeDist, -1.0f, 1.0f)) * wt;
        addPull(eyeLC, axisR * (-0.068f * eyeLW * s), eyeLW * 1.15f * gMul, eyeLW * 0.95f * gMul);
        addPull(eyeRC, axisR * (+0.068f * eyeRW * s), eyeRW * 1.15f * gMul, eyeRW * 0.95f * gMul);
    }

    // 眼位 (vertical position: positive lifts eyes up, negative lowers)
    if (std::fabs(p.eyePosY) > 0.002f) {
        const float s = SoftCurve(ClampF(p.eyePosY, -1.0f, 1.0f)) * wt;
        addPull(eyeLC, axisD * (-0.065f * eyeLW * s), eyeLW * 1.15f * gMul, eyeLW * 1.05f * gMul);
        addPull(eyeRC, axisD * (-0.065f * eyeRW * s), eyeRW * 1.15f * gMul, eyeRW * 1.05f * gMul);
    }

    // 内眼角 (L/R: positive opens inner corner toward nose bridge)
    {
        const float inL = ClampF(SoftCurve(ClampF(p.innerCorner, -1.0f, 1.0f)) +
                                     0.65f * SoftCurve(ClampF(p.innerCornerL, -1.0f, 1.0f)),
                                 -1.4f, 1.4f) *
                          wt;
        const float inR = ClampF(SoftCurve(ClampF(p.innerCorner, -1.0f, 1.0f)) +
                                     0.65f * SoftCurve(ClampF(p.innerCornerR, -1.0f, 1.0f)),
                                 -1.4f, 1.4f) *
                          wt;
        if (std::fabs(inL) > 0.002f) {
            addPull(eL_in, axisR * (+0.068f * eyeLW * inL), eyeLW * 0.48f, eyeLW * 0.44f);
        }
        if (std::fabs(inR) > 0.002f) {
            addPull(eR_in, axisR * (-0.068f * eyeRW * inR), eyeRW * 0.48f, eyeRW * 0.44f);
        }
    }

    // 外眼角 (L/R: positive pulls outer corner outward & subtly up)
    {
        const float outL = ClampF(SoftCurve(ClampF(p.outerCorner, -1.0f, 1.0f)) +
                                      0.65f * SoftCurve(ClampF(p.outerCornerL, -1.0f, 1.0f)),
                                  -1.4f, 1.4f) *
                           wt;
        const float outR = ClampF(SoftCurve(ClampF(p.outerCorner, -1.0f, 1.0f)) +
                                      0.65f * SoftCurve(ClampF(p.outerCornerR, -1.0f, 1.0f)),
                                  -1.4f, 1.4f) *
                           wt;
        if (std::fabs(outL) > 0.002f) {
            addPull(eL_out, axisR * (-0.076f * eyeLW * outL) - axisD * (0.016f * eyeLW * outL),
                    eyeLW * 0.56f * gMul, eyeLW * 0.50f * gMul);
        }
        if (std::fabs(outR) > 0.002f) {
            addPull(eR_out, axisR * (+0.076f * eyeRW * outR) - axisD * (0.016f * eyeRW * outR),
                    eyeRW * 0.56f * gMul, eyeRW * 0.50f * gMul);
        }
    }

    // 眼倾斜 (positive tilts outer corners upward -> cat-eye; negative -> puppy-eye)
    if (std::fabs(p.eyeTilt) > 0.002f) {
        const float s = SoftCurve(ClampF(p.eyeTilt, -1.0f, 1.0f)) * wt;
        addRotate(eyeLC, +0.075f * s, eyeLW * 0.96f * gMul);
        addRotate(eyeRC, -0.075f * s, eyeRW * 0.96f * gMul);
    }

    // 眼睑下至 (L/R: positive gently lowers outer lower eyelid for bigger soft eyes)
    {
        const float llL = ClampF(SoftCurve(ClampF(p.lowerLid, -1.0f, 1.0f)) +
                                     0.65f * SoftCurve(ClampF(p.lowerLidL, -1.0f, 1.0f)),
                                 -1.4f, 1.4f) *
                          wt;
        const float llR = ClampF(SoftCurve(ClampF(p.lowerLid, -1.0f, 1.0f)) +
                                     0.65f * SoftCurve(ClampF(p.lowerLidR, -1.0f, 1.0f)),
                                 -1.4f, 1.4f) *
                          wt;
        if (std::fabs(llL) > 0.002f) {
            const Vec2 pLL = (pt(144) + pt(145)) * 0.5f;
            addPull(pLL, axisD * (+0.062f * eyeLW * llL), eyeLW * 0.50f, eyeLW * 0.42f);
        }
        if (std::fabs(llR) > 0.002f) {
            const Vec2 pLR = (pt(373) + pt(374)) * 0.5f;
            addPull(pLR, axisD * (+0.062f * eyeRW * llR), eyeRW * 0.50f, eyeRW * 0.42f);
        }
    }

    // ===================================================================
    // 4. 鼻子 (NOSE): 瘦鼻 / 瘦鼻翼(L/R) / 窄鼻梁 / 鼻尖 / 正鼻 / 鼻位
    // ===================================================================
    const Vec2 nWingL = pt(129), nWingR = pt(358);
    const float noseW = std::max(0.016f, Len(nWingR - nWingL));
    const Vec2 nBridge = pt(6);

    // 瘦鼻 + 瘦鼻翼(L/R)
    {
        const float baseN = SoftCurve(ClampF(p.noseSlim, 0.0f, 1.0f)) +
                            SoftCurve(ClampF(p.noseWing, -1.0f, 1.0f));
        const float wL =
            ClampF(baseN + 0.65f * SoftCurve(ClampF(p.noseWingL, -1.0f, 1.0f)), -1.1f, 1.3f) * wt;
        const float wR =
            ClampF(baseN + 0.65f * SoftCurve(ClampF(p.noseWingR, -1.0f, 1.0f)), -1.1f, 1.3f) * wt;
        if (std::fabs(wL) > 0.002f) {
            const Vec2 v = pNoseBase - nWingL;
            // Amplitude restored: the reduction went too far and killed the
            // visible effect. Vertical radius kept moderate so the pull still
            // stops short of the nasolabial fold.
            addPull(nWingL + v * 0.08f, v * (0.075f * wL), noseW * 0.65f, noseW * 0.50f);
        }
        if (std::fabs(wR) > 0.002f) {
            const Vec2 v = pNoseBase - nWingR;
            addPull(nWingR + v * 0.08f, v * (0.075f * wR), noseW * 0.65f, noseW * 0.50f);
        }
    }

    // 窄鼻梁 (narrows bridge sides pt 198 / 420 toward pt 6 / 197)
    if (std::fabs(p.noseBridge) > 0.002f) {
        const float s = SoftCurve(ClampF(p.noseBridge, -1.0f, 1.0f)) * wt;
        const Vec2 bL = pt(198), bR = pt(420), bC = pt(197);
        addPull(bL, (bC - bL) * (0.082f * s), noseW * 0.52f, faceH * 0.16f);
        addPull(bR, (bC - bR) * (0.082f * s), noseW * 0.52f, faceH * 0.16f);
    }

    // 鼻尖 (positive refines/sharpens tip slightly; negative widens)
    if (std::fabs(p.noseTip) > 0.002f) {
        const float s = SoftCurve(ClampF(p.noseTip, -1.0f, 1.0f)) * wt;
        addScale(pNoseTip, -0.082f * s, -0.052f * s, noseW * 0.56f, noseW * 0.52f);
    }

    // 正鼻 (horizontal correction of nose center)
    if (std::fabs(p.noseShiftX) > 0.002f) {
        const float s = SoftCurve(ClampF(p.noseShiftX, -1.0f, 1.0f)) * wt;
        const Vec2 nMid = (nBridge + pNoseTip) * 0.5f;
        addPull(nMid, axisR * (0.052f * noseW * s), noseW * 0.95f, faceH * 0.26f);
    }

    // 鼻位 (vertical position: positive raises nose shorter; negative lowers longer)
    if (std::fabs(p.nosePosY) > 0.002f) {
        const float s = SoftCurve(ClampF(p.nosePosY, -1.0f, 1.0f)) * wt;
        addPull(pNoseTip, axisD * (-0.025f * faceH * s), noseW * 0.95f, faceH * 0.22f);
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
        const float s = SoftCurve(ClampF(p.mouthSize, -1.0f, 1.0f)) * wt;
        addScale(mouthC, 0.082f * s, 0.062f * s, mouthW * 0.85f, mouthH * 1.45f);
    }

    // 丰唇 (+ 上唇 / 下唇独立)
    {
        const float up = ClampF(SoftCurve(ClampF(p.lipPlump, -1.0f, 1.0f)) +
                                    0.65f * SoftCurve(ClampF(p.lipPlumpUpper, -1.0f, 1.0f)),
                                -1.4f, 1.4f) *
                         wt;
        const float lo = ClampF(SoftCurve(ClampF(p.lipPlump, -1.0f, 1.0f)) +
                                    0.65f * SoftCurve(ClampF(p.lipPlumpLower, -1.0f, 1.0f)),
                                -1.4f, 1.4f) *
                         wt;
        if (std::fabs(up) > 0.002f) {
            const Vec2 uC = (mTop + pt(13)) * 0.5f;
            addScale(uC, 0.0f, 0.105f * up, mouthW * 0.56f, mouthH * 0.72f);
        }
        if (std::fabs(lo) > 0.002f) {
            const Vec2 lC = (mBot + pt(14)) * 0.5f;
            addScale(lC, 0.0f, 0.105f * lo, mouthW * 0.56f, mouthH * 0.76f);
        }
    }

    // 微笑唇 (mouth corners lifted gently upward & slightly outward)
    if (p.smile > 0.002f) {
        const float s = SoftCurve(ClampF(p.smile, 0.0f, 1.0f)) * wt;
        addPull(mL, axisD * (-0.055f * mouthW * s) - axisR * (0.016f * mouthW * s),
                mouthW * 0.36f, mouthW * 0.34f);
        addPull(mR, axisD * (-0.055f * mouthW * s) + axisR * (0.016f * mouthW * s),
                mouthW * 0.36f, mouthW * 0.34f);
    }

    // 嘴倾斜
    if (std::fabs(p.mouthTilt) > 0.002f) {
        const float s = SoftCurve(ClampF(p.mouthTilt, -1.0f, 1.0f)) * wt;
        addRotate(mouthC, 0.060f * s, mouthW * 0.88f);
    }

    // 嘴平移 (horizontal correction)
    if (std::fabs(p.mouthShiftX) > 0.002f) {
        const float s = SoftCurve(ClampF(p.mouthShiftX, -1.0f, 1.0f)) * wt;
        addPull(mouthC, axisR * (0.045f * mouthW * s), mouthW * 0.90f, mouthH * 1.45f);
    }

    // 嘴位 (vertical position: positive raises mouth, negative lowers)
    if (std::fabs(p.mouthPosY) > 0.002f) {
        const float s = SoftCurve(ClampF(p.mouthPosY, -1.0f, 1.0f)) * wt;
        addPull(mouthC, axisD * (-0.022f * faceH * s), mouthW * 0.92f, mouthH * 1.50f);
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
        const float s = SoftCurve(ClampF(p.browThick, -1.0f, 1.0f)) * wt;
        addScale(bL_mid, 0.0f, 0.105f * s, browLW * 0.70f, browLW * 0.30f);
        addScale(bR_mid, 0.0f, 0.105f * s, browRW * 0.70f, browRW * 0.30f);
    }

    // 眉长 (+ 左/右独立: pulls outer brow tail outward/inward)
    {
        const float blL = ClampF(SoftCurve(ClampF(p.browLength, -1.0f, 1.0f)) +
                                     0.65f * SoftCurve(ClampF(p.browLengthL, -1.0f, 1.0f)),
                                 -1.4f, 1.4f) *
                          wt;
        const float blR = ClampF(SoftCurve(ClampF(p.browLength, -1.0f, 1.0f)) +
                                     0.65f * SoftCurve(ClampF(p.browLengthR, -1.0f, 1.0f)),
                                 -1.4f, 1.4f) *
                          wt;
        if (std::fabs(blL) > 0.002f) {
            addPull(bL_out, axisR * (-0.068f * browLW * blL), browLW * 0.50f, browLW * 0.34f);
        }
        if (std::fabs(blR) > 0.002f) {
            addPull(bR_out, axisR * (+0.068f * browRW * blR), browRW * 0.50f, browRW * 0.34f);
        }
    }

    // 眉距 (positive widens gap between inner brows, negative narrows)
    if (std::fabs(p.browDist) > 0.002f) {
        const float s = SoftCurve(ClampF(p.browDist, -1.0f, 1.0f)) * wt;
        addPull(bL_in, axisR * (-0.068f * browLW * s), browLW * 0.52f, browLW * 0.38f);
        addPull(bR_in, axisR * (+0.068f * browRW * s), browRW * 0.52f, browRW * 0.38f);
    }

    // 眉倾斜 (positive raises brow tails, negative droops)
    if (std::fabs(p.browTilt) > 0.002f) {
        const float s = SoftCurve(ClampF(p.browTilt, -1.0f, 1.0f)) * wt;
        addRotate(bL_mid, +0.068f * s, browLW * 0.76f);
        addRotate(bR_mid, -0.068f * s, browRW * 0.76f);
    }

    // 眉位 (vertical height of whole eyebrows)
    if (std::fabs(p.browPosY) > 0.002f) {
        const float s = SoftCurve(ClampF(p.browPosY, -1.0f, 1.0f)) * wt;
        addPull(bL_mid, axisD * (-0.060f * browLW * s), browLW * 0.76f, browLW * 0.42f);
        addPull(bR_mid, axisD * (-0.060f * browRW * s), browRW * 0.76f, browRW * 0.42f);
    }

    // 眉峰 (+ 左/右独立: lifts/flattens arch peak)
    {
        const float baL = ClampF(SoftCurve(ClampF(p.browArch, -1.0f, 1.0f)) +
                                     0.65f * SoftCurve(ClampF(p.browArchL, -1.0f, 1.0f)),
                                 -1.4f, 1.4f) *
                          wt;
        const float baR = ClampF(SoftCurve(ClampF(p.browArch, -1.0f, 1.0f)) +
                                     0.65f * SoftCurve(ClampF(p.browArchR, -1.0f, 1.0f)),
                                 -1.4f, 1.4f) *
                          wt;
        if (std::fabs(baL) > 0.002f) {
            addPull(bL_mid, axisD * (-0.068f * browLW * baL), browLW * 0.44f, browLW * 0.34f);
        }
        if (std::fabs(baR) > 0.002f) {
            addPull(bR_mid, axisD * (-0.068f * browRW * baR), browRW * 0.44f, browRW * 0.34f);
        }
    }

    if (std::getenv("WARP_DEBUG")) {
        float mx = 0.0f, my = 0.0f;
        for (float v : dispX_) mx = std::max(mx, std::fabs(v));
        for (float v : dispY_) my = std::max(my, std::fabs(v));
        std::printf("[WARP] vface=%.3f slim=%.3f narrow=%.3f wt=%.3f maxAbsX=%.5f maxAbsY=%.5f\n",
                    p.vFace, p.slimFace, p.narrowFace, wt, mx, my);
        std::fflush(stdout);
    }

    // ===================================================================
    // Field guardrails (aspect space, BEFORE the border envelope so both the
    // encoded field and WarpedScreenLandmarks() see identical data):
    //   (a) 2x separable [1 2 1]/4 smoothing -> removes the single-cell spikes
    //       that linear multi-kernel summation leaves behind
    //   (b) local gradient soft-limit -> only the offending cell pairs are
    //       pulled together, so one strong feature never weakens another
    //   (c) temporal EMA -> no jelly wobble on head turns / talking
    // ===================================================================
    {
        // (a) binomial smoothing, 1 pass (2 passes flattened the small-radius
        //     eye / nose kernels along with the spikes they were meant to fix)
        std::vector<float> tmp(dispX_.size());
        for (int pass = 0; pass < 1; ++pass) {
            for (std::vector<float>* f : {&dispX_, &dispY_}) {
                for (int y = 0; y < kGridH; ++y) {
                    const size_t row = (size_t)y * kGridW;
                    for (int x = 0; x < kGridW; ++x) {
                        const float l = (*f)[row + (size_t)std::max(0, x - 1)];
                        const float c = (*f)[row + (size_t)x];
                        const float r = (*f)[row + (size_t)std::min(kGridW - 1, x + 1)];
                        tmp[row + (size_t)x] = (l + 2.0f * c + r) * 0.25f;
                    }
                }
                for (int y = 0; y < kGridH; ++y) {
                    const size_t row = (size_t)y * kGridW;
                    const size_t up = (size_t)std::max(0, y - 1) * kGridW;
                    const size_t dn = (size_t)std::min(kGridH - 1, y + 1) * kGridW;
                    for (int x = 0; x < kGridW; ++x) {
                        (*f)[row + (size_t)x] = (tmp[up + (size_t)x] +
                                                 2.0f * tmp[row + (size_t)x] +
                                                 tmp[dn + (size_t)x]) *
                                                0.25f;
                    }
                }
            }
        }

        // (b) local gradient soft-limit (~half a grid step in aspect space).
        // Only cells carrying a LARGE displacement are clamped: small features
        // such as the eye / nose kernels legitimately have steep local slopes
        // and must not be flattened by a global guardrail.
        const float kMaxGrad = 0.0035f;
        const float kLimitAbove = 0.012f;  // ~23 px at 1920; smaller pushes pass through
        for (int it = 0; it < 3; ++it) {
            for (std::vector<float>* f : {&dispX_, &dispY_}) {
                for (int y = 0; y < kGridH; ++y) {
                    const size_t row = (size_t)y * kGridW;
                    for (int x = 0; x + 1 < kGridW; ++x) {
                        const float d = (*f)[row + (size_t)x + 1] - (*f)[row + (size_t)x];
                        const float a = std::fabs(d);
                        if (a > kMaxGrad &&
                            std::max(std::fabs((*f)[row + (size_t)x]),
                                     std::fabs((*f)[row + (size_t)x + 1])) > kLimitAbove) {
                            const float e = (a - kMaxGrad) * 0.5f * (d > 0.0f ? 1.0f : -1.0f);
                            (*f)[row + (size_t)x] += e;
                            (*f)[row + (size_t)x + 1] -= e;
                        }
                    }
                }
                for (int y = 0; y + 1 < kGridH; ++y) {
                    const size_t row = (size_t)y * kGridW;
                    const size_t nxt = row + kGridW;
                    for (int x = 0; x < kGridW; ++x) {
                        const float d = (*f)[nxt + (size_t)x] - (*f)[row + (size_t)x];
                        const float a = std::fabs(d);
                        if (a > kMaxGrad &&
                            std::max(std::fabs((*f)[row + (size_t)x]),
                                     std::fabs((*f)[nxt + (size_t)x])) > kLimitAbove) {
                            const float e = (a - kMaxGrad) * 0.5f * (d > 0.0f ? 1.0f : -1.0f);
                            (*f)[row + (size_t)x] += e;
                            (*f)[nxt + (size_t)x] -= e;
                        }
                    }
                }
            }
        }

        // (c) temporal EMA (0.50 = ~2 frames to converge)
        const size_t n = dispX_.size();
        if (!hasPrevDisp_ || prevDispX_.size() != n) {
            prevDispX_.assign(dispX_.begin(), dispX_.end());
            prevDispY_.assign(dispY_.begin(), dispY_.end());
            hasPrevDisp_ = true;
        } else {
            const float a = 0.50f;
            for (size_t i = 0; i < n; ++i) {
                dispX_[i] = prevDispX_[i] + (dispX_[i] - prevDispX_[i]) * a;
                dispY_[i] = prevDispY_[i] + (dispY_[i] - prevDispY_[i]) * a;
                prevDispX_[i] = dispX_[i];
                prevDispY_[i] = dispY_[i];
            }
        }
    }

    // ===================================================================
    // Edge-lock envelope (keeps all 4 frame borders mathematically 0.0)
    // + Convert aspect-space dispX to UV space and encode into 16-bit RGBA8
    // ===================================================================
    const float invAspect = 1.0f / std::max(0.01f, aspect);
    const float invMaxDisp = 1.0f / kMaxDisp;
    for (int gy = 0; gy < kGridH; ++gy) {
        const float v = (float)gy * invH;
        const float ey = SmoothStep01(v / 0.05f) * SmoothStep01((1.0f - v) / 0.05f);
        const size_t row = (size_t)gy * kGridW;
        for (int gx = 0; gx < kGridW; ++gx) {
            const float u = (float)gx * invW;
            const float env = ey * SmoothStep01(u / 0.05f) * SmoothStep01((1.0f - u) / 0.05f);
            const size_t idx = row + (size_t)gx;
            const float ux = dispX_[idx] * invAspect * env;
            const float uy = dispY_[idx] * env;
            dispX_[idx] = ux;
            dispY_[idx] = uy;

            const float nx = ClampF(ux * invMaxDisp, -1.0f, 1.0f);
            const float ny = ClampF(uy * invMaxDisp, -1.0f, 1.0f);
            const int qx = std::max(0, std::min(65535, (int)std::lround(32768.0f + nx * 32767.0f)));
            const int qy = std::max(0, std::min(65535, (int)std::lround(32768.0f + ny * 32767.0f)));
            uint8_t* dst = dispRgba_.data() + idx * 4;
            dst[0] = (uint8_t)(qx >> 8);
            dst[1] = (uint8_t)(qx & 0xFF);
            dst[2] = (uint8_t)(qy >> 8);
            dst[3] = (uint8_t)(qy & 0xFF);
        }
    }

    // Forward-warp the 468 screen-space landmarks using 2-step fixed-point inversion
    // of the backward UV displacement field so Makeup & Stickers stay locked on!
    auto sampleBackDisp = [&](float u, float v, float& ox, float& oy) {
        const float fx = ClampF(u, 0.0f, 1.0f) * (kGridW - 1);
        const float fy = ClampF(v, 0.0f, 1.0f) * (kGridH - 1);
        const int x0 = std::min(kGridW - 2, std::max(0, (int)fx));
        const int y0 = std::min(kGridH - 2, std::max(0, (int)fy));
        const float tx = fx - (float)x0;
        const float ty = fy - (float)y0;
        const size_t i00 = (size_t)y0 * kGridW + (size_t)x0;
        const size_t i10 = i00 + 1;
        const size_t i01 = i00 + kGridW;
        const size_t i11 = i01 + 1;
        const float w00 = (1.0f - tx) * (1.0f - ty);
        const float w10 = tx * (1.0f - ty);
        const float w01 = (1.0f - tx) * ty;
        const float w11 = tx * ty;
        ox = dispX_[i00] * w00 + dispX_[i10] * w10 + dispX_[i01] * w01 + dispX_[i11] * w11;
        oy = dispY_[i00] * w00 + dispY_[i10] * w10 + dispY_[i01] * w01 + dispY_[i11] * w11;
    };
    for (int i = 0; i < FaceLandmarks::kCount; ++i) {
        const float x0 = warpedScreenLm_.pts[(size_t)i * 2 + 0];
        const float y0 = warpedScreenLm_.pts[(size_t)i * 2 + 1];
        float x = x0, y = y0;
        for (int it = 0; it < 2; ++it) {
            float dx = 0.0f, dy = 0.0f;
            sampleBackDisp(x, y, dx, dy);
            x = ClampF(x0 - dx, 0.0f, 1.0f);
            y = ClampF(y0 - dy, 0.0f, 1.0f);
        }
        warpedScreenLm_.pts[(size_t)i * 2 + 0] = x;
        warpedScreenLm_.pts[(size_t)i * 2 + 1] = y;
    }

    auto src = gpupixel::SourceImage::CreateFromBuffer(kGridW, kGridH, 4, dispRgba_.data());
    if (src) {
        src->AddSink(filter_, 1);
        dispSource_ = src;
    }

    gpupixel::GPUPixelContext::GetInstance()->SyncRunWithContext([&] {
        gpupixel::GPUPixelGLProgram* prog = filter_->GetGlProgram();
        if (prog) {
            prog->SetUniformValue("warpOn", 1.0f);
            prog->SetUniformValue("maxDisp", kMaxDisp);
        }
    });
}
