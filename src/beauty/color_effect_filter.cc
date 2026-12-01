// ------------------------------------------------------------------
// color_effect_filter.cc
// ------------------------------------------------------------------
#include "beauty/color_effect_filter.h"

#include <gpupixel/gpupixel.h>

#include "core/gpupixel_context.h"
#include "core/gpupixel_program.h"

#include <cmath>
#include <cstdlib>
#include <string>

namespace {

// Single pass, no extra framebuffers: 1 base fetch + 8 taps for the glow.
// Everything works on premultiplied-free RGB and writes A straight through.
const char* kColorEffectFragmentShader = R"(
    // No `precision` statement here on purpose: the Windows GPUPixel context
    // compiles GLSL 1.20, where `precision` is a syntax error (it silently cost
    // us the whole pass - the shader failed with "0:2 unexpected IDENTIFIER").
    varying vec2 textureCoordinate;
    uniform sampler2D inputImageTexture;
    uniform vec2 texelSize;
    uniform float shadowLift;
    uniform float softGlow;
    uniform float warmth;
    uniform int toneStyle;
    uniform float toneStrength;
    uniform float exposure;   // same semantics as BrightnessFilter
    uniform float ruddy;      // 0..1 skin-weighted warming (offloads CPU copy)

    // Soft S-curve: pulls the mids, protects both ends from clipping.
    vec3 softCurve(vec3 c, float amount) {
        // smoothstep-based S; amount 0..1
        vec3 s = c * c * (3.0 - 2.0 * c);
        return mix(c, s, amount * 0.35);
    }

    vec3 applyTone(vec3 c) {
        if (toneStyle == 0 || toneStrength <= 0.001) return c;

        vec3 graded = c;
        if (toneStyle == 1) {
            // Cool clear: lift blue slightly, pull yellow, skin stays pink.
            graded = vec3(c.r * 0.99, c.g * 1.005, c.b * 1.035);
            graded = softCurve(graded, 0.6);
        } else if (toneStyle == 2) {
            // Warm pink: add a touch of red in the mids, warm the highlights.
            graded = vec3(c.r * 1.045, c.g * 0.995, c.b * 0.985);
            graded = softCurve(graded, 0.5);
        } else {
            // Filmic: gentle contrast, desaturate the extremes, keep skin.
            graded = softCurve(c, 1.0);
            float l = dot(graded, vec3(0.299, 0.587, 0.114));
            graded = mix(vec3(l), graded, 0.92);  // very slight desaturation
        }

        // Natural saturation, applied around luminance so neutrals stay neutral.
        float lum = dot(graded, vec3(0.299, 0.587, 0.114));
        float sat = (toneStyle == 3) ? 0.97 : 1.06;
        graded = mix(vec3(lum), graded, mix(1.0, sat, toneStrength));

        return mix(c, clamp(graded, 0.0, 1.0), toneStrength);
    }

    void main() {
        vec3 base = texture2D(inputImageTexture, textureCoordinate).rgb;

        // ---- 0. skin-weighted ruddy (matches legacy CPU ApplyRuddy math) ----
        if (ruddy > 0.001) {
            float skinW = clamp((base.r - base.b) / 0.1568627, 0.0, 1.0);
            float w = ruddy * skinW;
            base.r = clamp(base.r + (1.0 - base.r) * w * 0.16, 0.0, 1.0);
            base.b = clamp(base.b - base.b * w * 0.1066667, 0.0, 1.0);
        }

        // ---- 1. style grade ----
        vec3 c = applyTone(base);

        // ---- 2. warmth: red up / blue down for positive values ----
        if (abs(warmth) > 0.001) {
            c.r = clamp(c.r + warmth * 0.045, 0.0, 1.0);
            c.g = clamp(c.g + warmth * 0.012, 0.0, 1.0);
            c.b = clamp(c.b - warmth * 0.045, 0.0, 1.0);
        }

        // ---- 3. shadow lift with highlight roll-off ----
        if (shadowLift > 0.001) {
            // Lift proportional to "how dark this pixel is", squared, so pure
            // black hair only moves a little while a backlit face opens up.
            float l = dot(c, vec3(0.299, 0.587, 0.114));
            float lift = shadowLift * 0.55 * (1.0 - l) * (1.0 - l);
            c += vec3(lift);
            // Roll the top end off so the whiteboard behind does not clip flat.
            c = c - shadowLift * 0.10 * c * c * c;
            c = clamp(c, 0.0, 1.0);
        }

        // ---- 4. soft glow: 8 taps, weighted to brighter neighbours ----
        if (softGlow > 0.001) {
            vec3 acc = vec3(0.0);
            float wsum = 0.0;
            // Four taps in a rotated square: half the fetches of the 8-tap ring
            // and visually identical once mixed, which matters at 1080p.
            for (int i = 0; i < 4; ++i) {
                float a = float(i) * 1.570796 + 0.785398;  // 45/135/225/315 deg
                vec2 off = vec2(cos(a), sin(a)) * texelSize * 3.0;
                vec3 s = texture2D(inputImageTexture, textureCoordinate + off).rgb;
                float w = 0.6 + 0.4 * dot(s, vec3(0.299, 0.587, 0.114));
                acc += s * w;
                wsum += w;
            }
            vec3 blurred = acc / max(wsum, 0.0001);
            // Screen-ish blend keeps shadows intact while blooming the highlights.
            vec3 glow = 1.0 - (1.0 - c) * (1.0 - blurred * 0.55);
            float amount = softGlow * 0.5;
            // Only where there is some light, so black cloth does not turn grey.
            amount *= smoothstep(0.02, 0.35, dot(c, vec3(0.299, 0.587, 0.114)));
            c = mix(c, glow, amount);
        }

        // Brightness trim folded in here: one full-screen pass saved.
        c = clamp(c + vec3(exposure), 0.0, 1.0);
        gl_FragColor = vec4(c, 1.0);
    }
)";

}  // namespace

bool ColorEffectFilter::Init(const std::string& name) {
    // A/B switch: BEAUTY_NO_COLOR=1 keeps the classic chain for comparison.
    if (std::getenv("BEAUTY_NO_COLOR")) return false;
    bool ok = false;
    gpupixel::GPUPixelContext::GetInstance()->SyncRunWithContext([&] {
        filter_ = gpupixel::Filter::CreateWithFragmentShaderString(kColorEffectFragmentShader);
        if (filter_) {
            filter_->SetFilterClassName(name);
            ok = true;
        }
    });
    if (!ok) filter_.reset();
    return ok;
}

void ColorEffectFilter::Shutdown() {
    if (!filter_) return;
    auto tmp = filter_;
    filter_.reset();
    gpupixel::GPUPixelContext::GetInstance()->SyncRunWithContext([&] { tmp.reset(); });
}

void ColorEffectFilter::SetImageSize(int width, int height) {
    if (!filter_ || width <= 0 || height <= 0) return;
    if (width == width_ && height == height_) return;
    width_ = width;
    height_ = height;
    gpupixel::GPUPixelContext::GetInstance()->SyncRunWithContext([&] {
        gpupixel::GPUPixelGLProgram* p = filter_->GetGlProgram();
        if (!p) return;
        p->SetUniformValue("texelSize",
                           gpupixel::Vector2(1.0f / (float)width_, 1.0f / (float)height_));
    });
}

void ColorEffectFilter::SetExposure(float exposure) {
    if (!filter_) return;
    if (std::fabs(exposure - exposure_) < 0.002f) return;
    exposure_ = exposure;
    gpupixel::GPUPixelContext::GetInstance()->SyncRunWithContext([&] {
        gpupixel::GPUPixelGLProgram* prog = filter_->GetGlProgram();
        if (prog) prog->SetUniformValue("exposure", exposure_);
    });
}

void ColorEffectFilter::SetRuddy(float ruddy) {
    if (!filter_) return;
    if (std::fabs(ruddy - ruddy_) < 0.002f) return;
    ruddy_ = ruddy;
    gpupixel::GPUPixelContext::GetInstance()->SyncRunWithContext([&] {
        gpupixel::GPUPixelGLProgram* prog = filter_->GetGlProgram();
        if (prog) prog->SetUniformValue("ruddy", ruddy_);
    });
}

void ColorEffectFilter::SetParams(float shadowLift, float softGlow, float warmth, int toneStyle,
                                  float toneStrength) {
    if (!filter_) return;
    const bool changed = std::fabs(shadowLift - shadowLift_) > 0.002f ||
                         std::fabs(softGlow - softGlow_) > 0.002f ||
                         std::fabs(warmth - warmth_) > 0.002f || toneStyle != toneStyle_ ||
                         std::fabs(toneStrength - toneStrength_) > 0.002f;
    if (!changed) return;

    shadowLift_ = shadowLift;
    softGlow_ = softGlow;
    warmth_ = warmth;
    toneStyle_ = toneStyle;
    toneStrength_ = toneStrength;

    gpupixel::GPUPixelContext::GetInstance()->SyncRunWithContext([&] {
        gpupixel::GPUPixelGLProgram* p = filter_->GetGlProgram();
        if (!p) return;
        p->SetUniformValue("shadowLift", shadowLift_);
        p->SetUniformValue("softGlow", softGlow_);
        p->SetUniformValue("warmth", warmth_);
        p->SetUniformValue("toneStyle", toneStyle_);
        p->SetUniformValue("toneStrength", toneStrength_);
    });
}