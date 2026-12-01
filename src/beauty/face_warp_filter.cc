// ------------------------------------------------------------------
// face_warp_filter.cc
// ------------------------------------------------------------------
#include "beauty/face_warp_filter.h"

#include <gpupixel/gpupixel.h>

#include "core/gpupixel_context.h"
#include "core/gpupixel_program.h"

#include <algorithm>
#include <cmath>

namespace {

// Single-pass GLSL 1.20 (NEVER write `precision` or reserved word `active`!).
const char* kFaceWarpFragmentShader = R"(
    varying vec2 textureCoordinate;
    uniform sampler2D inputImageTexture;

    uniform float warpActive;
    uniform float aspect;
    uniform float weight;

    // 8 lower-jaw pull pairs (4 left + 4 right), all strictly below glasses rims:
    // jawCenter[i*2..+1] = inward-shifted centre in aspect space
    // jawDelta[i*2..+1]  = displacement vector (already scaled by slimFace * weight)
    // jawRad[i]          = compact C2 radius in aspect space
    uniform float slimOn;
    uniform float jawCenter[16];
    uniform float jawDelta[16];
    uniform float jawRad[8];

    // 2 eyes (tight radius inside glasses lens)
    uniform float bigEyeOn;
    uniform vec4 eyeL;  // (cx, cy, radius, delta)
    uniform vec4 eyeR;

    // 2 nostril wings (ultra-local)
    uniform float noseOn;
    uniform vec4 noseL;  // (cx, cy, dx, dy)
    uniform vec4 noseR;
    uniform float noseRad;

    // Chin sculpt (vertical along face axis)
    uniform float chinOn;
    uniform vec4 chinVec;  // (cx, cy, dx, dy)
    uniform float chinRad;

    // Subtle mouth-corner smile lift (ultra-local)
    uniform float smileOn;
    uniform vec4 smileL;   // (cx, cy, dx, dy)
    uniform vec4 smileR;
    uniform float smileRad;

    // Hairline / forehead adjust (strictly above eyebrows & glasses)
    uniform float foreheadOn;
    uniform vec4 fhC;      // (cx, cy, dx, dy) centre hairline (pt 10)
    uniform vec4 fhL;      // left hairline (pt 109)
    uniform vec4 fhR;      // right hairline (pt 338)
    uniform float fhRad;

    vec2 smoothPull(vec2 p, vec2 c, vec2 delta, float rad) {
        vec2 d = p - c;
        float r2 = dot(d, d) / max(rad * rad, 1e-6);
        if (r2 >= 1.0) return p;
        float w = 1.0 - r2;
        return p - delta * (w * w);
    }

    vec2 enlargeEye(vec2 p, vec4 e) {
        vec2 d = p - e.xy;
        float r2 = dot(d, d) / max(e.z * e.z, 1e-6);
        if (r2 >= 1.0) return p;
        float w = 1.0 - r2;
        float scale = 1.0 - (w * w) * e.w;
        return e.xy + d * scale;
    }

    void main() {
        vec2 uv = textureCoordinate;
        if (warpActive < 0.5 || weight <= 0.01) {
            gl_FragColor = texture2D(inputImageTexture, uv);
            return;
        }

        vec2 p = vec2(uv.x * aspect, uv.y);

        if (slimOn > 0.5) {
            for (int i = 0; i < 8; ++i) {
                vec2 c = vec2(jawCenter[i * 2], jawCenter[i * 2 + 1]);
                vec2 dl = vec2(jawDelta[i * 2], jawDelta[i * 2 + 1]);
                p = smoothPull(p, c, dl, jawRad[i]);
            }
        }

        if (chinOn > 0.5) {
            p = smoothPull(p, chinVec.xy, chinVec.zw, chinRad);
        }

        if (foreheadOn > 0.5) {
            p = smoothPull(p, fhC.xy, fhC.zw, fhRad);
            p = smoothPull(p, fhL.xy, fhL.zw, fhRad * 0.85);
            p = smoothPull(p, fhR.xy, fhR.zw, fhRad * 0.85);
        }

        if (smileOn > 0.5) {
            p = smoothPull(p, smileL.xy, smileL.zw, smileRad);
            p = smoothPull(p, smileR.xy, smileR.zw, smileRad);
        }

        if (noseOn > 0.5) {
            p = smoothPull(p, noseL.xy, noseL.zw, noseRad);
            p = smoothPull(p, noseR.xy, noseR.zw, noseRad);
        }

        if (bigEyeOn > 0.5) {
            p = enlargeEye(p, eyeL);
            p = enlargeEye(p, eyeR);
        }

        vec2 sampleUv = clamp(vec2(p.x / aspect, p.y), vec2(0.0), vec2(1.0));
        gl_FragColor = texture2D(inputImageTexture, sampleUv);
    }
)";

}  // namespace

bool FaceWarpFilter::Init(const std::string& name) {
    bool ok = false;
    gpupixel::GPUPixelContext::GetInstance()->SyncRunWithContext([&] {
        filter_ = gpupixel::Filter::CreateWithFragmentShaderString(kFaceWarpFragmentShader);
        if (filter_) {
            filter_->SetFilterClassName(name);
            ok = true;
        }
    });
    if (!ok) filter_.reset();
    return ok;
}

void FaceWarpFilter::Shutdown() {
    if (!filter_) return;
    auto f = filter_;
    filter_.reset();
    gpupixel::GPUPixelContext::GetInstance()->SyncRunWithContext([&] { f.reset(); });
}

void FaceWarpFilter::SetImageSize(int width, int height) {
    if (width > 0 && height > 0) {
        width_ = width;
        height_ = height;
    }
}

void FaceWarpFilter::Update(const FaceLandmarks& lm, const TransformParams& xf,
                            const FaceWarpParams& p) {
    if (!filter_) return;
    const bool wantSlim = p.slimFace > 0.001f;
    const bool wantEye = p.bigEye > 0.001f;
    const bool wantNose = p.noseSlim > 0.001f;
    const bool wantChin = std::fabs(p.chin) > 0.001f;
    const bool wantSmile = p.smile > 0.001f;
    const bool wantForehead = std::fabs(p.forehead) > 0.001f;
    const bool want = wantSlim || wantEye || wantNose || wantChin || wantSmile || wantForehead;
    const bool on = want && lm.valid && lm.weight > 0.015f;

    if (!on) {
        if (wasActive_) {
            wasActive_ = false;
            gpupixel::GPUPixelContext::GetInstance()->SyncRunWithContext([&] {
                gpupixel::GPUPixelGLProgram* prog = filter_->GetGlProgram();
                if (prog) prog->SetUniformValue("warpActive", 0.0f);
            });
        }
        return;
    }
    wasActive_ = true;

    const float aspect = (float)width_ / (float)std::max(1, height_);
    auto ptAp = [&](int id, float& ox, float& oy) {
        float x = lm.pts[id * 2 + 0];
        float y = lm.pts[id * 2 + 1];
        TransformFilter::MapPointForward(xf, aspect, x, y);
        ox = x * aspect;
        oy = y;
    };

    // ---- 1. Lower-jaw Slim Face (8 inward-shifted C2 kernels below glasses) ----
    // Left contour:  58 (lower cheek), 172 (jaw angle), 136 (lower jaw), 150 (pre-chin)
    // Right contour: 288, 397, 365, 379 (exact MediaPipe mirrors)
    // Midline anchors: 2 (nose base), 0 (upper lip), 17 (lower lip), 175 (chin core)
    static const int kJawSrc[8] = {58, 288, 172, 397, 136, 365, 150, 379};
    static const int kJawDst[8] = {2, 2, 0, 0, 17, 17, 175, 175};
    static const float kJawGain[8] = {0.82f, 0.82f, 1.00f, 1.00f, 0.95f, 0.95f, 0.72f, 0.72f};

    // Restrained safe cap: max 6.8% of half-jaw width at slider 10.
    const float slimGain = 0.068f * std::min(1.0f, p.slimFace) * lm.weight;
    float jawCenter[16] = {};
    float jawDelta[16] = {};
    float jawRad[8] = {};
    for (int i = 0; i < 8; ++i) {
        float sx, sy, dx, dy;
        ptAp(kJawSrc[i], sx, sy);
        ptAp(kJawDst[i], dx, dy);
        const float vx = dx - sx;
        const float vy = dy - sy;
        const float halfW = std::hypot(vx, vy);
        // Shift centre 18% inward + compact radius 0.56*halfW -> reaches only
        // 0.38*halfW outside jaw with C2 decay (zero whiteboard/glasses warp).
        jawCenter[i * 2 + 0] = sx + vx * 0.18f;
        jawCenter[i * 2 + 1] = sy + vy * 0.18f;
        jawDelta[i * 2 + 0] = vx * slimGain * kJawGain[i];
        jawDelta[i * 2 + 1] = vy * slimGain * kJawGain[i];
        jawRad[i] = std::max(0.012f, halfW * 0.56f);
    }

    // ---- 2. Tight-socket Big Eye (stays inside glasses rims) ----
    auto buildEye = [&](int c0, int c1, int top, int bot, float out[4]) {
        float x0, y0, x1, y1, xt, yt, xb, yb;
        ptAp(c0, x0, y0);
        ptAp(c1, x1, y1);
        ptAp(top, xt, yt);
        ptAp(bot, xb, yb);
        const float cx = (x0 + x1 + xt + xb) * 0.25f;
        const float cy = (y0 + y1 + yt + yb) * 0.25f;
        const float ew = std::hypot(x1 - x0, y1 - y0);
        // 0.72 * eyeWidth stays strictly inside even close-fitting round glasses rims.
        out[0] = cx;
        out[1] = cy;
        out[2] = std::max(0.010f, ew * 0.72f);
        out[3] = 0.16f * std::min(1.0f, p.bigEye) * lm.weight;
    };
    float eyeL[4] = {}, eyeR[4] = {};
    buildEye(33, 133, 159, 145, eyeL);
    buildEye(362, 263, 386, 374, eyeR);

    // ---- 3. Ultra-local Slim Nose (nostril wings 129/358 -> nose base 2) ----
    float nLx, nLy, nRx, nRy, nCx, nCy;
    ptAp(129, nLx, nLy);
    ptAp(358, nRx, nRy);
    ptAp(2, nCx, nCy);
    const float noseGain = 0.11f * std::min(1.0f, p.noseSlim) * lm.weight;
    const float nLvx = nCx - nLx, nLvy = nCy - nLy;
    const float nRvx = nCx - nRx, nRvy = nCy - nRy;
    const float noseRad = std::max(0.008f, 0.5f * (std::hypot(nLvx, nLvy) + std::hypot(nRvx, nRvy)) * 1.10f);
    const float noseL[4] = {nLx + nLvx * 0.12f, nLy + nLvy * 0.12f, nLvx * noseGain, nLvy * noseGain};
    const float noseR[4] = {nRx + nRvx * 0.12f, nRy + nRvy * 0.12f, nRvx * noseGain, nRvy * noseGain};

    // ---- 4. Local Chin Sculpt (along noseRoot 168 -> chin 152 axis) ----
    float topX, topY, chinX, chinY;
    ptAp(168, topX, topY);
    ptAp(152, chinX, chinY);
    const float ax = chinX - topX;
    const float ay = chinY - topY;
    const float faceH = std::max(0.03f, std::hypot(ax, ay));
    const float ux = ax / faceH;
    const float uy = ay / faceH;
    const float chinSigned = std::max(-1.0f, std::min(1.0f, p.chin));
    const float chinShift = 0.065f * faceH * chinSigned * lm.weight;
    const float chinRad = std::max(0.015f, faceH * 0.28f);
    const float chinVec[4] = {chinX - ux * (0.05f * faceH), chinY - uy * (0.05f * faceH),
                              ux * chinShift, uy * chinShift};

    // ---- 5. Subtle Smile Lift (mouth corners 61 & 291 along -axis = upward) ----
    float mLx, mLy, mRx, mRy;
    ptAp(61, mLx, mLy);
    ptAp(291, mRx, mRy);
    const float lipW = std::max(0.02f, std::hypot(mRx - mLx, mRy - mLy));
    const float smileShift = 0.075f * lipW * std::min(1.0f, p.smile) * lm.weight;
    const float smileRad = std::max(0.009f, lipW * 0.34f);
    const float smileL[4] = {mLx, mLy, -ux * smileShift, -uy * smileShift};
    const float smileR[4] = {mRx, mRy, -ux * smileShift, -uy * smileShift};

    // ---- 6. Forehead / Hairline (pt 10 / 109 / 338, strictly above brows & glasses) ----
    // forehead < 0 lowers hairline (+axis downward); forehead > 0 raises hairline (-axis upward).
    float fCx, fCy, fLx, fLy, fRx, fRy;
    ptAp(10, fCx, fCy);
    ptAp(109, fLx, fLy);
    ptAp(338, fRx, fRy);
    const float fhSigned = std::max(-1.0f, std::min(1.0f, p.forehead));
    const float fhShift = -0.055f * faceH * fhSigned * lm.weight;
    const float fhRad = std::max(0.016f, faceH * 0.25f);
    const float fhC[4] = {fCx, fCy, ux * fhShift, uy * fhShift};
    const float fhL[4] = {fLx, fLy, ux * fhShift * 0.78f, uy * fhShift * 0.78f};
    const float fhR[4] = {fRx, fRy, ux * fhShift * 0.78f, uy * fhShift * 0.78f};

    gpupixel::GPUPixelContext::GetInstance()->SyncRunWithContext([&] {
        gpupixel::GPUPixelGLProgram* prog = filter_->GetGlProgram();
        if (!prog) return;
        prog->SetUniformValue("warpActive", 1.0f);
        prog->SetUniformValue("aspect", aspect);
        prog->SetUniformValue("weight", lm.weight);
        prog->SetUniformValue("slimOn", wantSlim ? 1.0f : 0.0f);
        prog->SetUniformValue("jawCenter", jawCenter, 16);
        prog->SetUniformValue("jawDelta", jawDelta, 16);
        prog->SetUniformValue("jawRad", jawRad, 8);
        prog->SetUniformValue("bigEyeOn", wantEye ? 1.0f : 0.0f);
        prog->SetUniformValue("eyeL", eyeL[0], eyeL[1], eyeL[2], eyeL[3]);
        prog->SetUniformValue("eyeR", eyeR[0], eyeR[1], eyeR[2], eyeR[3]);
        prog->SetUniformValue("noseOn", wantNose ? 1.0f : 0.0f);
        prog->SetUniformValue("noseL", noseL[0], noseL[1], noseL[2], noseL[3]);
        prog->SetUniformValue("noseR", noseR[0], noseR[1], noseR[2], noseR[3]);
        prog->SetUniformValue("noseRad", noseRad);
        prog->SetUniformValue("chinOn", wantChin ? 1.0f : 0.0f);
        prog->SetUniformValue("chinVec", chinVec[0], chinVec[1], chinVec[2], chinVec[3]);
        prog->SetUniformValue("chinRad", chinRad);
        prog->SetUniformValue("smileOn", wantSmile ? 1.0f : 0.0f);
        prog->SetUniformValue("smileL", smileL[0], smileL[1], smileL[2], smileL[3]);
        prog->SetUniformValue("smileR", smileR[0], smileR[1], smileR[2], smileR[3]);
        prog->SetUniformValue("smileRad", smileRad);
        prog->SetUniformValue("foreheadOn", wantForehead ? 1.0f : 0.0f);
        prog->SetUniformValue("fhC", fhC[0], fhC[1], fhC[2], fhC[3]);
        prog->SetUniformValue("fhL", fhL[0], fhL[1], fhL[2], fhL[3]);
        prog->SetUniformValue("fhR", fhR[0], fhR[1], fhR[2], fhR[3]);
        prog->SetUniformValue("fhRad", fhRad);
    });
}
