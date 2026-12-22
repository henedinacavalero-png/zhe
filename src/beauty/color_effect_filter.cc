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
        "日系通透", "元气蜜桃", "法式冷调", "复古胶片", "清晰课堂", "自然上镜",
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
    uniform float sharpen;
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
    uniform float sceneLight;
    uniform float lutStrength;
    uniform float lutSize;
    uniform float exposure;
    uniform float ruddy;
    uniform float autoAlignOn;
    uniform float autoWbR;
    uniform float autoWbG;
    uniform float autoWbB;
    uniform float autoExp;
    uniform float autoWdr;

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

    // Photoshop-style Soft Light blend: adds real atmospheric "colour wash /
    // filter mask" depth rather than flat linear channel scaling.
    vec3 blendSoftLight(vec3 base, vec3 blend) {
        vec3 d = mix(sqrt(max(base, vec3(0.0001))),
                     ((16.0 * base - 12.0) * base + 4.0) * base,
                     step(base, vec3(0.25)));
        return mix(base - (1.0 - 2.0 * blend) * base * (1.0 - base),
                   base + (2.0 * blend - 1.0) * (d - base),
                   step(vec3(0.5), blend));
    }

    vec3 blendScreen(vec3 base, vec3 blend) {
        return 1.0 - (1.0 - base) * (1.0 - blend);
    }

    vec3 applyTone(vec3 c, vec2 uv) {
        if (toneStyle == 0 || toneStrength <= 0.001) return c;

        float l = dot(c, vec3(0.299, 0.587, 0.114));
        float sh = (1.0 - l) * (1.0 - l);
        float hi = l * l;
        float mid = 4.0 * l * (1.0 - l);
        vec2 dv = (uv - vec2(0.5, 0.5)) * vec2(1.0, 0.85);
        float edge = clamp(dot(dv, dv) * 2.2, 0.0, 1.0);

        vec3 g = c;
        if (toneStyle == 1) {
            // 1 清透冷白: lift midtones and counter yellow, not a blue veil
            // over neutral shadows. Per-channel curves anchor black and white.
            float yellow = smoothstep(0.01,0.16,c.g-c.b);
            vec3 lift = vec3(0.043,0.058,0.078+0.046*yellow);
            g = c + 4.0*c*(1.0-c)*lift;
        } else if (toneStyle == 2) {
            // 2 暖光粉嫩: warm luminous mids, with less orange on sallow skin.
            float yellow = smoothstep(0.01,0.16,c.g-c.b);
            vec3 lift = vec3(0.108,0.052,0.037+0.026*yellow);
            g = c + 4.0*c*(1.0-c)*lift;
        } else if (toneStyle == 3) {
            // 3 高级质感: editorial cinema contrast, cool slate shadows, restrained luxury tone + vignette
            g = softCurve(c, 1.8);
            float gl = dot(g, vec3(0.299, 0.587, 0.114));
            g = mix(vec3(gl), g, 0.72);
            g = blendSoftLight(g, vec3(0.44, 0.48, 0.56));
            g += vec3(-0.02, 0.00, 0.04) * sh + vec3(0.03, 0.02, 0.00) * hi;
            g *= (1.0 - edge * 0.22);
        } else if (toneStyle == 4) {
            // 4 奶油柔肌: milky pastel lift, soft warm-ivory haze wash (matte fade)
            g = c * 0.84 + vec3(0.14, 0.125, 0.11);
            g = blendSoftLight(g, vec3(0.62, 0.57, 0.50));
            g = blendScreen(g, vec3(0.07, 0.06, 0.05));
            float gl = dot(g, vec3(0.299, 0.587, 0.114));
            g = mix(vec3(gl), g, 0.86);
        } else if (toneStyle == 5) {
            // 5 日系通透: unmistakable airy Tokyo cyan-blue film wash + bright clean highlights
            g = pow(max(c, vec3(0.0001)), vec3(0.95, 0.90, 0.84));
            g = blendSoftLight(g, vec3(0.40, 0.58, 0.72));
            g = g * 0.92 + vec3(0.02, 0.08, 0.14) * sh + vec3(0.05, 0.06, 0.07);
            float gl = dot(g, vec3(0.299, 0.587, 0.114));
            g = mix(vec3(gl), g, 0.95);
        } else if (toneStyle == 6) {
            // 6 元气蜜桃: vibrant coral-peach sunlight atmosphere + warm golden-pink mids
            g = pow(max(c, vec3(0.0001)), vec3(0.86, 0.92, 0.98));
            g = blendSoftLight(g, vec3(0.76, 0.54, 0.44));
            g = blendScreen(g, vec3(0.10, 0.04, 0.02) * mid);
            float gl = dot(g, vec3(0.299, 0.587, 0.114));
            g = mix(vec3(gl), g, 1.18);
        } else if (toneStyle == 7) {
            // 7 法式冷调: cool moody blue-lavender matte wash, fashion magazine feel
            g = c * 0.88 + vec3(0.05, 0.06, 0.12) * sh + vec3(0.04, 0.04, 0.05);
            g = blendSoftLight(g, vec3(0.42, 0.46, 0.66));
            g = softCurve(g, 1.4);
            float gl = dot(g, vec3(0.299, 0.587, 0.114));
            g = mix(vec3(gl), g, 0.76);
            g *= (1.0 - edge * 0.18);
        } else if (toneStyle == 8) {
            // 8 复古胶片: bold Kodak/Fuji teal-and-amber film split-tone + matte blacks + vignette
            g = c * 0.88 + vec3(0.02, 0.09, 0.10) * sh + vec3(0.14, 0.07, -0.05) * hi + vec3(0.03, 0.025, 0.015);
            g = blendSoftLight(g, vec3(0.58, 0.52, 0.40));
            g = softCurve(g, 1.5);
            float gl = dot(g, vec3(0.299, 0.587, 0.114));
            g = mix(vec3(gl), g, 0.88);
            g *= (1.0 - edge * 0.28);
        } else if (toneStyle == 10) {
            // A soft toe for backlit rooms, anchored black, and a shoulder that
            // doesn't bleach a whiteboard or push already-lit skin into clipping.
            float dark = 1.0 - smoothstep(0.23,0.58,sceneLight);
            float toe = smoothstep(0.02,0.18,l);
            float lift = (0.018+0.067*dark)*toe*(1.0-l)*(1.0-l);
            float curve = l + lift + (l-0.46)*0.18*mid - 0.11*hi*mid;
            float sat = max(c.r,max(c.g,c.b))-min(c.r,min(c.g,c.b));
            float vibranceGain = 1.0+0.095*(1.0-smoothstep(0.12,0.54,sat));
            g = vec3(curve)+(c-vec3(l))*vibranceGain;
            g += vec3(0.005,0.002,-0.004)*mid + vec3(-0.004,0.001,0.010)*toe*sh;
        } else {
            // 9 清晰课堂: keep whiteboard gradients increasing all the way
            // to white. Restore contrast around the mids without clipping the
            // upper range first (the old subtractive shoulder reversed it).
            float curve = l + (0.043+0.20*(l-0.5))*mid - 0.095*hi*mid;
            g = vec3(curve) + (c-vec3(l))*(1.0+0.09*mid);
        }

        return mix(c, clamp(g, 0.0, 1.0), toneStrength);
    }

    void main() {
        vec3 base = texture2D(inputImageTexture, textureCoordinate).rgb;

        // ---- 00. Automatic camera WB + backlight WDR alignment ----
        // Neutralises icy-blue / underexposed external webcams (e.g. Logitech C930c
        // in front of a bright whiteboard) to match clean, bright laptop cameras,
        // while staying an automatic no-op on already-balanced cameras.
        if (autoAlignOn > 0.5) {
            vec3 a = base * vec3(autoWbR, autoWbG, autoWbB);
            a = a * autoExp;
            vec3 hiEx = max(a - vec3(0.84), vec3(0.0));
            a = mix(a, vec3(0.84) + hiEx / (vec3(1.0) + hiEx * 1.15), step(vec3(0.84), a));
            a = clamp(a, 0.0, 1.0);
            if (autoWdr > 0.005) {
                float gam = 1.0 - 0.40 * autoWdr;
                vec3 lifted = pow(max(a, vec3(0.0001)), vec3(gam));
                float l0 = dot(a, vec3(0.299, 0.587, 0.114));
                float toe = clamp((l0 - 0.015) / 0.075, 0.0, 1.0);
                a = a + (lifted - a) * (0.48 + 0.52 * toe);
                float cl = dot(a, vec3(0.299, 0.587, 0.114));
                a = clamp(mix(vec3(cl), a, 1.0 + 0.16 * autoWdr), 0.0, 1.0);
                float midW = 4.0 * cl * (1.0 - cl);
                a.r = clamp(a.r + 0.025 * autoWdr * midW, 0.0, 1.0);
                a.b = clamp(a.b - 0.015 * autoWdr * midW, 0.0, 1.0);
            }
            base = clamp(a, 0.0, 1.0);
        }

        // ---- 0a. independent edge-aware USM clarity sharpen (works even at smooth=0) ----
        if (sharpen > 0.001) {
            vec3 n = texture2D(inputImageTexture, textureCoordinate + vec2(0.0, -texelSize.y)).rgb;
            vec3 s = texture2D(inputImageTexture, textureCoordinate + vec2(0.0,  texelSize.y)).rgb;
            vec3 e = texture2D(inputImageTexture, textureCoordinate + vec2( texelSize.x, 0.0)).rgb;
            vec3 w = texture2D(inputImageTexture, textureCoordinate + vec2(-texelSize.x, 0.0)).rgb;
            vec3 avg = 0.25 * (n + s + e + w);
            vec3 hp = base - avg;
            float hpMag = abs(dot(hp, vec3(0.299, 0.587, 0.114)));
            float coring = smoothstep(0.008, 0.032, hpMag);
            // Sharpen luminance, not coloured sensor noise. Fade out deep shadows
            // and avoid harsh overshoot along high-contrast outlines.
            float y = dot(base, vec3(0.299, 0.587, 0.114));
            float detail = dot(hp, vec3(0.299, 0.587, 0.114));
            float gain = sharpen * 1.64 * coring * smoothstep(0.035, 0.26, y);
            gain *= 1.0 - 0.64*smoothstep(0.115, 0.33, hpMag);
            base = clamp(base + vec3(clamp(detail, -0.12, 0.12)*gain), 0.0, 1.0);
        }

        // Legacy chain only: no mesh is available. Use the ungraded image,
        // never a fixed screen-space spotlight or the LUT's colour cast.
        float fallbackSkin = 0.0;
        if (ruddy > 0.001 || faceLight > 0.001) {
            float l = dot(base,vec3(0.299,0.587,0.114));
            float rg = base.r-base.g;
            float gb = base.g-base.b;
            fallbackSkin = smoothstep(0.025,0.095,rg) * (1.0-smoothstep(0.20,0.33,rg)) *
                           smoothstep(-0.025,0.035,gb) * (1.0-smoothstep(0.16,0.28,gb)) *
                           smoothstep(0.12,0.32,l) * (1.0-smoothstep(0.77,0.96,l));
            float rosy = ruddy*fallbackSkin*4.0*l*(1.0-l);
            base += vec3(0.077,0.011,0.007+0.23*gb) * rosy * (1.0-smoothstep(0.80,1.0,base.r));
        }

        // ---- 1. built-in portrait style grade (split-tone + soft-light wash) ----
        vec3 c = applyTone(base, textureCoordinate);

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

        // ---- 3. photographic shadow recovery (black-point anchored, zero haze) ----
        // Keeps pure blacks anchored at 0 so hair/eyelashes/frames never turn
        // foggy gray; lifts only dark-to-lower-midtone shadows proportionally by
        // luma ratio (preserving saturation & depth) with subtle local micro-contrast.
        if (shadowLift > 0.001) {
            float l = dot(c, vec3(0.299, 0.587, 0.114));
            float lSafe = max(l, 0.0001);
            float toe = smoothstep(0.025, 0.14, l);
            float shBand = toe * pow(clamp(1.0 - l, 0.0001, 1.0), 2.1);
            float lBoost = clamp(l + shadowLift * 0.52 * shBand, 0.0, 1.0);
            vec3 lifted = c * (lBoost / lSafe);
            vec3 sn = texture2D(inputImageTexture, textureCoordinate + vec2(0.0, -texelSize.y * 2.0)).rgb;
            vec3 ss = texture2D(inputImageTexture, textureCoordinate + vec2(0.0,  texelSize.y * 2.0)).rgb;
            vec3 se = texture2D(inputImageTexture, textureCoordinate + vec2( texelSize.x * 2.0, 0.0)).rgb;
            vec3 sw = texture2D(inputImageTexture, textureCoordinate + vec2(-texelSize.x * 2.0, 0.0)).rgb;
            vec3 detail = clamp(c - 0.25 * (sn + ss + se + sw), vec3(-0.08), vec3(0.08));
            lifted += detail * (shadowLift * 0.45 * shBand);
            c = clamp(lifted, 0.0, 1.0);
        }
        if (highlightRoll > 0.001) {
            float l = dot(c, vec3(0.299, 0.587, 0.114));
            // Continuous slope at the knee and positive even at full roll.
            // Compress only the excess above the knee, keeping hue intact.
            float excess = max(l-0.60,0.0);
            float pull = excess - excess/(1.0+1.65*highlightRoll*excess);
            c *= 1.0 - pull/max(l,0.0001);
        }

        // ---- 3b. legacy fill (the regular path uses FreqSkinFilter) ----
        if (faceLight > 0.001) {
            c += 0.46*faceLight*fallbackSkin*c*(1.0-c);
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

void ColorEffectFilter::BindLutInputOnGlThread() {
    if (filter_ && activeLut_) {
        filter_->SetInputFramebuffer(activeLut_->GetFramebuffer(), gpupixel::NoRotation, 1);
    }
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
    const bool changed = !gradeUploaded_ || Diff(g.sharpen, grade_.sharpen) ||
                         Diff(g.shadowLift, grade_.shadowLift) ||
                         Diff(g.highlightRoll, grade_.highlightRoll) ||
                         Diff(g.faceLight, grade_.faceLight) ||
                         Diff(g.softGlow, grade_.softGlow) || Diff(g.contrast, grade_.contrast) ||
                         Diff(g.vibrance, grade_.vibrance) || Diff(g.warmth, grade_.warmth) ||
                         Diff(g.tint, grade_.tint) || g.toneStyle != grade_.toneStyle ||
                         Diff(g.toneStrength, grade_.toneStrength) || Diff(g.sceneLight, grade_.sceneLight) ||
                         Diff(g.lutStrength, grade_.lutStrength) ||
                         g.autoAlign != grade_.autoAlign || Diff(g.autoWbR, grade_.autoWbR) ||
                         Diff(g.autoWbG, grade_.autoWbG) || Diff(g.autoWbB, grade_.autoWbB) ||
                         Diff(g.autoExp, grade_.autoExp) || Diff(g.autoWdr, grade_.autoWdr);
    if (!changed) return;

    grade_ = g;
    gradeUploaded_ = true;

    gpupixel::GPUPixelContext::GetInstance()->SyncRunWithContext([&] {
        gpupixel::GPUPixelGLProgram* p = filter_->GetGlProgram();
        if (!p) return;
        p->SetUniformValue("sharpen", grade_.sharpen);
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
        p->SetUniformValue("sceneLight", grade_.sceneLight);
        p->SetUniformValue("lutStrength", grade_.lutStrength);
        p->SetUniformValue("lutSize", lutSize_);
        p->SetUniformValue("autoAlignOn", grade_.autoAlign ? 1.0f : 0.0f);
        p->SetUniformValue("autoWbR", grade_.autoWbR);
        p->SetUniformValue("autoWbG", grade_.autoWbG);
        p->SetUniformValue("autoWbB", grade_.autoWbB);
        p->SetUniformValue("autoExp", grade_.autoExp);
        p->SetUniformValue("autoWdr", grade_.autoWdr);
    });
}
