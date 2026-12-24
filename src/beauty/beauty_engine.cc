// ------------------------------------------------------------------
// beauty_engine.cc
//
// camera frame (BGRA) -> BGRA->RGBA scratch (+ruddy) -> SourceImage
//                     -> BeautyFace -> Brightness -> SinkRawData
// ------------------------------------------------------------------
#include "beauty/beauty_engine.h"
#include "beauty/gl_fast_ops.h"

#include <gpupixel/gpupixel.h>
#include "core/gpupixel_context.h"

#include "beauty/gpu111_table.h"
#include "beauty/reshape_points.h"

#include "log.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>

namespace {

float Clamp01(float v) {
    if (v < 0.0f) return 0.0f;
    if (v > 1.0f) return 1.0f;
    return v;
}

// Warm one RGBA pixel. strength is 0..256 fixed point so the inner loop stays
// integer-only; the redness weight keeps greys and backgrounds neutral.
inline void ApplyRuddy(uint8_t* d, int strength) {
    const int r = d[0];
    const int b = d[2];
    int redness = r - b;
    if (redness <= 0) return;
    if (redness > 40) redness = 40;  // 40 is a typical skin redness
    const int w = (strength * redness) / 40;
    if (w <= 0) return;
    const int nr = r + ((255 - r) * w) / 1600;
    const int nb = b - (b * w) / 2400;
    d[0] = (uint8_t)(nr > 255 ? 255 : nr);
    d[2] = (uint8_t)(nb < 0 ? 0 : nb);
}

}  // namespace

float BeautyEngine::MapSmooth(float sliderValue) {
    const float t = Clamp01(sliderValue / 10.0f);
    return t;
}

float BeautyEngine::MapSharpen(float sliderValue) {
    return Clamp01(sliderValue / 10.0f);
}

float BeautyEngine::MapWhite(float sliderValue) {
    return Clamp01(sliderValue / 20.0f);
}

float BeautyEngine::MapRuddy(float sliderValue) {
    if (sliderValue <= 0.0f) return 0.0f;
    const float t = Clamp01(sliderValue / 10.0f);
    return std::pow(t, 0.75f);
}

// FaceReshapeFilter documents thinFace in [0, 0.15]; the eye term has the same
// shape but is far weaker at that scale, so it gets its own gain (~3.5x) to be
// clearly visible at slider 10 without a hard seam.
static const float kEyeZoomScale = 0.18f;

float BeautyEngine::MapFace(float sliderValue) {
    if (sliderValue <= 0.0f) return 0.0f;
    const float t = Clamp01(sliderValue / 10.0f);
    return std::pow(t, 0.8f);
}

LipColor LipstickColor(int index) {
    switch (index) {
        case 1: return {0.93f, 0.42f, 0.36f};   // 活力珊瑚
        case 2: return {0.95f, 0.50f, 0.42f};   // 元气橘粉
        case 3: return {0.80f, 0.16f, 0.22f};   // 气质正红
        default: return {0.78f, 0.34f, 0.40f};  // 自然豆沙
    }
}

BeautyEngine::~BeautyEngine() {
    Shutdown();
}

void BeautyEngine::EnsureTransform() {
    if (triedTransform_) return;
    triedTransform_ = true;
    glTouched_ = true;
    if (!transform_.Init()) {
        Logf("[ENGINE] transform filter unavailable, mirror falls back to CPU");
    }
}

void BeautyEngine::EnsureChroma() {
    if (triedChroma_) return;
    triedChroma_ = true;
    glTouched_ = true;
    if (!chroma_.Init()) Logf("[ENGINE] chroma key filter unavailable");
}

void BeautyEngine::EnsureWarp() {
    if (triedWarp_) return;
    triedWarp_ = true;
    glTouched_ = true;
    if (!warp_.Init()) Logf("[ENGINE] face warp filter unavailable");
}

void BeautyEngine::EnsureFreqSkin() {
    if (triedFreqSkin_ || reshape_) return;
    triedFreqSkin_ = true;
    glTouched_ = true;
    if (freqSkin_.Init() && freqSkin_.Shared()) {
        freqSkinActive_ = true;
        Logf("[ENGINE] Frequency Separation skin engine active (single-pass GPU)");
    } else {
        Logf("[ENGINE] frequency-separation skin filter unavailable, falling back to BeautyFace");
        beauty_ = gpupixel::BeautyFaceFilter::Create();
    }
}

void BeautyEngine::EnsureMakeup() {
    if (triedMakeup_) return;
    triedMakeup_ = true;
    glTouched_ = true;
    if (!makeup_.Init()) Logf("[ENGINE] natural makeup filter unavailable");
}

void BeautyEngine::EnsureColor() {
    if (triedColor_) return;
    triedColor_ = true;
    glTouched_ = true;
    if (color_.Init() && color_.Shared()) {
        brightnessActive_ = false;
    } else {
        Logf("[ENGINE] color effect unavailable, chain stays classical");
        brightness_ = gpupixel::BrightnessFilter::Create(0.0f);
        brightnessActive_ = (brightness_ != nullptr);
    }
}

void BeautyEngine::EnsureAnimFx() {
    if (triedAnimFx_) return;
    triedAnimFx_ = true;
    glTouched_ = true;
    if (!animFx_.Init()) Logf("[ENGINE] animated fx filter unavailable");
}

void BeautyEngine::EnsureOverlay() {
    if (triedOverlay_) return;
    triedOverlay_ = true;
    glTouched_ = true;
    if (!overlay_.Init()) Logf("[ENGINE] overlay filter unavailable");
}

bool BeautyEngine::EnsureSink() {
    if (sink_) return true;
    glTouched_ = true;
    sink_ = gpupixel::SinkRawData::Create();
    if (!sink_) {
        lastError_ = "core GPUPixel sink failed to create";
        return false;
    }
    return true;
}

bool BeautyEngine::Init(const std::string& resourceRoot) {
    if (inited_) return true;

    gpupixel::GPUPixel::SetResourcePath(resourceRoot);

    // All GPU filters (including TransformFilter) and SinkRawData are initialized
    // lazily on first active GPU pass, so pure Original passthrough runs on CPU
    // without even spawning an OpenGL context or shader-compiler heap.
    const bool faceFiltersOn = std::getenv("BEAUTY_FACE_FILTERS") != nullptr;
    if (faceFiltersOn) {
        EnsureTransform();
        if (!EnsureSink()) return false;
        EnsureChroma();
        EnsureWarp();
        EnsureMakeup();
        EnsureColor();
        EnsureAnimFx();
        EnsureOverlay();
        reshape_ = gpupixel::FaceReshapeFilter::Create();
        lipstick_ = gpupixel::LipstickFilter::Create();
        blusher_ = gpupixel::BlusherFilter::Create();
        beauty_ = gpupixel::BeautyFaceFilter::Create();
        if (!beauty_) {
            lastError_ = "core GPUPixel BeautyFaceFilter failed to create";
            return false;
        }
        std::shared_ptr<gpupixel::Filter> head = beauty_;
        std::shared_ptr<gpupixel::Filter> tail = beauty_;
        freqSkinActive_ = false;
        if (reshape_ && lipstick_ && blusher_) {
            reshape_->AddSink(beauty_);
            beauty_->AddSink(lipstick_);
            lipstick_->AddSink(blusher_);
            head = reshape_;
            tail = blusher_;
        } else {
            reshape_.reset();
            lipstick_.reset();
            blusher_.reset();
        }
        if (warp_.Ready()) {
            warp_.Shared()->AddSink(head, 0);
            head = warp_.Shared();
        }
        if (chroma_.Ready()) {
            chroma_.Shared()->AddSink(head, 0);
            head = chroma_.Shared();
        }
        if (transform_.Ready()) {
            transform_.Shared()->AddSink(head, 0);
        }
        if (makeup_.Ready()) {
            tail->AddSink(makeup_.Shared(), 0);
            tail = makeup_.Shared();
        }
        std::shared_ptr<gpupixel::Filter> afterColor;
        if (color_.Ready()) {
            tail->AddSink(color_.Shared(), 0);
            afterColor = color_.Shared();
            brightnessActive_ = false;
        } else {
            if (!brightness_) brightness_ = gpupixel::BrightnessFilter::Create(0.0f);
            if (!brightness_) {
                lastError_ = "core GPUPixel BrightnessFilter failed to create";
                return false;
            }
            tail->AddSink(brightness_);
            afterColor = brightness_;
            brightnessActive_ = true;
        }
        std::shared_ptr<gpupixel::Filter> afterFx = afterColor;
        if (animFx_.Ready()) {
            afterColor->AddSink(animFx_.Shared(), 0);
            afterFx = animFx_.Shared();
        }
        if (overlay_.Ready()) {
            afterFx->AddSink(overlay_.Shared(), 0);
            overlay_.Shared()->AddSink(sink_);
        } else {
            afterFx->AddSink(sink_);
        }
    } else {
        freqSkinActive_ = false;
        brightnessActive_ = false;
    }

    inited_ = true;
    return true;
}

void BeautyEngine::Shutdown() {
    if (!inited_) return;
    if (glTouched_) {
        gpupixel::GPUPixelContext::GetInstance()->SyncRunWithContext([&] {
            for (auto& s : inputSrc_) {
                if (s) s->RemoveAllSinks();
                s.reset();
            }
            auto clearFb = [](const std::shared_ptr<gpupixel::Filter>& f) {
                if (!f) return;
                f->RemoveAllSinks();
                f->ResetAndClean();
                f->SetFramebuffer(nullptr);
            };
            clearFb(transform_.Shared());
            clearFb(chroma_.Shared());
            clearFb(warp_.Shared());
            clearFb(freqSkin_.Shared());
            clearFb(beauty_);
            clearFb(makeup_.Shared());
            clearFb(color_.Shared());
            clearFb(brightness_);
            clearFb(animFx_.Shared());
            clearFb(overlay_.Shared());
            chainFb_[0].reset();
            chainFb_[1].reset();
            chainFbW_ = chainFbH_ = 0;
            linkedSrc_ = nullptr;
            linkedDirectReadback_ = false;
            linkedChain_.clear();
            gpupixel::GPUPixelContext::GetInstance()->Clean();
        });
    }
    inputW_ = inputH_ = inputSlot_ = 0;
    chromaWasActive_ = false;
    glTouched_ = false;
    triedTransform_ = false;
    triedChroma_ = triedWarp_ = triedFreqSkin_ = false;
    triedMakeup_ = triedColor_ = triedAnimFx_ = triedOverlay_ = false;
    lastActivePassCount_ = 0;
    reshape_.reset();
    lipstick_.reset();
    blusher_.reset();
    transform_.Shutdown();
    chroma_.Shutdown();
    warp_.Shutdown();
    portraitDetail_.Shutdown();
    freqSkin_.Shutdown();
    makeup_.Shutdown();
    color_.Shutdown();
    animFx_.Shutdown();
    overlay_.Shutdown();
    beauty_.reset();
    brightness_.reset();
    sink_.reset();
    rgbaScratch_.clear();
    rgbaScratch_.shrink_to_fit();
    readbackScratch_.clear();
    readbackScratch_.shrink_to_fit();
    crop43Scratch_.clear();
    crop43Scratch_.shrink_to_fit();
    portraitScratch_.clear();
    portraitScratch_.shrink_to_fit();
    freqSkinActive_ = false;
    inited_ = false;
    outputBuffer_ = nullptr;
    outputWidth_ = 0;
    outputHeight_ = 0;
}

void BeautyEngine::RotateRgba90Ccw(const uint8_t* src, int width, int height, uint8_t* dst) {
    // In top-down coordinates (x,y) -> (y,width-1-x). Keep a tile of
    // source rows hot while writing contiguous runs in each destination row.
    constexpr int tile = 32;
    for (int y0 = 0; y0 < height; y0 += tile) {
        const int rows = (std::min)(tile, height - y0);
        for (int x0 = 0; x0 < width; x0 += tile) {
            const int cols = (std::min)(tile, width - x0);
            for (int x = x0; x < x0 + cols; ++x) {
                const uint8_t* s = src + (static_cast<size_t>(y0) * width + x) * 4;
                uint8_t* d = dst + (static_cast<size_t>(width - 1 - x) * height + y0) * 4;
                for (int i = 0; i < rows; ++i) {
                    std::memcpy(d + i * 4, s + static_cast<size_t>(i) * width * 4, 4);
                }
            }
        }
    }
}

TransformParams BeautyEngine::Framing(const BeautyParams& params) {
    TransformParams tp;
    tp.zoom = params.zoom < 1.0f ? 1.0f : (params.zoom > 2.0f ? 2.0f : params.zoom);
    tp.panX = params.panX < -1.0f ? -1.0f : (params.panX > 1.0f ? 1.0f : params.panX);
    tp.panY = params.panY < -1.0f ? -1.0f : (params.panY > 1.0f ? 1.0f : params.panY);
    tp.mirror = params.mirror;
    tp.flipV = params.flipV;
    tp.rotation = params.rotation & 3;

    // Free crop + canvas placement (v5.5, replaces the removed 9:16 portrait).
    auto clampf = [](float v, float lo, float hi) { return v < lo ? lo : (v > hi ? hi : v); };
    tp.cropL = clampf(params.cropL, 0.0f, 0.45f);
    tp.cropR = clampf(params.cropR, 0.0f, 0.45f);
    tp.cropT = clampf(params.cropT, 0.0f, 0.45f);
    tp.cropB = clampf(params.cropB, 0.0f, 0.45f);
    if (tp.cropL + tp.cropR > 0.85f) tp.cropR = 0.85f - tp.cropL;
    if (tp.cropT + tp.cropB > 0.85f) tp.cropB = 0.85f - tp.cropT;
    tp.canvasScale = clampf(params.canvasScale, 0.15f, 2.0f);
    tp.canvasOffX = clampf(params.canvasOffX, -1.0f, 1.0f);
    tp.canvasOffY = clampf(params.canvasOffY, -1.0f, 1.0f);

    // 4:3 pillarbox and the free crop are mutually exclusive framings.
    tp.crop43 = params.crop43 && tp.FrameIdentity();
    return tp;
}

bool BeautyEngine::Process(Frame& in, const BeautyParams& params) {
    // Establish privacy from user intent, not from which GPU passes happened
    // to initialise. Never leave Output() pointing at an earlier bypass frame.
    outputBuffer_ = nullptr;
    outputWidth_ = outputHeight_ = 0;
    if (!in.Valid()) {
        lastError_ = "invalid input frame";
        return false;
    }
    lastBackgroundOnly_ = false;
    const bool requireMatte = params.chromaEnabled && params.chromaKeyMode == 0 &&
                              !params.bypass && !params.muteChroma;
    if (!inited_) {
        lastError_ = "engine not initialised";
    } else if (ProcessFrame(in, params, requireMatte)) {
        return true;
    }
    if (!requireMatte) return false;

    lastBackgroundOnly_ = true;
    // No working compositor / upload / readback: generate an opaque frame
    // independently of every camera texture, old sink and user effect.
    const auto& bg = GetSolidBgPreset(params.chromaSolidIndex);
    const uint8_t pixel[] = {uint8_t(std::lround(bg.r * 255)), uint8_t(std::lround(bg.g * 255)),
                             uint8_t(std::lround(bg.b * 255)), 255};
    readbackScratch_.resize(size_t(in.width) * in.height * 4);
    for (size_t i = 0; i < readbackScratch_.size(); i += 4)
        std::memcpy(readbackScratch_.data() + i, pixel, 4);
    lastActivePassCount_ = 0;
    return FinishOutput(readbackScratch_.data(), in.width, in.height, params, Framing(params), {});
}

bool BeautyEngine::ProcessFrame(Frame& in, const BeautyParams& params, bool requireMatte) {
    // "Hold to compare": every look parameter drops to zero but the frame still
    // travels the same chain, so switching costs nothing and cannot stall.
    float smooth = params.muteSkin ? 0.0f : params.smooth;
    float white = params.muteSkin ? 0.0f : params.white;
    float brightness = params.muteFilter ? 0.0f : params.brightness;
    float sharpen = params.muteSkin ? 0.0f : params.sharpen;
    float ruddy = params.muteSkin ? 0.0f : params.ruddy;
    float slimFaceV = params.muteWarp ? 0.0f : params.slimFace;
    float bigEyeV = params.muteWarp ? 0.0f : params.bigEye;
    float chinV = params.muteWarp ? 0.0f : params.chin;
    float noseV = params.muteWarp ? 0.0f : params.noseSlim;
    float smileV = params.muteWarp ? 0.0f : params.smile;
    float foreheadV = params.muteWarp ? 0.0f : params.forehead;
    float darkCircleV = params.muteSkin ? 0.0f : params.darkCircle;
    float nasolabialV = params.muteSkin ? 0.0f : params.nasolabial;
    float eyebrowV = params.muteMakeup ? 0.0f : params.eyebrow;
    float lipV = params.muteMakeup ? 0.0f : params.lipstick;
    float blushV = params.muteMakeup ? 0.0f : params.blusher;
    float eyeMakeupV = params.muteMakeup ? 0.0f : params.eyeMakeup;
    float brightV = params.muteMakeup ? 0.0f : params.brightEye;
    float teethV = params.muteMakeup ? 0.0f : params.whitenTeeth;
    float shadowLiftV = params.muteFilter ? 0.0f : params.shadowLift;
    float highlightRollV = params.muteFilter ? 0.0f : params.highlightRoll;
    float faceLightV = params.muteFilter ? 0.0f : params.faceLight;
    float softGlowV = params.muteFilter ? 0.0f : params.softGlow;
    float contrastV = params.muteFilter ? 0.0f : params.contrast;
    float vibranceV = params.muteFilter ? 0.0f : params.vibrance;
    float warmthV = params.muteFilter ? 0.0f : params.warmth;
    float tintV = params.muteFilter ? 0.0f : params.tint;
    int toneStyleV = params.muteFilter ? 0 : params.toneStyle;
    float toneStrengthV = params.muteFilter ? 0.0f : params.toneStrength;
    float lutStrengthV = params.muteFilter ? 0.0f : params.lutStrength;
    if (params.bypass) {
        smooth = 0.0f;
        white = 0.0f;
        brightness = 0.0f;
        sharpen = 0.0f;
        ruddy = 0.0f;
        slimFaceV = bigEyeV = chinV = noseV = smileV = foreheadV = 0.0f;
        darkCircleV = nasolabialV = eyebrowV = lipV = blushV = eyeMakeupV = brightV = teethV = 0.0f;
        shadowLiftV = highlightRollV = faceLightV = softGlowV = 0.0f;
        contrastV = vibranceV = warmthV = tintV = 0.0f;
        toneStrengthV = lutStrengthV = 0.0f;
        toneStyleV = 0;
    }

    // Lazily initialize FreqSkin before ruddyFixed so GPU swizzle stays active.
    const float ruddyMapped = MapRuddy(ruddy);
    const bool wantSkin = !dynamicBypass_ || smooth > 0.001f || white > 0.001f ||
                          ruddyMapped > 0.001f || faceLightV > 0.001f;
    if (wantSkin && !reshape_) EnsureFreqSkin();

    // Front framing pass (zoom / pan / mirror / flip / rotation / 4:3 / free crop).
    // Kept active during `bypass` so "hold to compare" compares beauty ON vs OFF
    // at the exact same framing without violently jumping zoom/mirror.
    TransformParams tp = Framing(params);
    const bool needGpuTransformOnly =
        !tp.FrameIdentity() || tp.zoom > 1.001f || tp.flipV || (tp.rotation & 3) != 0;
    if (needGpuTransformOnly || !dynamicBypass_) EnsureTransform();

    auto convertBgraToRgbaCpu = [&](bool cpuMirror, int ruddyFix) {
        const size_t needed = (size_t)in.width * in.height * 4;
        if (rgbaScratch_.size() != needed) rgbaScratch_.resize(needed);

        const int outStride = in.width * 4;
        auto swizzle32 = [](uint32_t p) -> uint32_t {
            return ((p & 0x00FF0000u) >> 16) | (p & 0x0000FF00u) | ((p & 0x000000FFu) << 16) |
                   (p & 0xFF000000u);
        };
        if (ruddyFix == 0) {
            if (!cpuMirror) {
                for (int y = 0; y < in.height; ++y) {
                    const uint8_t* s = in.data.data() + (size_t)y * in.stride;
                    uint8_t* d = rgbaScratch_.data() + (size_t)y * outStride;
                    int x = 0;
                    for (; x + 4 <= in.width; x += 4) {
                        uint32_t p0, p1, p2, p3;
                        std::memcpy(&p0, s + 0, 4);
                        std::memcpy(&p1, s + 4, 4);
                        std::memcpy(&p2, s + 8, 4);
                        std::memcpy(&p3, s + 12, 4);
                        const uint32_t q0 = swizzle32(p0);
                        const uint32_t q1 = swizzle32(p1);
                        const uint32_t q2 = swizzle32(p2);
                        const uint32_t q3 = swizzle32(p3);
                        std::memcpy(d + 0, &q0, 4);
                        std::memcpy(d + 4, &q1, 4);
                        std::memcpy(d + 8, &q2, 4);
                        std::memcpy(d + 12, &q3, 4);
                        s += 16;
                        d += 16;
                    }
                    for (; x < in.width; ++x) {
                        d[0] = s[2];
                        d[1] = s[1];
                        d[2] = s[0];
                        d[3] = s[3];
                        s += 4;
                        d += 4;
                    }
                }
            } else {
                for (int y = 0; y < in.height; ++y) {
                    const uint8_t* srcRow = in.data.data() + (size_t)y * in.stride;
                    uint8_t* d = rgbaScratch_.data() + (size_t)y * outStride;
                    int x = 0;
                    for (; x + 4 <= in.width; x += 4) {
                        const uint8_t* s = srcRow + (size_t)(in.width - x - 4) * 4;
                        uint32_t p0, p1, p2, p3;
                        std::memcpy(&p0, s + 12, 4);
                        std::memcpy(&p1, s + 8, 4);
                        std::memcpy(&p2, s + 4, 4);
                        std::memcpy(&p3, s + 0, 4);
                        const uint32_t q0 = swizzle32(p0);
                        const uint32_t q1 = swizzle32(p1);
                        const uint32_t q2 = swizzle32(p2);
                        const uint32_t q3 = swizzle32(p3);
                        std::memcpy(d + 0, &q0, 4);
                        std::memcpy(d + 4, &q1, 4);
                        std::memcpy(d + 8, &q2, 4);
                        std::memcpy(d + 12, &q3, 4);
                        d += 16;
                    }
                    for (; x < in.width; ++x) {
                        const uint8_t* s = srcRow + (size_t)(in.width - 1 - x) * 4;
                        d[0] = s[2];
                        d[1] = s[1];
                        d[2] = s[0];
                        d[3] = s[3];
                        d += 4;
                    }
                }
            }
        } else {
            for (int y = 0; y < in.height; ++y) {
                const uint8_t* srcRow = in.data.data() + (size_t)y * in.stride;
                uint8_t* dst = rgbaScratch_.data() + (size_t)y * outStride;
                if (cpuMirror) {
                    for (int x = 0; x < in.width; ++x) {
                        const uint8_t* s = srcRow + (size_t)(in.width - 1 - x) * 4;
                        uint8_t* d = dst + (size_t)x * 4;
                        d[0] = s[2];
                        d[1] = s[1];
                        d[2] = s[0];
                        d[3] = s[3];
                        ApplyRuddy(d, ruddyFix);
                    }
                } else {
                    for (int x = 0; x < in.width; ++x) {
                        const uint8_t* s = srcRow + (size_t)x * 4;
                        uint8_t* d = dst + (size_t)x * 4;
                        d[0] = s[2];
                        d[1] = s[1];
                        d[2] = s[0];
                        d[3] = s[3];
                        ApplyRuddy(d, ruddyFix);
                    }
                }
            }
        }
    };

    // Smart Matting pass (AI Portrait Matting / Green-Blue Screen + Bokeh Blur).
    // Sits before skin smoothing & colour grading so hair edges remain sharp
    // and backdrop hue is unaffected by LUTs / warmth / tint.
    const bool wantChroma = params.chromaEnabled && !params.bypass && !params.muteChroma;
    if (wantChroma || !dynamicBypass_) EnsureChroma();
    const bool chromaActive = chroma_.Ready() && wantChroma;
    if (requireMatte && (!chromaActive || (needGpuTransformOnly && !transform_.Ready()))) {
        lastError_ = "AI background compositor unavailable";
        return false;
    }
    bool deferMaskUploadOnGl = false;
    bool purgeGlCache = false;
    if (chroma_.Ready()) {
        if (chromaActive || !dynamicBypass_ || reshape_) {
            chroma_.SetImageSize(in.width, in.height);
            // Only load/keep the 1080p background texture (16.6 MB CPU+GPU) when
            // bgMode == 1 (custom image); release it immediately in solid/blur modes.
            const bool wantImageBg = (params.chromaBgMode == 1) && !params.chromaBgPath.empty();
            const bool bgOk = wantImageBg ? chroma_.SetBackgroundFile(params.chromaBgPath) : false;
            if (!wantImageBg && !params.bypass) chroma_.ReleaseBackground();
            const bool aiMode = (params.chromaKeyMode == 0);
            // Do not clear the live texture on the extra split-preview bypass pass.
            const bool protect = !aiMode && params.chromaProtectPerson;
            if (!params.bypass) {
                if (chromaActive && (aiMode || protect)) {
                    const bool validNewMask =
                        portraitMask_.valid && portraitMask_.width > 0 && portraitMask_.height > 0 &&
                        portraitMask_.rgba.size() ==
                            (size_t)portraitMask_.width * portraitMask_.height * 4;
                    if (!reshape_ && validNewMask && chroma_.HasValidMask() &&
                        chroma_.CanUploadMaskInPlace(portraitMask_)) {
                        // Keep the normal path batched; recheck GPU validity before drawing.
                        deferMaskUploadOnGl = true;
                    } else {
                        chroma_.SetPortraitMask(portraitMask_);
                    }
                } else {
                    chroma_.SetPortraitMask({});
                }
            }
            ChromaKeyParams cp;
            cp.enabled = chromaActive;
            cp.keyMode = aiMode ? 0 : 1;
            cp.protectPerson = chromaActive && protect;
            cp.keyR = Clamp01(params.chromaKeyR);
            cp.keyG = Clamp01(params.chromaKeyG);
            cp.keyB = Clamp01(params.chromaKeyB);
            cp.similarity = Clamp01((aiMode ? params.chromaSimilarity : params.chromaKeySimilarity) / 10.0f);
            // Screen edges use one tuned feather/despill pair; only the key
            // range is exposed. Saved per-scene values remain for older builds.
            cp.smoothness = aiMode ? Clamp01(params.chromaSmoothness / 10.0f) : kScreenEdgeSmoothness;
            cp.spill = aiMode ? Clamp01(params.chromaSpill / 10.0f) : kScreenEdgeSpill;
            cp.bgBlur = Clamp01(params.chromaBgBlur / 10.0f);
            if (params.chromaBgMode == 2) {
                cp.bgMode = 2;
            } else if (params.chromaBgMode == 1 && bgOk) {
                cp.bgMode = 1;
            } else {
                cp.bgMode = 0;
            }
            cp.solidIndex = (params.chromaSolidIndex >= 0 && params.chromaSolidIndex < kSolidBgCount)
                                ? params.chromaSolidIndex
                                : 0;
            if (!chroma_.SetParams(cp) && requireMatte) {
                lastError_ = "AI background uniforms unavailable";
                return false;
            }
        } else if (chromaWasActive_ && !params.bypass) {
            chroma_.ReleasePortraitMask();
            chroma_.ReleaseBackground();
            chroma_.ResetHistory();
            purgeGlCache = true;
        } else if (!chromaActive && !params.bypass && chroma_.HasLoadedBackground()) {
            chroma_.ReleaseBackground();
        }
        if (!params.bypass) chromaWasActive_ = chromaActive;
    }

    const bool backdropOnly = requireMatte && !chroma_.HasValidMask();
    lastBackgroundOnly_ = backdropOnly;
    // The legacy fixed chain cannot remove its face and sticker passes. Without
    // a matte, let Process supply the independent solid instead of running it.
    if (backdropOnly && reshape_) return false;

    // Dense 16-bit displacement-field face sculpting (40+ YY-grade controls + L/R sub-controls).
    // Syncs the 6 legacy sliders into FaceWarpParams and outputs warped screen-space 468
    // landmarks so downstream Makeup & Stickers stay locked onto sculpted features.
    FaceWarpParams wp = (params.bypass || params.muteWarp) ? FaceWarpParams{} : params.sculpt;
    if (!params.bypass && !params.muteWarp) {
        wp.slimFace = MapFace(slimFaceV);
        wp.bigEye = MapFace(bigEyeV);
        wp.noseSlim = MapFace(noseV);
        wp.chin = chinV < -5.0f ? -1.0f : (chinV > 5.0f ? 1.0f : chinV / 5.0f);
        wp.smile = MapFace(smileV);
        wp.forehead = foreheadV < -5.0f ? -1.0f : (foreheadV > 5.0f ? 1.0f : foreheadV / 5.0f);
        // 窄脸 was removed from the UI (its effect overlapped 自然瘦脸). The
        // field stays on FaceWarpParams so old presets / --config-probe keep
        // parsing, but it is forced to zero here so a stale sc_narrow_face
        // value in an existing scene JSON can never re-enter the field.
        wp.narrowFace = 0.0f;
    }
    if (!dynamicBypass_ || (landmarks_.valid && wp.AnyActive())) EnsureWarp();
    if (warp_.Ready()) {
        warp_.SetImageSize(in.width, in.height);
        warp_.Update(landmarks_, tp, wp);
    }
    const FaceLandmarks& downstreamLm =
        (warp_.Ready() && warp_.IsActive()) ? warp_.WarpedScreenLandmarks() : landmarks_;
    const TransformParams downstreamTp =
        (warp_.Ready() && warp_.IsActive()) ? TransformParams{} : tp;

    if (freqSkinActive_) {
        FreqSkinParams fsp;
        fsp.smooth = MapSmooth(smooth);
        fsp.textureKeep = Clamp01(params.skinTexture / 10.0f);
        fsp.white = Clamp01(white / 10.0f);
        fsp.ruddy = ruddyMapped;
        fsp.fill = Clamp01(faceLightV / 10.0f);
        const PortraitMap* skin = nullptr;
        if (fsp.smooth + fsp.white + fsp.ruddy + fsp.fill > 0.001f) {
            FaceLandmarks screen = downstreamLm;
            if (!warp_.IsActive() && screen.valid) {
                const float aspect = float(in.width) / in.height;
                for (int i = 0; i < FaceLandmarks::kCount; ++i)
                    TransformFilter::MapPointForward(tp, aspect, screen.pts[2*i], screen.pts[2*i+1]);
            }
            skin = &portraitDetail_.Update(in, landmarks_, screen, fsp.smooth);
        } else if (!params.bypass) {
            portraitDetail_.Reset();
        }
        freqSkin_.Update(in.width, in.height, fsp, skin);
    } else if (beauty_) {
        beauty_->SetBlurAlpha(MapSmooth(smooth));
        beauty_->SetWhite(MapWhite(white));
        beauty_->SetSharpen(color_.Ready() ? 0.0f : MapSharpen(sharpen));
    } else if (!params.bypass) {
        portraitDetail_.Reset();
    }

    // Face-local material rendering uses the same post-sculpt geometry as skin.
    // Uses transformed landmarks so zoom / pan / mirror / rotation stay aligned.
    {
        const bool mkOn = !params.bypass && !params.muteMakeup;
        NaturalMakeupParams mp;
        mp.lipstick = MapFace(lipV);
        mp.lipShade = params.lipstickColor;
        mp.lipFinish = params.lipFinish;
        mp.blusher = MapFace(blushV);
        mp.blushStyle = params.blusherStyle;
        mp.contour = mkOn ? MapFace(params.contour) : 0.0f;
        // Linear: the look itself stages each layer along the strength.
        mp.eyeMakeup = Clamp01(eyeMakeupV / 10.0f);
        mp.eyeStyle = params.eyeStyle;
        mp.aegyoSal = mkOn ? MapFace(params.aegyoSal) : 0.0f;
        // Contact lenses removed from UI; keep zeroed for old preset compatibility.
        mp.contactLens = 0.0f;
        mp.contactShade = params.contactShade;
        mp.brightEye = MapFace(brightV);
        mp.whitenTeeth = MapFace(teethV);
        mp.darkCircle = MapFace(darkCircleV);
        mp.nasolabial = MapFace(nasolabialV);
        mp.eyebrow = MapFace(eyebrowV);
        mp.browColor = params.browColor;
        mp.browStyle = params.browStyle;
        const bool anyMakeup =
            mp.lipstick > 0.001f || mp.blusher > 0.001f || mp.contour > 0.001f ||
            mp.eyeMakeup > 0.001f || mp.aegyoSal > 0.001f || mp.brightEye > 0.001f ||
            mp.whitenTeeth > 0.001f || mp.darkCircle > 0.001f || mp.nasolabial > 0.001f ||
            mp.eyebrow > 0.001f;
        if (!dynamicBypass_ || (downstreamLm.valid && anyMakeup)) EnsureMakeup();
        if (makeup_.Ready()) {
            makeup_.SetImageSize(in.width, in.height);
            makeup_.Update(downstreamLm, downstreamTp, mp, in, landmarks_, params.bypass);
        }
    }

    // Colour / light / 3D LUT pass. Slider ranges are mapped here so the shader
    // stays in 0..1 / -1..1 and the UI keeps its friendly 0..10 / -5..5 world.
    auto clampSigned = [](float v) -> float {
        return v < -5.0f ? -1.0f : (v > 5.0f ? 1.0f : v / 5.0f);
    };
    bool needColor = false;
    {
        ColorGradeParams gp;
        gp.sharpen = Clamp01(sharpen / 10.0f);
        gp.shadowLift = Clamp01(shadowLiftV / 10.0f);
        gp.highlightRoll = Clamp01(highlightRollV / 10.0f);
        gp.faceLight = (freqSkinActive_ || !triedFreqSkin_) ? 0.f : Clamp01(faceLightV / 10.0f);
        gp.softGlow = Clamp01(softGlowV / 10.0f);
        gp.contrast = clampSigned(contrastV);
        gp.vibrance = clampSigned(vibranceV);
        gp.warmth = clampSigned(warmthV);
        gp.tint = clampSigned(tintV);
        gp.toneStyle = (toneStyleV >= 0 && toneStyleV < kToneStyleCount) ? toneStyleV : 0;
        gp.toneStrength = Clamp01(toneStrengthV / 10.0f);
        // Custom .cube 3D LUT and smart auto-color alignment removed from UI;
        // keep disabled cleanly while preserving config/preset schema compatibility.
        gp.lutStrength = 0.0f;
        gp.autoAlign = false;
        lightDiag_.valid = false;
        lightDiag_.tooDark = false;
        lightDiag_.strongBlueCast = false;

        const float colorRuddy = (freqSkinActive_ || !triedFreqSkin_) ? 0.f : ruddyMapped;
        needColor = gp.autoAlign || gp.sharpen > 0.001f || colorRuddy > 0.001f ||
                    gp.faceLight > 0.001f || (gp.toneStyle > 0 && gp.toneStrength > 0.001f) ||
                    (gp.lutStrength > 0.001f && color_.HasLoadedLut()) ||
                    std::fabs(gp.warmth) > 0.001f || std::fabs(gp.tint) > 0.001f ||
                    gp.shadowLift > 0.001f || gp.highlightRoll > 0.001f ||
                    std::fabs(gp.contrast) > 0.001f || std::fabs(gp.vibrance) > 0.001f ||
                    gp.softGlow > 0.001f || (!brightnessActive_ && std::fabs(brightness) > 0.001f);
        if (needColor || !dynamicBypass_) EnsureColor();
        if (color_.Ready() && (needColor || !dynamicBypass_)) {
            if (gp.toneStyle == 10 && gp.toneStrength > 0.001f) {
                // Trim out specular lights and black bars with the median of a sparse grid.
                int levels[64] = {};
                for (int y = 0; y < 18; ++y) {
                    const auto* row = in.data.data() + size_t((2*y+1)*in.height/36)*in.stride;
                    for (int x = 0; x < 32; ++x) {
                        const auto* pixel = row + ((2*x+1)*in.width/64)*4;
                        ++levels[(77*pixel[2] + 150*pixel[1] + 29*pixel[0]) >> 10];
                    }
                }
                int count = 0, median = 0;
                while (median < 63 && (count += levels[median]) < 288) ++median;
                float measured = (median+0.5f)/64.0f;
                sceneLight_ = sceneLight_ < 0 ? measured : sceneLight_ + 0.07f*(measured - sceneLight_);
                gp.sceneLight = sceneLight_;
            }
            color_.SetImageSize(in.width, in.height);
            if (!brightnessActive_) color_.SetExposure(brightness);
            color_.SetRuddy(colorRuddy);
            color_.SetGrade(gp);
        }
    }
    if (brightnessActive_ && brightness_) brightness_->setBrightness(brightness);

    // Animated FX pass (ambient particles, 468-pt expression bursts & face stickers).
    const bool wantAnimFx =
        !dynamicBypass_ ||
        (!params.bypass &&
         ((!params.muteAnim && (params.videoFxStyle > 0 || params.animStyle > 0)) ||
          (!params.muteExpr && (params.exprSmile || params.exprMouth || params.exprWink ||
                                params.exprBrow || !params.stickerPath.empty()))));
    if (wantAnimFx) EnsureAnimFx();
    if (animFx_.Ready()) {
        animFx_.SetImageSize(in.width, in.height);
        const double nowMs = std::chrono::duration<double, std::milli>(
                                 std::chrono::steady_clock::now().time_since_epoch())
                                 .count();
        if (animClockStartMs_ <= 0.0) {
            animClockStartMs_ = nowMs;
            animLastTickMs_ = nowMs;
        }
        const float timeSec = (float)((nowMs - animClockStartMs_) * 0.001);
        const float dtSec = (float)((nowMs - animLastTickMs_) * 0.001);
        animLastTickMs_ = nowMs;

        const bool stOk = animFx_.SetStickerFile(params.stickerPath);
        AnimatedFxParams fp;
        if (!params.bypass) {
            if (!params.muteAnim) {
                fp.videoFxStyle = params.videoFxStyle;
                fp.videoFxStrength = Clamp01(params.videoFxStrength / 10.0f);
                fp.animStyle = params.animStyle;
                fp.animStrength = Clamp01(params.animStrength / 10.0f);
                fp.animSpeed = Clamp01(params.animSpeed / 10.0f);
            }
            if (!params.muteExpr) {
                fp.exprSmile = params.exprSmile;
                fp.exprMouth = params.exprMouth;
                fp.exprWink = params.exprWink;
                fp.exprBrow = params.exprBrow;
                fp.stickerEnabled = stOk && !params.stickerPath.empty();
                fp.legacyPlacement = params.stickerLegacyPlacement;
                fp.stickerScale = params.stickerScale;
                fp.stickerOffsetY = params.stickerOffsetY;
            }
        }
        animFx_.Update(downstreamLm, downstreamTp, fp, timeSec, dtSec);
    }

    // Tail overlay pass (PNG borders, glow masks, logos). Zeroed during bypass
    // so "hold to compare" always shows the true clean camera picture.
    bool needOverlay = false;
    {
        const bool wantOv = !params.bypass && !params.muteOverlay &&
                            !params.overlayPath.empty() && params.overlayOpacity > 0.001f;
        if (wantOv || !dynamicBypass_) EnsureOverlay();
        if (overlay_.Ready() && (wantOv || !dynamicBypass_)) {
            overlay_.SetImageSize(in.width, in.height);
            const bool ovOk = overlay_.SetOverlayFile(params.overlayPath);
            OverlayParams op;
            op.mode = (params.overlayMode >= 0 && params.overlayMode < kOverlayModeCount)
                          ? params.overlayMode
                          : 0;
            op.blendMode = params.overlayBlend == 1 ? 1 : 0;
            op.opacity = (params.bypass || params.muteOverlay || !ovOk)
                             ? 0.0f
                             : Clamp01(params.overlayOpacity / 10.0f);
            op.scale = params.overlayScale;
            op.margin = params.overlayMargin;
            overlay_.SetParams(op);
            needOverlay = ovOk && op.opacity > 0.001f;
        }
    }

    // ---- 468 landmarks -> GPUPixel's 111-point mesh ----
    if (reshape_ && lipstick_ && blusher_) {
        const bool hasFace = landmarks_.valid && landmarks_.weight > 0.02f;
        static std::vector<float> lm111;
        if (hasFace) {
            lm111.assign(222, 0.0f);
            for (int i = 0; i < 111; ++i) {
                const int m = kGpu111To468[i];
                float x = landmarks_.pts[m * 2 + 0];
                if (params.mirror) x = 1.0f - x;
                lm111[i * 2 + 0] = x;
                lm111[i * 2 + 1] = landmarks_.pts[m * 2 + 1];
            }
        } else {
            lm111.clear();
        }
        const float k = landmarks_.weight;
        // The makeup filters convert each coordinate with 2*x-1 into clip space,
        // where +1 is the TOP of the frame. Our landmarks are image space (y down),
        // so they have to be flipped or the whole mesh renders upside down.
        static std::vector<float> lmGl;
        lmGl.resize(lm111.size());
        for (size_t q = 0; q + 1 < lm111.size(); q += 2) {
            lmGl[q] = lm111[q];
            lmGl[q + 1] = 1.0f - lm111[q + 1];
        }
        // Reshape reads the same 0..1 space but through its own index table.
        // Its shader declares facePoints[106*2], so hand it exactly that many
        // floats (passing 222 made the uniform upload mismatch the array size).
        static std::vector<float> lmReshape;
        static int reshapeFlip = -1;
        if (reshapeFlip < 0) {
            const char* env = std::getenv("BW_RESHAPE_Y");
            reshapeFlip = (env && std::strcmp(env, "raw") == 0) ? 0 : 1;
        }
        if (hasFace) {
            lmReshape.assign(kReshapeSlots * 2, 0.0f);
            // Eye zoom wants the *centre* of the eye ring, which MediaPipe does
            // not provide as a single point (468 has no iris), so average the
            // ring vertices instead of borrowing an eyelid point.
            auto meanXY = [&](std::initializer_list<int> ids, float& x, float& y) {
                x = 0.0f;
                y = 0.0f;
                for (int id : ids) {
                    x += landmarks_.pts[id * 2 + 0];
                    y += landmarks_.pts[id * 2 + 1];
                }
                const float n = (float)ids.size();
                x /= n;
                y /= n;
            };
            auto pull = [&](int idx, float& x, float& y) {
                if (idx == 74) {  // right eye centre
                    meanXY({33, 133, 159, 145}, x, y);
                } else if (idx == 77) {  // left eye centre
                    meanXY({362, 263, 386, 374}, x, y);
                } else if (idx == 72 || idx == 75) {
                    // enlargeEye() derives its radius from |radius point - centre|
                    // times 5, so this point is synthesised: a real corner gives a
                    // 95 px disc that bulges the whole mid-face, a real lid point a
                    // 20 px disc that does nothing. 45% of the way to the inner
                    // corner lands at ~45 px, one eye-and-a-bit wide.
                    float cx = 0.0f, cy = 0.0f, kx = 0.0f, ky = 0.0f;
                    if (idx == 72) {
                        meanXY({33, 133, 159, 145}, cx, cy);
                        kx = landmarks_.pts[133 * 2 + 0];
                        ky = landmarks_.pts[133 * 2 + 1];
                    } else {
                        meanXY({362, 263, 386, 374}, cx, cy);
                        kx = landmarks_.pts[362 * 2 + 0];
                        ky = landmarks_.pts[362 * 2 + 1];
                    }
                    x = cx + (kx - cx) * 0.45f;
                    y = cy + (ky - cy) * 0.45f;
                } else {
                    const int m = ReshapePoint468(idx);
                    x = landmarks_.pts[m * 2 + 0];
                    y = landmarks_.pts[m * 2 + 1];
                }
                if (params.mirror) x = 1.0f - x;
            };
            for (int i = 0; i < kReshapeSlots; ++i) {
                float x = 0.0f, y = 0.0f;
                pull(i, x, y);
                lmReshape[i * 2 + 0] = x;
                lmReshape[i * 2 + 1] = reshapeFlip ? 1.0f - y : y;
            }
        } else {
            lmReshape.clear();
        }
        reshape_->SetFaceLandmarks(lmReshape);
        lipstick_->SetFaceLandmarks(lmGl);
        blusher_->SetFaceLandmarks(lmGl);
        // FaceReshapeFilter has its own 17-point contract (see
        // reshape_points.h); the makeup filters keep the validated table.
        reshape_->SetFaceSlimLevel(MapFace(slimFaceV) * 0.15f * k);
        reshape_->SetEyeZoomLevel(MapFace(bigEyeV) * kEyeZoomScale * k);
    }

    const uint8_t* out = nullptr;
    int rawW = 0;
    int rawH = 0;

    if (reshape_) {
        // Legacy BEAUTY_FACE_FILTERS path: keep static chain unchanged.
        const int ruddyFixed =
            (ruddyMapped <= 0.001f || freqSkinActive_ || color_.Ready()) ? 0 : (int)(ruddyMapped * 256.0f);
        const bool useGpuSwizzle =
            transform_.Ready() && (ruddyFixed == 0) && (in.stride == in.width * 4);
        tp.swapRB = useGpuSwizzle;
        if (transform_.Ready()) {
            transform_.SetImageSize(in.width, in.height);
            transform_.SetParams(tp);
        }
        if (useGpuSwizzle) {
            if (!rgbaScratch_.empty()) std::vector<uint8_t>().swap(rgbaScratch_);
        } else {
            convertBgraToRgbaCpu(params.mirror && !transform_.Ready(), ruddyFixed);
        }
        const uint8_t* uploadPtr = useGpuSwizzle ? in.data.data() : rgbaScratch_.data();
        if (requireMatte) {
            gpupixel::GPUPixelContext::GetInstance()->SyncRunWithContext([] {
                ChromaKeyFilter::GlOkOnGlThread();
            });
        }
        auto src = gpupixel::SourceImage::CreateFromBuffer(in.width, in.height, 4, uploadPtr);
        if (!src) {
            lastError_ = "SourceImage::CreateFromBuffer failed";
            return false;
        }
        if (transform_.Ready())
            src->AddSink(transform_.Shared());
        else if (chroma_.Ready())
            src->AddSink(chroma_.Shared(), 0);
        else if (warp_.Ready())
            src->AddSink(warp_.Shared());
        else
            src->AddSink(reshape_);
        if (chroma_.Ready()) {
            chroma_.PrepareEdges(src, tp, landmarks_, in.captureTickMs, params.bypass);
            chroma_.RenderBackgroundInput();
        }
        if (color_.Ready()) color_.RenderLutInput();
        if (warp_.Ready()) warp_.RenderDispInput();
        if (makeup_.Ready()) makeup_.RenderMaterialInput();
        if (animFx_.Ready()) animFx_.RenderStickerInput();
        if (overlay_.Ready()) overlay_.RenderOverlayInput();
        src->Render();
        out = sink_->GetRgbaBuffer();
        rawW = sink_->GetWidth();
        rawH = sink_->GetHeight();
        if (requireMatte) {
            bool ok = false;
            gpupixel::GPUPixelContext::GetInstance()->SyncRunWithContext([&] {
                ok = ChromaKeyFilter::GlOkOnGlThread();
            });
            if (!ok) return false;
        }
    } else {
        // Modern zero-loss GPU pipeline:
        // 1. Dynamic inactive-pass bypass: only link filters that actually modify pixels
        //    on this frame (100% bit-exact parity with full chain, saves 40-75% iGPU bandwidth).
        //    When no GPU filter or non-mirror transform is active, run pure CPU BGRA->RGBA
        //    passthrough so Original mode uses zero GPU textures, FBOs, or readback buffers!
        // 2. Persistent zero-copy TextureSource updated via glTexSubImage2D (eliminates
        //    SourceImage's permanent 8.3 MB CPU image_bytes_ copy & glTexImage2D churn).
        // 3. Single batched SyncRunWithContext + 2-slot ping-pong FBO + direct glReadPixels.
        const bool inChroma = chroma_.Ready() && (!dynamicBypass_ || chromaActive);
        // A backdrop is not a face. Exclude all downstream effects even when
        // the diagnostic full-chain mode is on (skin maps contain live detail).
        const bool inWarp = !backdropOnly && warp_.Ready() && (!dynamicBypass_ || warp_.IsActive());
        const bool inFreqSkin = !backdropOnly && freqSkinActive_ && (!dynamicBypass_ || freqSkin_.IsActive());
        const bool inBeauty =
            !backdropOnly && !freqSkinActive_ && beauty_ &&
            (!dynamicBypass_ || smooth > 0.001f || white > 0.001f ||
             (!color_.Ready() && sharpen > 0.001f));
        const bool inMakeup = !backdropOnly && makeup_.Ready() && (!dynamicBypass_ || makeup_.IsActive());
        const bool inColor = !backdropOnly && color_.Ready() && (!dynamicBypass_ || needColor);
        const bool inBrightness = !backdropOnly && brightnessActive_ && brightness_ &&
                                  (!dynamicBypass_ || std::fabs(brightness) > 0.001f);
        const bool inAnimFx = !backdropOnly && animFx_.Ready() && (!dynamicBypass_ || animFx_.IsActive());
        const bool inOverlay = !backdropOnly && overlay_.Ready() && (!dynamicBypass_ || needOverlay);

        const bool anyEffectPass = inChroma || inWarp || inFreqSkin || inBeauty || inMakeup ||
                                   inColor || inBrightness || inAnimFx || inOverlay;
        const bool pureCpuPassthrough = dynamicBypass_ && !anyEffectPass && !needGpuTransformOnly;

        if (pureCpuPassthrough) {
            convertBgraToRgbaCpu(tp.mirror, 0);
            lastActivePassCount_ = 0;
            // Reclaim GPU input/FBO/readback buffers when user turns all effects off
            // (skip during transient bypass split-compare pass so compare stays instant).
            if (glTouched_ && !params.bypass &&
                (inputSrc_[0] || inputSrc_[1] || chainFb_[0] || chainFb_[1])) {
                gpupixel::GPUPixelContext::GetInstance()->SyncRunWithContext([&] {
                    for (auto& s : inputSrc_) {
                        if (s) s->RemoveAllSinks();
                        s.reset();
                    }
                    auto clearFb = [](const std::shared_ptr<gpupixel::Filter>& f) {
                        if (!f) return;
                        f->RemoveAllSinks();
                        f->ResetAndClean();
                        f->SetFramebuffer(nullptr);
                    };
                    clearFb(transform_.Shared());
                    clearFb(chroma_.Shared());
                    clearFb(warp_.Shared());
                    clearFb(freqSkin_.Shared());
                    clearFb(beauty_);
                    clearFb(makeup_.Shared());
                    clearFb(color_.Shared());
                    clearFb(brightness_);
                    clearFb(animFx_.Shared());
                    clearFb(overlay_.Shared());
                    chainFb_[0].reset();
                    chainFb_[1].reset();
                    chainFbW_ = chainFbH_ = 0;
                    linkedSrc_ = nullptr;
                    linkedDirectReadback_ = false;
                    linkedChain_.clear();
                    gpupixel::GPUPixelContext::GetInstance()->Clean();
                });
                if (!readbackScratch_.empty()) std::vector<uint8_t>().swap(readbackScratch_);
            }
            out = rgbaScratch_.data();
            rawW = in.width;
            rawH = in.height;
        } else {
            EnsureTransform();
            const int ruddyFixed =
                (ruddyMapped <= 0.001f || freqSkinActive_ || color_.Ready())
                    ? 0
                    : (int)(ruddyMapped * 256.0f);
            const bool useGpuSwizzle =
                transform_.Ready() && (ruddyFixed == 0) && (in.stride == in.width * 4);
            tp.swapRB = useGpuSwizzle;
            if (transform_.Ready()) {
                transform_.SetImageSize(in.width, in.height);
                transform_.SetParams(tp);
            }
            if (backdropOnly) {
                // Slot 0 sets the output size. Never supply camera pixels to it
                // while the mask is unavailable, even on the first frame.
                rgbaScratch_.assign(size_t(in.width) * in.height * 4, 0);
            } else if (useGpuSwizzle) {
                if (!rgbaScratch_.empty()) std::vector<uint8_t>().swap(rgbaScratch_);
            } else {
                convertBgraToRgbaCpu(params.mirror && !transform_.Ready(), ruddyFixed);
            }
            const uint8_t* uploadPtr = !backdropOnly && useGpuSwizzle ? in.data.data() : rgbaScratch_.data();

            const bool needTransform =
                transform_.Ready() &&
                (useGpuSwizzle || needGpuTransformOnly || tp.mirror);
            const bool inTransform = !backdropOnly && transform_.Ready() && (!dynamicBypass_ || needTransform);

            std::vector<std::shared_ptr<gpupixel::Filter>> chain;
            chain.reserve(8);
            if (inTransform) chain.push_back(transform_.Shared());
            if (inChroma) chain.push_back(chroma_.Shared());
            if (inWarp) chain.push_back(warp_.Shared());
            if (inFreqSkin) chain.push_back(freqSkin_.Shared());
            if (inBeauty) chain.push_back(beauty_);
            if (inMakeup) chain.push_back(makeup_.Shared());
            if (inColor) chain.push_back(color_.Shared());
            if (inBrightness) chain.push_back(brightness_);
            if (inAnimFx) chain.push_back(animFx_.Shared());
            if (inOverlay) chain.push_back(overlay_.Shared());
            lastActivePassCount_ = (int)chain.size();

            if (chain.empty() && transform_.Ready()) {
                chain.push_back(transform_.Shared());
                lastActivePassCount_ = 1;
            }
            if (inputW_ != in.width || inputH_ != in.height) {
                gpupixel::GPUPixelContext::GetInstance()->SyncRunWithContext([&] {
                    for (auto& s : inputSrc_) {
                        if (s) s->RemoveAllSinks();
                        s.reset();
                    }
                    linkedSrc_ = nullptr;
                    linkedChain_.clear();
                });
                inputW_ = in.width;
                inputH_ = in.height;
            }
            // Only allocate a second ping-pong input texture (8.3 MB GPU) when
            // green/blue screen temporal edge history actually holds the previous slot.
            // In normal & AI matting modes, keep a single slot 0 and free slot 1!
            const bool needHistoryPingPong = inChroma && (params.chromaKeyMode == 1);
            int slot = 0;
            if (needHistoryPingPong) {
                slot = inputSlot_;
                if (chroma_.UsesSource(inputSrc_[slot])) slot ^= 1;
                inputSlot_ = slot ^ 1;
            } else {
                inputSlot_ = 0;
                if (inputSrc_[1] && !chroma_.UsesSource(inputSrc_[1])) {
                    gpupixel::GPUPixelContext::GetInstance()->SyncRunWithContext([&] {
                        if (linkedSrc_ == inputSrc_[1].get()) linkedSrc_ = nullptr;
                        inputSrc_[1]->RemoveAllSinks();
                        inputSrc_[1].reset();
                    });
                }
            }

            const bool useDirectReadback =
                dynamicBypass_ && glfast::Ready() && !chain.empty();
            if (!useDirectReadback && !EnsureSink()) return false;
            const bool needCreateSrc = (!inputSrc_[slot] || !glfast::Ready());
            if (needCreateSrc && !glfast::Ready()) {
                inputSrc_[slot] =
                    gpupixel::SourceImage::CreateFromBuffer(in.width, in.height, 4, uploadPtr);
                linkedSrc_ = nullptr;
            }

            std::vector<gpupixel::Filter*> chainPtrs;
            chainPtrs.reserve(chain.size());
            for (const auto& f : chain) chainPtrs.push_back(f.get());

            if (useDirectReadback) {
                const size_t needBytes = (size_t)in.width * in.height * 4;
                if (readbackScratch_.size() != needBytes) readbackScratch_.resize(needBytes);
            }

            bool uploadOk = false;
            bool renderOk = false;
            bool readbackOk = false;
            const bool canSharePingPongFb = !beauty_ && !chain.empty();
            gpupixel::GPUPixelContext::GetInstance()->SyncRunWithContext([&] {
                if (requireMatte && glfast::Ready()) ChromaKeyFilter::GlOkOnGlThread();
                if (needCreateSrc && glfast::Ready()) {
                    inputSrc_[slot] =
                        glfast::CreateTextureSourceOnGlThread(in.width, in.height, uploadPtr);
                    linkedSrc_ = nullptr;
                    uploadOk = (inputSrc_[slot] != nullptr);
                } else if (!needCreateSrc) {
                    auto fb = inputSrc_[slot] ? inputSrc_[slot]->GetFramebuffer() : nullptr;
                    uploadOk = fb && glfast::UploadRgbaSubImage(fb->GetTexture(), in.width,
                                                                in.height, uploadPtr);
                } else {
                    uploadOk = (inputSrc_[slot] != nullptr);
                }
                if (!uploadOk || chain.empty()) return;
                if (requireMatte && !ChromaKeyFilter::GlOkOnGlThread()) return;
                auto& src = inputSrc_[slot];

                if (linkedSrc_ != src.get() || linkedDirectReadback_ != useDirectReadback ||
                    linkedChain_ != chainPtrs ||
                    (canSharePingPongFb && (chainFbW_ != in.width || chainFbH_ != in.height))) {
                    for (auto& s : inputSrc_) {
                        if (s) s->RemoveAllSinks();
                    }
                    auto clearNode = [](const std::shared_ptr<gpupixel::Filter>& f) {
                        if (!f) return;
                        f->RemoveAllSinks();
                        f->ResetAndClean();
                        f->SetFramebuffer(nullptr);
                    };
                    clearNode(transform_.Shared());
                    clearNode(chroma_.Shared());
                    clearNode(warp_.Shared());
                    clearNode(freqSkin_.Shared());
                    clearNode(beauty_);
                    clearNode(makeup_.Shared());
                    clearNode(color_.Shared());
                    clearNode(brightness_);
                    clearNode(animFx_.Shared());
                    clearNode(overlay_.Shared());

                    if (canSharePingPongFb) {
                        if (chainFbW_ != in.width || chainFbH_ != in.height) {
                            chainFb_[0].reset();
                            chainFb_[1].reset();
                            chainFbW_ = in.width;
                            chainFbH_ = in.height;
                        }
                        auto* factory = gpupixel::GPUPixelContext::GetInstance()->GetFramebufferFactory();
                        // Pass explicit TextureAttributes so we never import GPUPixelFramebuffer's
                        // static data symbol (which breaks /DELAYLOAD:gpupixel.dll).
                        const gpupixel::TextureAttributes fbAttrs = {
                            0x2601u, 0x2601u, 0x812Fu, 0x812Fu, 0x1908u, 0x1908u, 0x1401u};
                        if (!chainFb_[0]) {
                            chainFb_[0] = factory->CreateFramebuffer(in.width, in.height, false, fbAttrs);
                        }
                        if (chain.size() >= 2) {
                            if (!chainFb_[1]) {
                                chainFb_[1] = factory->CreateFramebuffer(in.width, in.height, false, fbAttrs);
                            }
                        } else {
                            chainFb_[1].reset();
                        }
                        for (size_t i = 0; i < chain.size(); ++i) {
                            auto& fb = chainFb_[i & 1];
                            if (!fb || !fb->HasFramebuffer() || !fb->GetTexture()) {
                                fb.reset();
                                return;
                            }
                            chain[i]->SetFramebuffer(fb);
                        }
                    } else {
                        chainFb_[0].reset();
                        chainFb_[1].reset();
                        chainFbW_ = chainFbH_ = 0;
                    }

                    src->AddSink(chain[0], 0);
                    for (size_t i = 0; i + 1 < chain.size(); ++i) {
                        chain[i]->AddSink(chain[i + 1], 0);
                    }
                    if (!useDirectReadback) {
                        chain.back()->AddSink(sink_, 0);
                    }
                    // Clear initial slot-0 references placed by AddSink so secondary
                    // bindings never trigger a multi-input filter prematurely.
                    for (const auto& f : chain) f->ResetAndClean();
                    if (!useDirectReadback && sink_) sink_->ResetAndClean();

                    linkedSrc_ = src.get();
                    linkedDirectReadback_ = useDirectReadback;
                    linkedChain_ = chainPtrs;
                }
                if (purgeGlCache) {
                    gpupixel::GPUPixelContext::GetInstance()->Clean();
                }

                // Bind secondary texture inputs ONLY for filters present in this frame's chain.
                if (inChroma) {
                    if (deferMaskUploadOnGl) {
                        chroma_.SetPortraitMaskOnGlThread(portraitMask_);
                        // The chain was built for a live face. On a late failure
                        // abort before drawing, not after applying skin/overlays.
                        if (requireMatte && !chroma_.HasValidMask()) return;
                    }
                    chroma_.PrepareEdgesOnGlThread(src, tp, landmarks_, in.captureTickMs,
                                                   params.bypass);
                    if (!chroma_.BindBackgroundInputOnGlThread()) return;
                }
                if (inWarp) warp_.BindDispInputOnGlThread();
                if (inFreqSkin) freqSkin_.RenderMapInput();
                if (inMakeup) makeup_.RenderMaterialInput();
                if (inColor) color_.BindLutInputOnGlThread();
                if (inAnimFx) animFx_.BindStickerInputOnGlThread();
                if (inOverlay) overlay_.BindOverlayInputOnGlThread();

                src->DoRender();

                if (useDirectReadback) {
                    auto fb = chain.back()->GetFramebuffer();
                    readbackOk = glfast::ReadFramebufferRgba(fb.get(), in.width, in.height,
                                                             readbackScratch_.data());
                }
                renderOk = !requireMatte || ChromaKeyFilter::GlOkOnGlThread();
            });

            // A sink from an earlier full-chain/bypass frame is NOT the output
            // of a direct-readback chain, even if the dimensions happen to match.
            if (!uploadOk || !renderOk || (useDirectReadback && !readbackOk)) {
                linkedSrc_ = nullptr;  // rebuild partially bound inputs on retry
                lastError_ = !uploadOk ? "GPU texture upload failed" : "GPU render/readback failed";
                return false;
            }
            if (useDirectReadback && readbackOk) {
                out = readbackScratch_.data();
                rawW = in.width;
                rawH = in.height;
            } else if (sink_) {
                out = sink_->GetRgbaBuffer();
                rawW = sink_->GetWidth();
                rawH = sink_->GetHeight();
            }
        }
    }

    if (!out) {
        lastError_ = "SinkRawData returned no buffer";
        return false;
    }
    if (rawW <= 0 || rawH <= 0) return false;
    if (requireMatte && (rawW != in.width || rawH != in.height)) return false;
    return FinishOutput(out, rawW, rawH, params, tp, downstreamLm);
}

bool BeautyEngine::FinishOutput(const uint8_t* out, int rawW, int rawH, const BeautyParams& params,
                                const TransformParams& tp, const FaceLandmarks& downstreamLm) {
    const uint8_t* stagePtr = out;
    int stageW = rawW;
    int stageH = rawH;

    // True lossless 4:3 classroom framing (e.g. 1920x1080 -> 1440x1080, 1280x720 -> 960x720):
    // 1:1 pixel crop with zero black bars and zero distortion, optionally tracking the
    // detected 468-pt face center smoothly with a deadzone + manual horizontal pan bias.
    const bool freeCropActive =
        (params.cropL + params.cropR + params.cropT + params.cropB) >= 0.0005f ||
        std::fabs(params.canvasScale - 1.0f) >= 0.001f ||
        std::fabs(params.canvasOffX) >= 0.0005f ||
        std::fabs(params.canvasOffY) >= 0.0005f;
    const bool doCrop43 = params.crop43 && !freeCropActive && (rawW * 3 > rawH * 4);
    if (doCrop43) {
        const int cropW = std::max(4, ((rawH * 4) / 3) & ~3);
        const int maxX0 = std::max(0, rawW - cropW);
        int x0 = maxX0 / 2;
        if (!params.bypass) {
            const float pan = std::max(-1.0f, std::min(1.0f, params.crop43Pan));
            if (params.crop43AutoCenter) {
                if (downstreamLm.valid) {
                    const float aspect = float(rawW) / rawH;
                    auto mapX = [&](int id) {
                        float fx = downstreamLm.pts[(size_t)id * 2 + 0];
                        float fy = downstreamLm.pts[(size_t)id * 2 + 1];
                        if (!warp_.IsActive()) TransformFilter::MapPointForward(tp, aspect, fx, fy);
                        return fx;
                    };
                    const float faceCx =
                        std::max(0.0f, std::min(1.0f, (mapX(1) + mapX(234) + mapX(454)) / 3.0f));
                    if (!crop43TrackInit_) {
                        crop43SmoothX_ = faceCx;
                        crop43TrackInit_ = true;
                    } else {
                        const float diff = faceCx - crop43SmoothX_;
                        if (std::fabs(diff) > 0.025f) {
                            const float target =
                                faceCx - (diff > 0.0f ? 0.025f : -0.025f);
                            crop43SmoothX_ += (target - crop43SmoothX_) * 0.085f;
                        }
                    }
                }
                // Hold the last smoothed face position when face tracking drops
                // instead of snapping back to center (prevents jumping/shaking).
                const float baseCx = crop43TrackInit_ ? crop43SmoothX_ : 0.5f;
                const float biasShift = pan * (0.5f * (float)maxX0 / (float)rawW);
                const float finalCx = baseCx + biasShift;
                x0 = (int)std::lround(finalCx * (float)rawW - (float)cropW * 0.5f);
            } else {
                crop43TrackInit_ = false;
                x0 = (int)std::lround((0.5f + 0.5f * pan) * (float)maxX0);
            }
            x0 = std::max(0, std::min(maxX0, x0));
            lastCrop43X0_ = x0;
        } else {
            // Bypass split-compare pass: reuse exact x0 so raw & beauty halves align pixel-for-pixel.
            x0 = std::max(0, std::min(maxX0, lastCrop43X0_));
        }

        crop43Scratch_.resize(static_cast<size_t>(cropW) * rawH * 4);
        const size_t srcStride = static_cast<size_t>(rawW) * 4;
        const size_t dstStride = static_cast<size_t>(cropW) * 4;
        const size_t byteOff = static_cast<size_t>(x0) * 4;
        for (int y = 0; y < rawH; ++y) {
            std::memcpy(crop43Scratch_.data() + static_cast<size_t>(y) * dstStride,
                        out + static_cast<size_t>(y) * srcStride + byteOff, dstStride);
        }
        stagePtr = crop43Scratch_.data();
        stageW = cropW;
        stageH = rawH;
    } else if (!params.bypass) {
        crop43TrackInit_ = false;
        if (!crop43Scratch_.empty()) std::vector<uint8_t>().swap(crop43Scratch_);
    }

    if (portraitOutput_) {
        portraitScratch_.resize(static_cast<size_t>(stageW) * stageH * 4);
        RotateRgba90Ccw(stagePtr, stageW, stageH, portraitScratch_.data());
        outputBuffer_ = portraitScratch_.data();
        outputWidth_ = stageH;
        outputHeight_ = stageW;
    } else {
        if (!portraitScratch_.empty()) std::vector<uint8_t>().swap(portraitScratch_);
        outputBuffer_ = stagePtr;
        outputWidth_ = stageW;
        outputHeight_ = stageH;
    }
    return true;
}
