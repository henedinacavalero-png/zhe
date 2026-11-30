// ------------------------------------------------------------------
// face_warp_filter.cc
// ------------------------------------------------------------------
#include "beauty/face_warp_filter.h"

#include "core/gpupixel_context.h"

namespace gpupixel {

namespace {

// Desktop GL only (this build never uses GLES).
const char* kFaceWarpFragmentShader = R"(
varying vec2 textureCoordinate;
uniform sampler2D inputImageTexture;

uniform float hasFace;
uniform float aspect;
uniform float faceCx;
uniform float faceCy;
uniform float faceR;
uniform float eyeLx;
uniform float eyeLy;
uniform float eyeRx;
uniform float eyeRy;
uniform float eyeRr;
uniform float cheekLx;
uniform float cheekLy;
uniform float cheekRx;
uniform float cheekRy;
uniform float chinX;
uniform float chinY;
uniform float chinHalfW;
uniform float noseLx;
uniform float noseLy;
uniform float noseRx;
uniform float noseRy;
uniform float noseHalfW;
uniform float slim;
uniform float bigEye;
uniform float chinAmt;
uniform float noseAmt;

vec2 v2(float x, float y) { return vec2(x, y); }

// Aspect-correct distance so a circular radius stays circular on 16:9.
float adist(vec2 a, vec2 b) {
  vec2 d = a - b;
  d.x *= aspect;
  return length(d);
}

void main() {
  vec2 uv = textureCoordinate;
  if (hasFace < 0.5) {
    gl_FragColor = texture2D(inputImageTexture, uv);
    return;
  }

  // Thin face: pull the sample outward near the cheeks so the face reads narrower.
  if (slim > 0.001) {
    float rl = smoothstep(1.0, 0.0, adist(uv, v2(cheekLx, cheekLy)) / faceR);
    float rr = smoothstep(1.0, 0.0, adist(uv, v2(cheekRx, cheekRy)) / faceR);
    uv.x += (cheekLx < faceCx ? 1.0 : -1.0) * rl * slim * 0.012;
    uv.x += (cheekRx < faceCx ? 1.0 : -1.0) * rr * slim * 0.012;
  }

  // Big eye: radial magnification around each eye centre.
  if (bigEye > 0.001) {
    vec2 eL = v2(eyeLx, eyeLy);
    vec2 dL = uv - eL; dL.x *= aspect;
    float wL = smoothstep(eyeRr, 0.0, length(dL));
    uv -= (uv - eL) * wL * bigEye * 0.060;

    vec2 eR = v2(eyeRx, eyeRy);
    vec2 dR = uv - eR; dR.x *= aspect;
    float wR = smoothstep(eyeRr, 0.0, length(dR));
    uv -= (uv - eR) * wR * bigEye * 0.060;
  }

  // Chin: lift slightly and narrow the jaw around the chin point.
  if (chinAmt > 0.001) {
    vec2 cp = v2(chinX, chinY);
    float w = smoothstep(1.4, 0.0, adist(uv, cp) / max(chinHalfW, 0.02));
    uv.y += w * chinAmt * 0.008;
    uv.x += (uv.x < chinX ? 1.0 : -1.0) * w * chinAmt * 0.004;
  }

  // Nose: pinch between the nostril points. The direction has to come from the
  // geometry, not from the "L/R" names: with a mirrored frame noseLx can sit
  // right of the face centre, and a fixed push would widen the nose instead.
  if (noseAmt > 0.001) {
    float dL = adist(uv, v2(noseLx, noseLy)) / max(noseHalfW, 0.02);
    float dR = adist(uv, v2(noseRx, noseRy)) / max(noseHalfW, 0.02);
    float dirL = (noseLx < faceCx) ? 1.0 : -1.0;
    float dirR = (noseRx < faceCx) ? 1.0 : -1.0;
    uv.x += smoothstep(1.0, 0.0, dL) * noseAmt * 0.004 * dirL;
    uv.x += smoothstep(1.0, 0.0, dR) * noseAmt * 0.004 * dirR;
  }

  gl_FragColor = texture2D(inputImageTexture, clamp(uv, vec2(0.001), vec2(0.999)));
})";

}  // namespace

std::shared_ptr<FaceWarpFilter> FaceWarpFilter::Create() {
    auto wrapper = std::shared_ptr<FaceWarpFilter>(new FaceWarpFilter());
    // CreateWithFragmentShaderString() does NOT enter the GL context itself
    // (unlike the per-filter Create() helpers), so it has to be wrapped or it
    // touches GL on a thread with no current context and crashes.
    gpupixel::GPUPixelContext::GetInstance()->SyncRunWithContext([&] {
        wrapper->filter_ = Filter::CreateWithFragmentShaderString(kFaceWarpFragmentShader);
    });
    if (!wrapper->filter_) return nullptr;
    return wrapper;
}

void FaceWarpFilter::Upload() {
    if (!filter_) return;
    auto* prog = filter_->GetGlProgram();
    if (!prog) return;

    const FaceWarpParams p = params_;
    gpupixel::GPUPixelContext::GetInstance()->SyncRunWithContext([&] {
        prog->SetUniformValue("hasFace", p.hasFace ? 1.0f : 0.0f);
        prog->SetUniformValue("aspect", p.aspect);
        prog->SetUniformValue("faceCx", p.faceCx);
        prog->SetUniformValue("faceCy", p.faceCy);
        prog->SetUniformValue("faceR", p.faceR);
        prog->SetUniformValue("eyeLx", p.eyeLx);
        prog->SetUniformValue("eyeLy", p.eyeLy);
        prog->SetUniformValue("eyeRx", p.eyeRx);
        prog->SetUniformValue("eyeRy", p.eyeRy);
        prog->SetUniformValue("eyeRr", p.eyeR);
        prog->SetUniformValue("cheekLx", p.cheekLx);
        prog->SetUniformValue("cheekLy", p.cheekLy);
        prog->SetUniformValue("cheekRx", p.cheekRx);
        prog->SetUniformValue("cheekRy", p.cheekRy);
        prog->SetUniformValue("chinX", p.chinX);
        prog->SetUniformValue("chinY", p.chinY);
        prog->SetUniformValue("chinHalfW", p.chinHalfW);
        prog->SetUniformValue("noseLx", p.noseLx);
        prog->SetUniformValue("noseLy", p.noseLy);
        prog->SetUniformValue("noseRx", p.noseRx);
        prog->SetUniformValue("noseRy", p.noseRy);
        prog->SetUniformValue("noseHalfW", p.noseHalfW);
        prog->SetUniformValue("slim", p.slim);
        prog->SetUniformValue("bigEye", p.bigEye);
        prog->SetUniformValue("chinAmt", p.chin);
        prog->SetUniformValue("noseAmt", p.nose);
    });
}

}  // namespace gpupixel