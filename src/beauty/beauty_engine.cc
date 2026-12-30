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

// Mirrors GetLipShade() in natural_makeup_filter.cc. Kept for legacy callers.
LipColor LipstickColor(int index) {
    switch (index) {
        case 1: return {0.82f, 0.34f, 0.37f};  // 清透水红
        case 2: return {0.70f, 0.31f, 0.34f};  // 玫瑰豆沙
        case 3: return {0.82f, 0.24f, 0.29f};  // 草莓正红
        case 4: return {0.76f, 0.15f, 0.20f};  // 丝绒正红
        case 5: return {0.72f, 0.22f, 0.20f};  // 复古砖红
        case 6: return {0.60f, 0.20f, 0.19f};  // 枣泥红棕
        case 7: return {0.54f, 0.12f, 0.17f};  // 复古酒红
        default: return {0.72f, 0.42f, 0.42f}; // 裸感豆沙
    }
}

// A valid FBO may still hold last frame's pixels when a multi-input pass
// didn't fire. Require a fresh completion at the end of the actual graph.
struct BeautyEngine::RenderTicket final : gpupixel::Sink {
    bool complete = false;
    void Render() override { complete = true; }
};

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
    if (triedFreqSkin_) return;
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

    resourceRoot_ = resourceRoot;
    gpupixel::GPUPixel::SetResourcePath(resourceRoot);

    // All GPU filters (including TransformFilter) and SinkRawData are initialized
    // lazily on first active GPU pass, so pure Original passthrough runs on CPU
    // without even spawning an OpenGL context or shader-compiler heap.
    freqSkinActive_ = false;
    brightnessActive_ = false;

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
    checked_ = loggedGpu_ = rebuild_ = false;
    route_ = Route::Direct;
    consecutiveErrors_ = 0;
    retryAt_ = 0;
    retryDelay_ = 3000;
    safeComposite_.Reset();
    chromaWasActive_ = false;
    glTouched_ = false;
    triedTransform_ = false;
    triedChroma_ = triedWarp_ = triedFreqSkin_ = false;
    triedMakeup_ = triedColor_ = triedAnimFx_ = false;
    lastActivePassCount_ = 0;
    transform_.Shutdown();
    chroma_.Shutdown();
    warp_.Shutdown();
    portraitDetail_.Shutdown();
    freqSkin_.Shutdown();
    makeup_.Shutdown();
    color_.Shutdown();
    animFx_.Shutdown();
    beauty_.reset();
    brightness_.reset();
    sink_.reset();
    ticket_.reset();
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

#include "composite_recovery.inc"

bool BeautyEngine::Process(Frame& in, const BeautyParams& params) {
    // Establish privacy from user intent, not from which GPU passes happened
    // to initialise. Never leave Output() pointing at an earlier bypass frame.
    outputBuffer_ = nullptr;
    outputWidth_ = outputHeight_ = 0;
    health_ = {};
    lastError_.clear();
    glError_ = 0;
    lastBackgroundOnly_ = false;
    if (!in.Valid() || in.width > 16384 || in.height > 16384 || in.stride < in.width*4 ||
        in.data.size() < size_t(in.stride)*in.height) {
        lastError_ = "invalid input frame";
        return false;
    }
    const bool requireMatte = params.chromaEnabled && params.chromaKeyMode == 0 &&
                              !params.bypass && !params.muteChroma;
    portraitMatteValid_ = !requireMatte || SafeComposite::ValidMatte(portraitMask_, params);
    if (!inited_) {
        lastError_ = "engine not initialised";
    } else if (!requireMatte) {
        if (!params.bypass) safeComposite_.Reset();
        return ProcessFrame(in,params,false);
    } else {
        const bool hasMask = CanvasMask(portraitMask_) &&
                             SafeComposite::ValidMatte(portraitMask_, params);
        // Never infer hardware capability from the contents of a live image.
        // Only known synthetic pixels are a reliable oracle (empty rooms are valid).
        try {
            if (!checked_) {
                checked_ = true;
                if (!CheckComposite(Route::Direct)) {
                    health_.gpuFailed = true;
                    ReportRoute(CheckComposite(Route::Compatible) ? Route::Compatible : Route::Cpu,
                                "initial-check");
                }
            } else if (hasMask && retryAt_ && GetTickCount64() >= retryAt_) {
                const auto next = route_ == Route::Cpu ? Route::Compatible : Route::Direct;
                if (CheckComposite(next)) {
                    // Keep the backoff until the full-size live graph succeeds too.
                    route_ = next;
                    rebuild_ = true;
                    // A compatible compositor buys time but still retries Direct.
                    retryAt_ = next == Route::Compatible ? GetTickCount64() + retryDelay_ : 0;
                } else {
                    ReportRoute(route_,"retry-check-failed");
                }
            }
            if (route_ != Route::Cpu) {
                if (rebuild_) ResetCompositeResources(route_ == Route::Compatible);
                health_.route = route_;
                if (ProcessFrame(in,params,true)) {
                    if (!(hasMask && lastBackgroundOnly_)) {
                        if (hasMask) {
                            if (consecutiveErrors_)
                                Logf("[COMPOSITE] live-ok path=%s", RouteName(route_));
                            consecutiveErrors_ = 0;
                            if (route_ == Route::Direct) retryDelay_ = 3000;
                            safeComposite_.Reset();
                        }
                        return true;
                    }
                    // A validated mask must never silently produce a
                    // background-only frame. Fall back while keeping privacy.
                    if (lastError_.empty()) lastError_ = "mask-unavailable";
                    health_.gpuFailed = true;
                } else {
                    if (lastError_.empty()) lastError_ = "mask-unavailable";
                    health_.gpuFailed = true;
                }
            }
        } catch (const std::exception& e) {
            lastError_ = e.what();
            health_.gpuFailed = true;
            checked_ = true;
        }
        if (health_.gpuFailed && route_ != Route::Cpu) {
            ++consecutiveErrors_;
            rebuild_ = true;
            // Recover this very frame on CPU. Retry once with fresh resources on
            // the next frame, then bypass persistent upload and direct readback.
            if (consecutiveErrors_ == 1 && route_ == Route::Direct && retryDelay_ == 3000)
                ReportRoute(Route::Direct,lastError_.c_str());
            else if (route_ == Route::Direct)
                ReportRoute(Route::Compatible,lastError_.c_str());
            else
                ReportRoute(Route::Cpu,lastError_.c_str());
        }
        if (hasMask && CpuComposite(in,params)) return true;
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
        toneStrengthV = 0.0f;
        toneStyleV = 0;
    }

    // Lazily initialize FreqSkin before ruddyFixed so GPU swizzle stays active.
    const float ruddyMapped = MapRuddy(ruddy);
    const bool wantSkin = !dynamicBypass_ || smooth > 0.001f || white > 0.001f ||
                          ruddyMapped > 0.001f || faceLightV > 0.001f;
    if (wantSkin) EnsureFreqSkin();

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
    const bool compat = requireMatte && route_ == Route::Compatible;
    chroma_.SetCompatibility(compat);
    if (wantChroma || !dynamicBypass_) EnsureChroma();
    if (requireMatte && fault_ == Fault::AllGpu) {
        lastError_ = "probe-gpu-unavailable";
        return false;
    }
    const bool chromaActive = chroma_.Ready() && wantChroma;
    if (requireMatte && (!chromaActive || (needGpuTransformOnly && !transform_.Ready()))) {
        lastError_ = "AI background compositor unavailable";
        return false;
    }
    bool deferMaskUploadOnGl = false;
    bool purgeGlCache = false;
    if (chroma_.Ready()) {
        if (chromaActive || !dynamicBypass_) {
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
                        portraitMatteValid_ && portraitMask_.valid &&
                        portraitMask_.width > 0 && portraitMask_.height > 0 &&
                        portraitMask_.rgba.size() ==
                            (size_t)portraitMask_.width * portraitMask_.height * 4;
                    if (requireMatte && fault_ == Fault::Mask) {
                        lastError_ = "mask-upload";
                        return false;
                    }
                    if (requireMatte && !portraitMatteValid_) {
                        // An unverified / foreground-only mask must not reach
                        // the GPU: fall back to an independent opaque backdrop.
                        chroma_.SetPortraitMask({});
                    } else if (validNewMask && chroma_.HasValidMask() &&
                        chroma_.CanUploadMaskInPlace(portraitMask_)) {
                        // Keep the normal path batched; recheck GPU validity before drawing.
                        deferMaskUploadOnGl = true;
                    } else {
                        chroma_.SetPortraitMask(portraitMask_);
                        if (requireMatte && validNewMask && !chroma_.HasValidMask()) {
                            lastError_ = "mask-create";
                            gpupixel::GPUPixelContext::GetInstance()->SyncRunWithContext([&] {
                                glError_ = ChromaKeyFilter::LastGlErrorOnGlThread();
                            });
                            return false;
                        }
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
                gpupixel::GPUPixelContext::GetInstance()->SyncRunWithContext([&] {
                    glError_ = ChromaKeyFilter::LastGlErrorOnGlThread();
                });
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

    const bool backdropOnly = requireMatte && (!chroma_.HasValidMask() || !portraitMatteValid_);
    lastBackgroundOnly_ = backdropOnly;

    // Dense 16-bit displacement-field face sculpting (YY-grade controls + L/R sub-controls).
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

        const float colorRuddy = (freqSkinActive_ || !triedFreqSkin_) ? 0.f : ruddyMapped;
        needColor = gp.sharpen > 0.001f || colorRuddy > 0.001f ||
                    gp.faceLight > 0.001f || (gp.toneStyle > 0 && gp.toneStrength > 0.001f) ||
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

    // Face-anchored PNG sticker pass.
    const bool wantAnimFx =
        !dynamicBypass_ || (!params.bypass && !params.muteExpr && !params.stickerPath.empty());
    if (wantAnimFx) EnsureAnimFx();
    if (animFx_.Ready()) {
        animFx_.SetImageSize(in.width, in.height);
        const bool stOk = animFx_.SetStickerFile(params.stickerPath);
        AnimatedFxParams fp;
        if (!params.bypass && !params.muteExpr) {
            fp.stickerEnabled = stOk && !params.stickerPath.empty();
            fp.legacyPlacement = params.stickerLegacyPlacement;
            fp.stickerScale = params.stickerScale;
            fp.stickerOffsetY = params.stickerOffsetY;
        }
        animFx_.Update(downstreamLm, downstreamTp, fp);
    }

    const uint8_t* out = nullptr;
    int rawW = 0;
    int rawH = 0;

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

    const bool anyEffectPass = inChroma || inWarp || inFreqSkin || inBeauty || inMakeup ||
                               inColor || inBrightness || inAnimFx;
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
        const bool needHistoryPingPong = (inChroma && params.chromaKeyMode == 1) ||
                                         (params.bypass && chroma_.UsesSource(inputSrc_[0]));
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

        const bool fastUpload = !compat && glfast::Ready();
        const bool useDirectReadback = dynamicBypass_ && fastUpload && !chain.empty();
        if (!useDirectReadback && !EnsureSink()) return false;
        const bool needCreateSrc = !inputSrc_[slot] || !fastUpload;
        const double uploadStart = RenderClock();
        if (!fastUpload) {
            if (requireMatte) gpupixel::GPUPixelContext::GetInstance()->SyncRunWithContext([] {
                glfast::TakeError();
            });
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
        const bool canSharePingPongFb = !compat && !beauty_ && !chain.empty();
        const char* stage = "upload";
        auto error = [&]() {
            if (!requireMatte) return false;
            glError_ = glfast::TakeError();
            return glError_ != 0;
        };
        gpupixel::GPUPixelContext::GetInstance()->SyncRunWithContext([&] {
            static bool loggedDriver = false;
            if (!loggedDriver) {
                loggedDriver = true;
                loggedGpu_ = true;
                Logf("[GPU] vendor=%s renderer=%s gl_driver=%s glsl=%s fast=%d",
                     glfast::DriverString(0x1F00),glfast::DriverString(0x1F01),
                     glfast::DriverString(0x1F02),glfast::DriverString(0x8B8C),int(glfast::Ready()));
            }
            if (requireMatte && fastUpload) {
                if (fault_ == Fault::Stale) glfast::GetProcs().bindTexture(0,0);
                const auto prior = glfast::TakeError();
                if (prior && !glError_) {
                    static thread_local uint64_t lastLog = 0;
                    if (!lastLog || GetTickCount64() - lastLog >= 5000) {
                        Logf("[GL] prior error=0x%x before input upload",prior);
                        lastLog = GetTickCount64();
                    }
                }
            }
            if (requireMatte && fault_ == Fault::Input && !compat) return;
            if (needCreateSrc && fastUpload) {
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
            health_.uploadMs = RenderClock() - uploadStart;
            if (error() || !uploadOk || chain.empty()) return;
            stage = "framebuffer";
            const double renderStart = RenderClock();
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
                if (!useDirectReadback) chain.back()->AddSink(sink_, 0);
                if (!ticket_) ticket_ = std::make_shared<RenderTicket>();
                chain.back()->AddSink(ticket_,0);
                ticket_->ResetAndClean();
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

            if (error() || !ticket_) return;
            // Bind secondary texture inputs ONLY for filters present in this frame's chain.
            if (inChroma) {
                stage = "mask-subimage";
                if (deferMaskUploadOnGl) {
                    chroma_.SetPortraitMaskOnGlThread(portraitMask_);
                    // The chain was built for a live face. On a late failure
                    // abort before drawing, not after applying skin/overlays.
                    if (requireMatte && !chroma_.HasValidMask()) {
                        glError_ = ChromaKeyFilter::LastGlErrorOnGlThread();
                        return;
                    }
                }
                stage = "chroma-bind";
                chroma_.PrepareEdgesOnGlThread(src, tp, landmarks_, in.captureTickMs,
                                               params.bypass);
                if (fault_ == Fault::Bind || !chroma_.BindBackgroundInputOnGlThread() || error()) return;
            }
            stage = "effect-bind";
            if (inWarp) warp_.BindDispInputOnGlThread();
            if (inFreqSkin) freqSkin_.RenderMapInput();
            if (inMakeup) makeup_.RenderMaterialInput();
            if (inAnimFx) animFx_.BindStickerInputOnGlThread();
            if (error()) return;
            stage = "draw";
            ticket_->complete = false;
            if (fault_ != Fault::Render) src->DoRender();
            health_.renderMs = RenderClock() - renderStart;
            if (error() || !ticket_->complete) return;
            if (useDirectReadback) {
                stage = "direct-read";
                if (fault_ == Fault::Read) return;
                const double readStart = RenderClock();
                auto fb = chain.back()->GetFramebuffer();
                readbackOk = glfast::ReadFramebufferRgba(fb.get(), in.width, in.height,
                                                         readbackScratch_.data());
                health_.readMs = RenderClock() - readStart;
            }
            renderOk = !error();
        });

        // A sink from an earlier full-chain/bypass frame is NOT the output
        // of a direct-readback chain, even if the dimensions happen to match.
        if (!uploadOk || !renderOk || (useDirectReadback && !readbackOk)) {
            linkedSrc_ = nullptr;  // rebuild partially bound inputs on retry
            lastError_ = stage;
            return false;
        }
        if (useDirectReadback && readbackOk) {
            out = readbackScratch_.data();
            rawW = in.width;
            rawH = in.height;
        } else if (sink_) {
            rawW = sink_->GetWidth();
            rawH = sink_->GetHeight();
            if (rawW != in.width || rawH != in.height) {
                lastError_ = "sink-size";
                return false;
            }
            const double readStart = RenderClock();
            out = sink_->GetRgbaBuffer();
            if (requireMatte) {
                gpupixel::GPUPixelContext::GetInstance()->SyncRunWithContext([&] {
                    glError_ = glfast::TakeError();
                });
                if (glError_) { lastError_ = "compatible-read"; return false; }
            }
            health_.readMs = RenderClock() - readStart;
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
