// ------------------------------------------------------------------
// color_effect_filter.cc
// ------------------------------------------------------------------
#include "beauty/color_effect_filter.h"

#include <gpupixel/gpupixel.h>

#include "beauty/cube_lut.h"
#include "core/gpupixel_context.h"
#include "core/gpupixel_program.h"
#include "log.h"

#include <cmath>
#include <cstdlib>
#include <string>

const char* ToneStyleNameZh(int index) {
    static const char* const kNames[kToneStyleCount] = {
        "原色",     "清透冷白", "暖光粉嫩", "高级质感", "奶油柔肌",
        "日系通透", "元气蜜桃", "法式冷调", "复古胶片", "清晰课堂",
    };
    if (index < 0 || index >= kToneStyleCount) return kNames[0];
    return kNames[index];
}

namespace {

// Single-pass 2-texture GLSL 1.20 fragment shader.
// IMPORTANT: Never add a `precision` declaration here - Windows GPUPixel
// compiles GLSL 1.20 where `precision` is a syntax error that silently drops
// the entire pass.
const char* kColorEffectFragmentShader = R"(
    varying vec2 textureCoordinate;
    varying vec2 textureCoordinate1;
    uniform sampler2D inputImageTexture;
    uniform sampler2D inputImageTexture1;  // 2D-unwrapped 3D .cube LUT strip (N*N x N)

    uniform vec2 texelSize;
    uniform float shadowLift;
    uniform float highlightRoll;
    uniform float faceLight;
    uniform float softGlow;
    uniform float contrast;
    uniform float vibrance;
    uniform float warmth;
    uniform float tint;
    uniform int toneStyle;
    uniform float toneStrength;
    uniform float lutStrength;
    uniform float lutSize;
    uniform float exposure;
    uniform float ruddy;

    vec3 softCurve(vec3 c, float amount) {
        vec3 s = c * c * (3.0 - 2.0 * c);
        return mix(c, s, amount * 0.35);
    }

    vec3 sampleLut3D(vec3 rgb, float N) {
        vec3 c = clamp(rgb, 0.0, 1.0);
        float bScaled = c.b * (N - 1.0);
        float b0 = floor(bScaled);
        float b1 = min(b0 + 1.0, N - 1.0);
        float bf = bScaled - b0;
        float invW = 1.0 / (N * N);
        float u0 = (b0 * N + 0.5 + c.r * (N - 1.0)) * invW;
        float u1 = (b1 * N + 0.5 + c.r * (N - 1.0)) * invW;
        float v  = (0.5 + c.g * (N - 1.0)) / N;
        vec3 s0 = texture2D(inputImageTexture1, vec2(u0, v)).rgb;
        vec3 s1 = texture2D(inputImageTexture1, vec2(u1, v)).rgb;
        return mix(s0, s1, bf);
    }

    vec3 applyTone(vec3 c) {
        if (toneStyle == 0 || toneStrength <= 0.001) return c;

        vec3 graded = c;
        float sat = 1.05;
        if (toneStyle == 1) {
            // 清透冷白: clean cool white, de-yellow skin
            graded = vec3(c.r * 0.99, c.g * 1.005, c.b * 1.035);
            graded = softCurve(graded, 0.6);
            sat = 1.06;
        } else if (toneStyle == 2) {
            // 暖光粉嫩: soft rosy warm midtones
            graded = vec3(c.r * 1.045, c.g * 0.995, c.b * 0.985);
            graded = softCurve(graded, 0.5);
            sat = 1.06;
        } else if (toneStyle == 3) {
            // 高级质感: gentle filmic contrast, slightly restrained saturation
            graded = softCurve(c, 1.0);
            float l = dot(graded, vec3(0.299, 0.587, 0.114));
            graded = mix(vec3(l), graded, 0.92);
            sat = 0.97;
        } else if (toneStyle == 4) {
            // 奶油柔肌: lifted ivory shadows, creamy skin highlights
            graded = c * 0.94 + vec3(0.055, 0.048, 0.042);
            graded = vec3(graded.r * 1.02, graded.g * 1.005, graded.b * 0.985);
            graded = softCurve(graded, 0.35);
            sat = 0.96;
        } else if (toneStyle == 5) {
            // 日系通透: airy lifted mids, cool cyan-blue shadow wash
            float l = dot(c, vec3(0.299, 0.587, 0.114));
            float sh = (1.0 - l) * (1.0 - l);
            graded = c + vec3(0.015, 0.032, 0.050) * sh + vec3(0.025);
            graded = softCurve(graded, 0.45);
            sat = 1.02;
        } else if (toneStyle == 6) {
            // 元气蜜桃: fresh coral-peach midtone glow
            float l = dot(c, vec3(0.299, 0.587, 0.114));
            float mid = 4.0 * l * (1.0 - l);
            graded = c + vec3(0.055, 0.018, 0.005) * mid;
            graded = softCurve(graded, 0.55);
            sat = 1.10;
        } else if (toneStyle == 7) {
            // 法式冷调: matte cool shadows, neutral clean skin
            float l = dot(c, vec3(0.299, 0.587, 0.114));
            float sh = clamp(1.0 - l * 1.4, 0.0, 1.0);
            graded = c * 0.96 + vec3(0.020, 0.025, 0.045) * sh + vec3(0.015);
            graded = softCurve(graded, 0.75);
            sat = 0.90;
        } else if (toneStyle == 8) {
            // 复古胶片: teal-tinted lifted blacks + warm golden highlights
            float l = dot(c, vec3(0.299, 0.587, 0.114));
            vec3 tintShadow = vec3(0.015, 0.035, 0.040) * (1.0 - l);
            vec3 tintHigh = vec3(0.045, 0.022, -0.015) * (l * l);
            graded = c * 0.95 + tintShadow + tintHigh + vec3(0.015);
            graded = softCurve(graded, 0.85);
            sat = 0.93;
        } else {
            // 清晰课堂 (9): crisp anti-haze clarity, controlled highlights, clean skin
            graded = (c - vec3(0.5)) * 1.08 + vec3(0.5);
            graded = vec3(graded.r * 1.005, graded.g * 1.005, graded.b * 1.015);
            graded = graded - 0.04 * graded * graded * graded;
            sat = 1.04;
        }

        float lum = dot(graded, vec3(0.299, 0.587, 0.114));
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

        // ---- 1. built-in portrait style grade ----
        vec3 c = applyTone(base);

        // ---- 1b. custom .cube 3D LUT ----
        if (lutStrength > 0.001 && lutSize >= 2.0) {
            vec3 lutCol = sampleLut3D(c, lutSize);
            c = mix(c, lutCol, lutStrength);
        }

        // ---- 2. white balance: warmth (blue<->amber) & tint (green<->magenta) ----
        if (abs(warmth) > 0.001) {
            c.r = clamp(c.r + warmth * 0.045, 0.0, 1.0);
            c.g = clamp(c.g + warmth * 0.012, 0.0, 1.0);
            c.b = clamp(c.b - warmth * 0.045, 0.0, 1.0);
        }
        if (abs(tint) > 0.001) {
            c.r = clamp(c.r + tint * 0.025, 0.0, 1.0);
            c.g = clamp(c.g - tint * 0.045, 0.0, 1.0);
            c.b = clamp(c.b + tint * 0.025, 0.0, 1.0);
        }

        // ---- 3. shadow lift & highlight roll-off (anti-whiteboard glare) ----
        if (shadowLift > 0.001) {
            float l = dot(c, vec3(0.299, 0.587, 0.114));
            float lift = shadowLift * 0.55 * (1.0 - l) * (1.0 - l);
            c += vec3(lift);
            c = c - shadowLift * 0.10 * c * c * c;
            c = clamp(c, 0.0, 1.0);
        }
        if (highlightRoll > 0.001) {
            float l = dot(c, vec3(0.299, 0.587, 0.114));
            float hiMask = smoothstep(0.55, 1.0, l);
            // Pull blown highlights down gently while keeping midtone skin crisp.
            float pull = highlightRoll * 0.28 * hiMask * hiMask;
            c = clamp(c - vec3(pull), 0.0, 1.0);
        }

        // ---- 3b. virtual ring-light face fill ----
        if (faceLight > 0.001) {
            vec2 d = (textureCoordinate - vec2(0.50, 0.45)) * vec2(1.15, 1.45);
            float radial = smoothstep(0.85, 0.0, length(d));
            float l = dot(c, vec3(0.299, 0.587, 0.114));
            // Protect pure highlights and deep black hair from washing out.
            float toneMask = smoothstep(0.03, 0.25, l) * (1.0 - l * 0.65);
            c = clamp(c + vec3(faceLight * 0.22 * radial * toneMask), 0.0, 1.0);
        }

        // ---- 4. contrast & skin-safe vibrance ----
        if (abs(contrast) > 0.001) {
            float k = 1.0 + contrast * 0.38;
            c = clamp((c - vec3(0.5)) * k + vec3(0.5), 0.0, 1.0);
        }
        if (abs(vibrance) > 0.001) {
            float l = dot(c, vec3(0.299, 0.587, 0.114));
            float mx = max(c.r, max(c.g, c.b));
            float mn = min(c.r, min(c.g, c.b));
            float satCur = mx - mn;
            // Dampen boost on already-saturated pixels & warm skin tones.
            float skinProtect = 1.0 - 0.35 * clamp((c.r - c.b) / 0.25, 0.0, 1.0);
            float gain = (vibrance > 0.0)
                             ? (1.0 + vibrance * 0.55 * (1.0 - satCur) * skinProtect)
                             : (1.0 + vibrance * 0.65);
            c = clamp(mix(vec3(l), c, gain), 0.0, 1.0);
        }

        // ---- 5. soft glow: 4-tap rotated black-mist scatter ----
        if (softGlow > 0.001) {
            vec3 acc = vec3(0.0);
            float wsum = 0.0;
            for (int i = 0; i < 4; ++i) {
                float a = float(i) * 1.570796 + 0.785398;
                vec2 off = vec2(cos(a), sin(a)) * texelSize * 3.0;
                vec3 s = texture2D(inputImageTexture, textureCoordinate + off).rgb;
                float w = 0.6 + 0.4 * dot(s, vec3(0.299, 0.587, 0.114));
                acc += s * w;
                wsum += w;
            }
            vec3 blurred = acc / max(wsum, 0.0001);
            vec3 glow = 1.0 - (1.0 - c) * (1.0 - blurred * 0.55);
            float amount = softGlow * 0.5;
            amount *= smoothstep(0.02, 0.35, dot(c, vec3(0.299, 0.587, 0.114)));
            c = mix(c, glow, amount);
        }

        // ---- 6. exposure (brightness trim folded in) ----
        c = clamp(c + vec3(exposure), 0.0, 1.0);
        gl_FragColor = vec4(c, 1.0);
    }
)";

bool Diff(float a, float b) {
    return std::fabs(a - b) > 0.002f;
}

}  // namespace

bool ColorEffectFilter::Init(const std::string& name) {
    // A/B switch: BEAUTY_NO_COLOR=1 keeps the classic chain for comparison.
    if (std::getenv("BEAUTY_NO_COLOR")) return false;
    bool ok = false;
    gpupixel::GPUPixelContext::GetInstance()->SyncRunWithContext([&] {
        // Create through the DLL factory (never subclass Filter in the exe),
        // then re-init with input_number=2 so slot 1 accepts our 3D LUT texture.
        filter_ = gpupixel::Filter::CreateWithFragmentShaderString(
            "varying vec2 textureCoordinate; uniform sampler2D inputImageTexture; "
            "void main() { gl_FragColor = texture2D(inputImageTexture, textureCoordinate); }");
        if (filter_ && filter_->InitWithFragmentShaderString(kColorEffectFragmentShader, 2)) {
            filter_->SetFilterClassName(name);
            ok = true;
        }
    });
    if (!ok) {
        filter_.reset();
        return false;
    }

    // Build a permanent 2x2x2 identity LUT strip for slot 1 so the 2-input
    // filter is always ready even when no custom .cube file is selected.
    const CubeLutData id = MakeIdentityCubeLut();
    identityLut_ =
        gpupixel::SourceImage::CreateFromBuffer(id.width, id.height, 4, id.rgba.data());
    if (!identityLut_) {
        Shutdown();
        return false;
    }
    BindLutSource(identityLut_, (float)id.size);
    return true;
}

void ColorEffectFilter::BindLutSource(const std::shared_ptr<gpupixel::SourceImage>& src,
                                      float lutSize) {
    if (!filter_ || !src) return;
    if (activeLut_ && activeLut_ != src) {
        activeLut_->RemoveAllSinks();
    }
    activeLut_ = src;
    activeLut_->AddSink(filter_, 1);
    lutSize_ = lutSize;
    gpupixel::GPUPixelContext::GetInstance()->SyncRunWithContext([&] {
        gpupixel::GPUPixelGLProgram* p = filter_->GetGlProgram();
        if (p) p->SetUniformValue("lutSize", lutSize_);
    });
}

bool ColorEffectFilter::SetLutFile(const std::string& path) {
    if (!filter_) return false;
    if (path == loadedLutPath_) return lutLoaded_ || path.empty();

    loadedLutPath_ = path;
    lastLutError_.clear();
    if (path.empty()) {
        lutLoaded_ = false;
        BindLutSource(identityLut_, 2.0f);
        return true;
    }

    CubeLutData data;
    std::string err;
    if (!LoadCubeLutFile(path, data, err)) {
        lastLutError_ = err;
        lutLoaded_ = false;
        BindLutSource(identityLut_, 2.0f);
        Logf("[LUT] load failed (%s): %s", path.c_str(), err.c_str());
        return false;
    }

    auto tex =
        gpupixel::SourceImage::CreateFromBuffer(data.width, data.height, 4, data.rgba.data());
    if (!tex) {
        lastLutError_ = "GPU texture upload failed";
        lutLoaded_ = false;
        BindLutSource(identityLut_, 2.0f);
        return false;
    }

    lutLoaded_ = true;
    BindLutSource(tex, (float)data.size);
    Logf("[LUT] loaded '%s' (%d^3 -> %dx%d)", path.c_str(), data.size, data.width, data.height);
    return true;
}

void ColorEffectFilter::RenderLutInput() {
    if (activeLut_) activeLut_->Render();
}

void ColorEffectFilter::Shutdown() {
    if (!filter_ && !activeLut_ && !identityLut_) return;
    auto f = filter_;
    auto a = activeLut_;
    auto id = identityLut_;
    filter_.reset();
    activeLut_.reset();
    identityLut_.reset();
    loadedLutPath_.clear();
    lutLoaded_ = false;
    gradeUploaded_ = false;
    gpupixel::GPUPixelContext::GetInstance()->SyncRunWithContext([&] {
        if (a) a->RemoveAllSinks();
        if (id) id->RemoveAllSinks();
        a.reset();
        id.reset();
        f.reset();
    });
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

void ColorEffectFilter::SetGrade(const ColorGradeParams& g) {
    if (!filter_) return;
    const bool changed = !gradeUploaded_ || Diff(g.shadowLift, grade_.shadowLift) ||
                         Diff(g.highlightRoll, grade_.highlightRoll) ||
                         Diff(g.faceLight, grade_.faceLight) ||
                         Diff(g.softGlow, grade_.softGlow) || Diff(g.contrast, grade_.contrast) ||
                         Diff(g.vibrance, grade_.vibrance) || Diff(g.warmth, grade_.warmth) ||
                         Diff(g.tint, grade_.tint) || g.toneStyle != grade_.toneStyle ||
                         Diff(g.toneStrength, grade_.toneStrength) ||
                         Diff(g.lutStrength, grade_.lutStrength);
    if (!changed) return;

    grade_ = g;
    gradeUploaded_ = true;

    gpupixel::GPUPixelContext::GetInstance()->SyncRunWithContext([&] {
        gpupixel::GPUPixelGLProgram* p = filter_->GetGlProgram();
        if (!p) return;
        p->SetUniformValue("shadowLift", grade_.shadowLift);
        p->SetUniformValue("highlightRoll", grade_.highlightRoll);
        p->SetUniformValue("faceLight", grade_.faceLight);
        p->SetUniformValue("softGlow", grade_.softGlow);
        p->SetUniformValue("contrast", grade_.contrast);
        p->SetUniformValue("vibrance", grade_.vibrance);
        p->SetUniformValue("warmth", grade_.warmth);
        p->SetUniformValue("tint", grade_.tint);
        p->SetUniformValue("toneStyle", grade_.toneStyle);
        p->SetUniformValue("toneStrength", grade_.toneStrength);
        p->SetUniformValue("lutStrength", grade_.lutStrength);
        p->SetUniformValue("lutSize", lutSize_);
    });
}
