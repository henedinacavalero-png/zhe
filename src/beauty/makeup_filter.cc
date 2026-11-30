// ------------------------------------------------------------------
// makeup_filter.cc
// ------------------------------------------------------------------
#include "beauty/makeup_filter.h"

#include "core/gpupixel_context.h"

namespace gpupixel {

namespace {

// Desktop GL only (this build never uses GLES).
const char* kMakeupFragmentShader = R"(
varying vec2 textureCoordinate;
uniform sampler2D inputImageTexture;

uniform float hasFace;
uniform float aspect;

uniform float lipCx;
uniform float lipCy;
uniform float lipAx;
uniform float lipAy;
uniform float lipInAx;
uniform float lipInAy;
uniform float lipAngle;
uniform float lipstick;
uniform float lipR;
uniform float lipG;
uniform float lipB;

uniform float cheekLx;
uniform float cheekLy;
uniform float cheekRx;
uniform float cheekRy;
uniform float cheekRad;
uniform float blusher;

uniform float eyeLx;
uniform float eyeLy;
uniform float eyeRx;
uniform float eyeRy;
uniform float eyeRad;
uniform float brightEye;

vec2 v2(float x, float y) { return vec2(x, y); }

void main() {
  vec4 color = texture2D(inputImageTexture, textureCoordinate);
  if (hasFace < 0.5) {
    gl_FragColor = color;
    return;
  }
  vec3 rgb = color.rgb;

  // Lipstick: tilted ellipse between the mouth corners. Soft edge plus a 0.8
  // ceiling keeps the lip texture visible instead of painting over it.
  if (lipstick > 0.001) {
    vec2 p = textureCoordinate - v2(lipCx, lipCy);
    p.x *= aspect;
    float c = cos(lipAngle), s = sin(lipAngle);
    p = vec2(c * p.x + s * p.y, -s * p.x + c * p.y);
    float a = max(lipAx * aspect, 0.005);
    float b = max(lipAy, 0.004);
    float d = length(vec2(p.x / a, p.y / b));
    // Ring, not a disc: cut out the inner mouth opening so teeth stay clean.
    float ai = max(lipInAx * aspect, 0.004);
    float bi = max(lipInAy, 0.003);
    float di = length(vec2(p.x / ai, p.y / bi));
    float mask = smoothstep(1.05, 0.55, d) * (1.0 - smoothstep(0.95, 0.55, di));
    rgb = mix(rgb, vec3(lipR, lipG, lipB), mask * lipstick * 0.68);
  }

  // Blusher: two soft radial tints on the cheeks.
  if (blusher > 0.001) {
    vec2 dL = textureCoordinate - v2(cheekLx, cheekLy); dL.x *= aspect;
    vec2 dR = textureCoordinate - v2(cheekRx, cheekRy); dR.x *= aspect;
    float mL = smoothstep(cheekRad, 0.0, length(dL));
    float mR = smoothstep(cheekRad, 0.0, length(dR));
    float m = (mL + mR) * blusher * 0.14;
    rgb = mix(rgb, vec3(0.95, 0.52, 0.55), clamp(m, 0.0, 0.16));
  }

  // Bright eye: lift luminance around each eye a little.
  if (brightEye > 0.001) {
    vec2 dL = textureCoordinate - v2(eyeLx, eyeLy); dL.x *= aspect;
    vec2 dR = textureCoordinate - v2(eyeRx, eyeRy); dR.x *= aspect;
    float mL = smoothstep(eyeRad, 0.0, length(dL));
    float mR = smoothstep(eyeRad, 0.0, length(dR));
    float m = (mL + mR) * brightEye * 0.18;
    rgb += (vec3(1.0) - rgb) * clamp(m, 0.0, 0.24);
  }

  gl_FragColor = vec4(rgb, color.a);
})";

}  // namespace

std::shared_ptr<MakeupFilter> MakeupFilter::Create() {
    auto wrapper = std::shared_ptr<MakeupFilter>(new MakeupFilter());
    gpupixel::GPUPixelContext::GetInstance()->SyncRunWithContext([&] {
        wrapper->filter_ = Filter::CreateWithFragmentShaderString(kMakeupFragmentShader);
    });
    if (!wrapper->filter_) return nullptr;
    return wrapper;
}

void MakeupFilter::Upload() {
    if (!filter_) return;
    auto* prog = filter_->GetGlProgram();
    if (!prog) return;

    const MakeupParams p = params_;
    gpupixel::GPUPixelContext::GetInstance()->SyncRunWithContext([&] {
        prog->SetUniformValue("hasFace", p.hasFace ? 1.0f : 0.0f);
        prog->SetUniformValue("aspect", p.aspect);
        prog->SetUniformValue("lipCx", p.lipCx);
        prog->SetUniformValue("lipCy", p.lipCy);
        prog->SetUniformValue("lipAx", p.lipAx);
        prog->SetUniformValue("lipAy", p.lipAy);
        prog->SetUniformValue("lipInAx", p.lipInAx);
        prog->SetUniformValue("lipInAy", p.lipInAy);
        prog->SetUniformValue("lipAngle", p.lipAngle);
        prog->SetUniformValue("lipstick", p.lipstick);
        prog->SetUniformValue("lipR", p.lipR);
        prog->SetUniformValue("lipG", p.lipG);
        prog->SetUniformValue("lipB", p.lipB);
        prog->SetUniformValue("cheekLx", p.cheekLx);
        prog->SetUniformValue("cheekLy", p.cheekLy);
        prog->SetUniformValue("cheekRx", p.cheekRx);
        prog->SetUniformValue("cheekRy", p.cheekRy);
        prog->SetUniformValue("cheekRad", p.cheekR);
        prog->SetUniformValue("blusher", p.blusher);
        prog->SetUniformValue("eyeLx", p.eyeLx);
        prog->SetUniformValue("eyeLy", p.eyeLy);
        prog->SetUniformValue("eyeRx", p.eyeRx);
        prog->SetUniformValue("eyeRy", p.eyeRy);
        prog->SetUniformValue("eyeRad", p.eyeR);
        prog->SetUniformValue("brightEye", p.brightEye);
    });
}

}  // namespace gpupixel