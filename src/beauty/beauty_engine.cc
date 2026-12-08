// ------------------------------------------------------------------
// beauty_engine.cc
//
// camera frame (BGRA) -> BGRA->RGBA scratch (+ruddy) -> SourceImage
//                     -> BeautyFace -> Brightness -> SinkRawData
// ------------------------------------------------------------------
#include "beauty/beauty_engine.h"

#include <gpupixel/gpupixel.h>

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
    return std::pow(t, 1.5f);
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

bool BeautyEngine::Init(const std::string& resourceRoot) {
    if (inited_) return true;

    gpupixel::GPUPixel::SetResourcePath(resourceRoot);

    beauty_ = gpupixel::BeautyFaceFilter::Create();
    brightness_ = gpupixel::BrightnessFilter::Create(0.0f);
    sink_ = gpupixel::SinkRawData::Create();
    if (!beauty_ || !brightness_ || !sink_) {
        lastError_ = "core GPUPixel filters failed to create";
        return false;
    }
    // Portrait light / colour pass. Created through the factory inside the
    // GPUPixel context; it never touches geometry, so the no-warp guarantee
    // still holds.
    const bool transformOk = transform_.Init();
    if (!transformOk) Logf("[ENGINE] transform filter unavailable, mirror falls back to CPU");
    const bool chromaOk = chroma_.Init();
    if (!chromaOk) Logf("[ENGINE] chroma key filter unavailable");
    const bool warpOk = warp_.Init();
    if (!warpOk) Logf("[ENGINE] face warp filter unavailable");
    const bool freqSkinOk = freqSkin_.Init();
    if (!freqSkinOk) Logf("[ENGINE] frequency-separation skin filter unavailable, falling back to BeautyFace");
    const bool makeupOk = makeup_.Init();
    if (!makeupOk) Logf("[ENGINE] natural makeup filter unavailable");
    const bool colorOk = color_.Init();
    if (!colorOk) Logf("[ENGINE] color effect unavailable, chain stays classical");
    const bool animFxOk = animFx_.Init();
    if (!animFxOk) Logf("[ENGINE] animated fx filter unavailable");
    const bool overlayOk = overlay_.Init();
    if (!overlayOk) Logf("[ENGINE] overlay filter unavailable");

    // Legacy GPUPixel face filters stay opt-in via env var; Stage 3 & 4 use
    // our custom GPU FaceWarpFilter (before skin smoothing) and
    // NaturalMakeupFilter (after skin smoothing), both aligned to TransformFilter.
    const bool faceFiltersOn = std::getenv("BEAUTY_FACE_FILTERS") != nullptr;
    if (faceFiltersOn) {
        reshape_ = gpupixel::FaceReshapeFilter::Create();
        lipstick_ = gpupixel::LipstickFilter::Create();
        blusher_ = gpupixel::BlusherFilter::Create();
    }
    // Head of the skin chain: prefer single-pass GPU Frequency Separation skin
    // filter (saves 3 GPUPixel blur FBO passes & keeps real skin micro-texture).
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
        if (freqSkinOk && freqSkin_.Shared()) {
            head = freqSkin_.Shared();
            tail = freqSkin_.Shared();
            freqSkinActive_ = true;
            Logf("[ENGINE] Frequency Separation skin engine active (single-pass GPU)");
        }
    }
    if (warpOk && warp_.Shared()) {
        warp_.Shared()->AddSink(head);
        head = warp_.Shared();
    }
    if (chromaOk && chroma_.Shared()) {
        chroma_.Shared()->AddSink(head);
        head = chroma_.Shared();
    }
    if (transformOk && transform_.Shared()) {
        // Explicit slot 0: if head is ChromaKeyFilter, slot 1 owns the background image.
        transform_.Shared()->AddSink(head, 0);
    }

    // Natural makeup pass sits after skin smoothing and before colour grading so
    // lip/cheek shades blend harmoniously with the chosen portrait filter.
    if (makeupOk && makeup_.Shared()) {
        tail->AddSink(makeup_.Shared());
        tail = makeup_.Shared();
    }

    // Colour pass sits between the skin smoothing and the final overlay/readback.
    std::shared_ptr<gpupixel::Filter> afterColor;
    if (colorOk && color_.Shared()) {
        // Explicit slot 0: slot 1 is owned by ColorEffectFilter's 3D LUT texture.
        tail->AddSink(color_.Shared(), 0);
        afterColor = color_.Shared();
        brightnessActive_ = false;
    } else {
        tail->AddSink(brightness_);
        afterColor = brightness_;
        brightnessActive_ = true;
    }

    // Animated FX pass (GPU ambient animations, expression bursts & face stickers)
    // sits after colour grading and before static PNG borders/logos.
    std::shared_ptr<gpupixel::Filter> afterFx = afterColor;
    if (animFxOk && animFx_.Shared()) {
        afterColor->AddSink(animFx_.Shared(), 0);
        afterFx = animFx_.Shared();
    }

    // Overlay pass sits LAST so logos, borders and light-leak masks are never
    // blurred by skin smoothing or shifted by colour grades / LUTs.
    if (overlayOk && overlay_.Shared()) {
        afterFx->AddSink(overlay_.Shared(), 0);
        overlay_.Shared()->AddSink(sink_);
    } else {
        afterFx->AddSink(sink_);
    }

    inited_ = true;
    return true;
}

void BeautyEngine::Shutdown() {
    if (!inited_) return;
    reshape_.reset();
    lipstick_.reset();
    blusher_.reset();
    transform_.Shutdown();
    chroma_.Shutdown();
    warp_.Shutdown();
    freqSkin_.Shutdown();
    makeup_.Shutdown();
    color_.Shutdown();
    animFx_.Shutdown();
    overlay_.Shutdown();
    beauty_.reset();
    brightness_.reset();
    sink_.reset();
    rgbaScratch_.clear();
    portraitScratch_.clear();
    freqSkinActive_ = false;
    inited_ = false;
    outputBuffer_ = nullptr;
    outputWidth_ = 0;
    outputHeight_ = 0;
}

bool BeautyEngine::Process(Frame& in, const BeautyParams& params) {
    if (!inited_) {
        lastError_ = "engine not initialised";
        return false;
    }
    if (!in.Valid()) {
        lastError_ = "invalid input frame";
        return false;
    }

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
    float eyeshadowV = params.muteMakeup ? 0.0f : params.eyeshadow;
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
        darkCircleV = nasolabialV = eyebrowV = lipV = blushV = eyeshadowV = brightV = teethV = 0.0f;
        shadowLiftV = highlightRollV = faceLightV = softGlowV = 0.0f;
        contrastV = vibranceV = warmthV = tintV = 0.0f;
        toneStrengthV = lutStrengthV = 0.0f;
        toneStyleV = 0;
    }

    // Zero-copy GPU BGRA->RGBA fast path: when TransformFilter and ColorEffectFilter
    // are both ready and input rows are tightly packed, hand the BGRA frame straight
    // to OpenGL and let TransformFilter do `.bgra` swizzle at zero CPU cost (saves
    // an 8.3 MB/frame read + write loop on every 1080p frame).
    const float ruddyMapped = MapRuddy(ruddy);
    const int ruddyFixed = color_.Ready() ? 0 : (int)(ruddyMapped * 256.0f);
    const bool useGpuSwizzle =
        transform_.Ready() && (ruddyFixed == 0) && (in.stride == in.width * 4);

    if (!useGpuSwizzle) {
        const size_t needed = (size_t)in.width * in.height * 4;
        if (rgbaScratch_.size() != needed) rgbaScratch_.resize(needed);

        const int outStride = in.width * 4;
        const bool cpuMirror = params.mirror && !transform_.Ready();
        auto swizzle32 = [](uint32_t p) -> uint32_t {
            return ((p & 0x00FF0000u) >> 16) | (p & 0x0000FF00u) | ((p & 0x000000FFu) << 16) |
                   (p & 0xFF000000u);
        };
        if (ruddyFixed == 0) {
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
                        ApplyRuddy(d, ruddyFixed);
                    }
                } else {
                    for (int x = 0; x < in.width; ++x) {
                        const uint8_t* s = srcRow + (size_t)x * 4;
                        uint8_t* d = dst + (size_t)x * 4;
                        d[0] = s[2];
                        d[1] = s[1];
                        d[2] = s[0];
                        d[3] = s[3];
                        ApplyRuddy(d, ruddyFixed);
                    }
                }
            }
        }
    }

    // Front framing pass (zoom / pan / mirror / flip / rotation / 4:3 / 9:16).
    // Kept active during `bypass` so "hold to compare" compares beauty ON vs OFF
    // at the exact same framing without violently jumping zoom/mirror.
    TransformParams tp;
    tp.zoom = params.zoom < 1.0f ? 1.0f : (params.zoom > 2.0f ? 2.0f : params.zoom);
    tp.panX = params.panX < -1.0f ? -1.0f : (params.panX > 1.0f ? 1.0f : params.panX);
    tp.panY = params.panY < -1.0f ? -1.0f : (params.panY > 1.0f ? 1.0f : params.panY);
    tp.mirror = params.mirror;
    tp.flipV = params.flipV;
    tp.rotation = params.rotation & 3;
    tp.crop43 = params.crop43 && !params.portrait916;
    tp.portrait916 = params.portrait916;
    tp.swapRB = useGpuSwizzle;
    if (transform_.Ready()) {
        transform_.SetImageSize(in.width, in.height);
        transform_.SetParams(tp);
    }

    // Smart Matting pass (AI Portrait Matting / Green-Blue Screen + Bokeh Blur).
    // Sits before skin smoothing & colour grading so hair edges remain sharp
    // and backdrop hue is unaffected by LUTs / warmth / tint.
    if (chroma_.Ready()) {
        chroma_.SetImageSize(in.width, in.height);
        const bool bgOk = chroma_.SetBackgroundFile(params.chromaBgPath);
        const bool aiMode = (params.chromaKeyMode == 0);
        const bool chromaActive = params.chromaEnabled && !params.bypass && !params.muteChroma;
        if (chromaActive && aiMode) {
            chroma_.SetPortraitMask(portraitMask_);
        }
        ChromaKeyParams cp;
        cp.enabled = chromaActive;
        cp.keyMode = aiMode ? 0 : 1;
        cp.keyR = Clamp01(params.chromaKeyR);
        cp.keyG = Clamp01(params.chromaKeyG);
        cp.keyB = Clamp01(params.chromaKeyB);
        cp.similarity = Clamp01(params.chromaSimilarity / 10.0f);
        cp.smoothness = Clamp01(params.chromaSmoothness / 10.0f);
        cp.spill = Clamp01(params.chromaSpill / 10.0f);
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
        chroma_.SetParams(cp);
    }

    // Dense 16-bit displacement-field face sculpting (40+ YY-grade controls + L/R sub-controls).
    // Syncs the 6 legacy sliders into FaceWarpParams and outputs warped screen-space 468
    // landmarks so downstream Makeup & Stickers stay locked onto sculpted features.
    if (warp_.Ready()) {
        warp_.SetImageSize(in.width, in.height);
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
        warp_.Update(landmarks_, tp, wp);
    }
    const FaceLandmarks& downstreamLm =
        (warp_.Ready() && warp_.IsActive()) ? warp_.WarpedScreenLandmarks() : landmarks_;
    const TransformParams downstreamTp =
        (warp_.Ready() && warp_.IsActive()) ? TransformParams{} : tp;

    if (freqSkinActive_) {
        freqSkin_.SetImageSize(in.width, in.height);
        FreqSkinParams fsp;
        fsp.smooth = MapSmooth(smooth);
        fsp.textureKeep = Clamp01(params.skinTexture / 10.0f);
        fsp.white = Clamp01(white / 10.0f);
        freqSkin_.SetParams(fsp);

        // Face spatial gate: skin smoothing / whitening only inside a soft
        // face+neck ellipse. Built from the same screen-space landmarks as the
        // makeup pass (cheek edges 234/454, chin 152). When the face is lost the
        // last geometry is held while `on` fades to 0 (~200 ms), which degrades
        // gracefully to colour-probability-only instead of popping.
        {
            const FaceLandmarks& gl = downstreamLm;
            const bool hasFace = gl.valid && gl.weight > 0.02f;
            if (hasFace) {
                const float aspect = (float)in.width / (float)std::max(1, in.height);
                auto mp = [&](int id, float& x, float& y) {
                    x = gl.pts[id * 2 + 0];
                    y = gl.pts[id * 2 + 1];
                    TransformFilter::MapPointForward(downstreamTp, aspect, x, y);
                };
                float ax, ay, bx, by, chx, chy;
                mp(234, ax, ay);
                mp(454, bx, by);
                mp(152, chx, chy);
                const float cx = 0.5f * (ax + bx), cy = 0.5f * (ay + by);
                const float sx = bx - cx, sy = by - cy, dx = chx - cx, dy = chy - cy;
                if (std::hypot(sx, sy) > 0.01f && std::hypot(dx, dy) > 0.01f) {
                    skinGate_.cx = cx;
                    skinGate_.cy = cy;
                    skinGate_.sx = sx;
                    skinGate_.sy = sy;
                    skinGate_.dx = dx;
                    skinGate_.dy = dy;
                }
            }
            const double nowMs = std::chrono::duration<double, std::milli>(
                                     std::chrono::steady_clock::now().time_since_epoch())
                                     .count();
            double dt = (skinGateLastMs_ > 0.0) ? (nowMs - skinGateLastMs_) : 0.0;
            dt = dt < 0.0 ? 0.0 : (dt > 200.0 ? 200.0 : dt);
            skinGateLastMs_ = nowMs;
            const bool haveGeom = std::hypot(skinGate_.dx, skinGate_.dy) > 0.01f;
            const float target = (hasFace && haveGeom) ? 1.0f : 0.0f;
            // First sighting snaps on so offline renders / the first live frame
            // are gated immediately; afterwards both directions ease at 200 ms.
            if (target > 0.5f && skinGateOn_ <= 0.0f && dt == 0.0)
                skinGateOn_ = 1.0f;
            else
                skinGateOn_ += (target - skinGateOn_) * (float)(1.0 - std::exp(-dt / 200.0));
            FaceGate g = skinGate_;
            g.on = haveGeom ? skinGateOn_ : 0.0f;
            freqSkin_.SetFaceGate(g);
        }
    } else {
        beauty_->SetBlurAlpha(MapSmooth(smooth));
        beauty_->SetWhite(MapWhite(white));
        beauty_->SetSharpen(color_.Ready() ? 0.0f : MapSharpen(sharpen));
    }
    if (brightnessActive_) brightness_->setBrightness(brightness);

    // Single-pass exact-polygon natural makeup v2 & skin-detail retouch.
    // Uses transformed landmarks so zoom / pan / mirror / rotation stay aligned.
    if (makeup_.Ready()) {
        makeup_.SetImageSize(in.width, in.height);
        const bool mkOn = !params.bypass && !params.muteMakeup;
        NaturalMakeupParams mp;
        mp.lipstick = MapFace(lipV);
        mp.lipShade = params.lipstickColor;
        mp.lipFinish = params.lipFinish;
        mp.blusher = MapFace(blushV);
        mp.blushStyle = params.blusherStyle;
        mp.contour = mkOn ? MapFace(params.contour) : 0.0f;
        mp.eyeshadow = MapFace(eyeshadowV);
        mp.eyeshadowShade = params.eyeshadowColor;
        mp.eyeliner = mkOn ? MapFace(params.eyeliner) : 0.0f;
        mp.eyelinerColor = params.eyelinerColor;
        mp.aegyoSal = mkOn ? MapFace(params.aegyoSal) : 0.0f;
        mp.contactLens = mkOn ? MapFace(params.contactLens) : 0.0f;
        mp.contactShade = params.contactShade;
        mp.brightEye = MapFace(brightV);
        mp.whitenTeeth = MapFace(teethV);
        mp.darkCircle = MapFace(darkCircleV);
        mp.nasolabial = MapFace(nasolabialV);
        mp.eyebrow = MapFace(eyebrowV);
        mp.browColor = params.browColor;
        makeup_.Update(downstreamLm, downstreamTp, mp);
    }

    // Colour / light / 3D LUT pass. Slider ranges are mapped here so the shader
    // stays in 0..1 / -1..1 and the UI keeps its friendly 0..10 / -5..5 world.
    auto clampSigned = [](float v) -> float {
        return v < -5.0f ? -1.0f : (v > 5.0f ? 1.0f : v / 5.0f);
    };
    if (color_.Ready()) {
        color_.SetImageSize(in.width, in.height);
        if (!brightnessActive_) color_.SetExposure(brightness);
        color_.SetRuddy(ruddyMapped);
        // Load/switch custom .cube LUT if path changed (cached by path).
        const bool lutOk = color_.SetLutFile(params.lutPath);
        ColorGradeParams gp;
        gp.sharpen = Clamp01(sharpen / 10.0f);
        gp.shadowLift = Clamp01(shadowLiftV / 10.0f);
        gp.highlightRoll = Clamp01(highlightRollV / 10.0f);
        gp.faceLight = Clamp01(faceLightV / 10.0f);
        gp.softGlow = Clamp01(softGlowV / 10.0f);
        gp.contrast = clampSigned(contrastV);
        gp.vibrance = clampSigned(vibranceV);
        gp.warmth = clampSigned(warmthV);
        gp.tint = clampSigned(tintV);
        gp.toneStyle = (toneStyleV >= 0 && toneStyleV < kToneStyleCount) ? toneStyleV : 0;
        gp.toneStrength = Clamp01(toneStrengthV / 10.0f);
        gp.lutStrength = (lutOk && color_.HasLoadedLut()) ? Clamp01(lutStrengthV / 10.0f) : 0.0f;

        // Automatic camera white-balance + backlight WDR alignment:
        // Samples a lightweight 40x24 grid (~960 px, <0.04 ms) from the raw BGRA
        // input frame, neutralises cold/blue casts (e.g. Logitech C930c) and lifts
        // backlit dark faces to match clean, bright laptop cameras, while staying
        // an automatic no-op on already-balanced bright cameras (e.g. HP FHD).
        if (params.autoColorAlign && !params.bypass && !params.muteFilter && in.width >= 40 &&
            in.height >= 24 && !in.data.empty()) {
            constexpr int kGW = 40;
            constexpr int kGH = 24;
            constexpr int kN = kGW * kGH;
            float gR[kN], gG[kN], gB[kN], gL[kN], gMax[kN], gSat[kN];
            float lSort[kN];
            for (int gy = 0; gy < kGH; ++gy) {
                const int py = (gy * (in.height - 1)) / (kGH - 1);
                const uint8_t* row = in.data.data() + (size_t)py * in.stride;
                for (int gx = 0; gx < kGW; ++gx) {
                    const int px = (gx * (in.width - 1)) / (kGW - 1);
                    const uint8_t* q = row + (size_t)px * 4;
                    const float b = q[0] * (1.0f / 255.0f);
                    const float g = q[1] * (1.0f / 255.0f);
                    const float r = q[2] * (1.0f / 255.0f);
                    const float l = 0.299f * r + 0.587f * g + 0.114f * b;
                    const float mx = (r > g ? (r > b ? r : b) : (g > b ? g : b));
                    const float mn = (r < g ? (r < b ? r : b) : (g < b ? g : b));
                    const int idx = gy * kGW + gx;
                    gR[idx] = r;
                    gG[idx] = g;
                    gB[idx] = b;
                    gL[idx] = l;
                    gMax[idx] = mx;
                    gSat[idx] = (mx > 1e-4f) ? ((mx - mn) / mx) : 0.0f;
                    lSort[idx] = l;
                }
            }
            std::nth_element(lSort, lSort + (int)(kN * 0.65f), lSort + kN);
            const float p65 = lSort[(int)(kN * 0.65f)];
            float sumR = 0.0f, sumG = 0.0f, sumB = 0.0f;
            int cnt = 0;
            for (int i = 0; i < kN; ++i) {
                if (gL[i] >= p65 && gMax[i] < 0.97f && gSat[i] < 0.52f) {
                    sumR += gR[i];
                    sumG += gG[i];
                    sumB += gB[i];
                    ++cnt;
                }
            }
            if (cnt < 16) {
                std::nth_element(lSort, lSort + (int)(kN * 0.45f), lSort + kN);
                const float p45 = lSort[(int)(kN * 0.45f)];
                sumR = sumG = sumB = 0.0f;
                cnt = 0;
                for (int i = 0; i < kN; ++i) {
                    if (gL[i] >= p45 && gMax[i] < 0.99f) {
                        sumR += gR[i];
                        sumG += gG[i];
                        sumB += gB[i];
                        ++cnt;
                    }
                }
            }
            auto clampRange = [](float v, float lo, float hi) {
                return v < lo ? lo : (v > hi ? hi : v);
            };
            float tWbR = 1.0f, tWbG = 1.0f, tWbB = 1.0f;
            if (cnt > 0) {
                const float invC = 1.0f / (float)cnt;
                const float refR = sumR * invC;
                const float refG = sumG * invC;
                const float refB = sumB * invC;
                const float rawR = clampRange((refG * 1.025f) / (refR > 0.05f ? refR : 0.05f),
                                              0.72f, 1.60f);
                const float rawG = 1.0f;
                const float rawB = clampRange((refG * 0.980f) / (refB > 0.05f ? refB : 0.05f),
                                              0.65f, 1.40f);
                const float lg = 0.299f * rawR + 0.587f * rawG + 0.114f * rawB;
                const float invLg = 1.0f / (lg > 0.1f ? lg : 0.1f);
                const float nR = rawR * invLg;
                const float nG = rawG * invLg;
                const float nB = rawB * invLg;
                const float cast = std::max(
                    std::fabs(nR - 1.0f), std::max(std::fabs(nG - 1.0f), std::fabs(nB - 1.0f)));
                const float wbStr = clampRange((cast - 0.025f) / 0.06f, 0.0f, 0.96f);
                tWbR = 1.0f + (nR - 1.0f) * wbStr;
                tWbG = 1.0f + (nG - 1.0f) * wbStr;
                tWbB = 1.0f + (nB - 1.0f) * wbStr;
            }

            // Post-WB exposure & lower-center backlight WDR analysis
            float wbL[kN];
            float sumL = 0.0f;
            for (int i = 0; i < kN; ++i) {
                const float r = clampRange(gR[i] * tWbR, 0.0f, 1.0f);
                const float g = clampRange(gG[i] * tWbG, 0.0f, 1.0f);
                const float b = clampRange(gB[i] * tWbB, 0.0f, 1.0f);
                wbL[i] = 0.299f * r + 0.587f * g + 0.114f * b;
                lSort[i] = wbL[i];
                sumL += wbL[i];
            }
            const float meanL = sumL * (1.0f / (float)kN);
            std::nth_element(lSort, lSort + (int)(kN * 0.90f), lSort + kN);
            const float p90L = lSort[(int)(kN * 0.90f)];
            float expNeed = 0.0f;
            if (meanL < 0.75f) {
                const float e1 = (0.75f - meanL) / (meanL > 0.20f ? meanL : 0.20f);
                if (e1 > expNeed) expNeed = e1;
            }
            if (p90L < 0.93f) {
                const float e2 = (0.93f - p90L) / (p90L > 0.30f ? p90L : 0.30f);
                if (e2 > expNeed) expNeed = e2;
            }
            const float tExp = clampRange(1.0f + expNeed * 1.05f, 1.0f, 1.55f);

            int darkCnt = 0, lcTot = 0;
            for (int gy = 12; gy < 23; ++gy) {
                for (int gx = 8; gx < 32; ++gx) {
                    const float lEx = clampRange(wbL[gy * kGW + gx] * tExp, 0.0f, 1.0f);
                    if (lEx < 0.32f) ++darkCnt;
                    ++lcTot;
                }
            }
            const float darkFrac = (lcTot > 0) ? ((float)darkCnt / (float)lcTot) : 0.0f;
            const float dimCam = clampRange((tExp - 1.06f) / 0.30f, 0.0f, 1.0f);
            const float tWdr = clampRange(dimCam * (0.55f + 0.85f * darkFrac), 0.0f, 1.0f);

            // Temporal EMA: immediate snap on frame 0, fast settle during camera AE warmup,
            // silky flicker-free tracking thereafter.
            const float ema =
                (autoAlignFrames_ == 0) ? 1.0f : (autoAlignFrames_ < 16 ? 0.22f : 0.05f);
            autoWbR_ += (tWbR - autoWbR_) * ema;
            autoWbG_ += (tWbG - autoWbG_) * ema;
            autoWbB_ += (tWbB - autoWbB_) * ema;
            autoExp_ += (tExp - autoExp_) * ema;
            autoWdr_ += (tWdr - autoWdr_) * ema;
            if (autoAlignFrames_ < 10000) ++autoAlignFrames_;

            gp.autoAlign = true;
            gp.autoWbR = autoWbR_;
            gp.autoWbG = autoWbG_;
            gp.autoWbB = autoWbB_;
            gp.autoExp = autoExp_;
            gp.autoWdr = autoWdr_;
            lightDiag_.valid = true;
            lightDiag_.tooDark = false;
            lightDiag_.strongBlueCast = false;
        } else if (!params.autoColorAlign && !params.bypass && in.width >= 40 && in.height >= 24 &&
                   !in.data.empty() && (++lightDiagTick_ % 10 == 1)) {
            // Ultra-light passive 20x12 sample (240 px, <0.01ms every 10 frames) to detect
            // severely dark or cold-blue raw camera feeds for the one-shot outside-canvas hint.
            constexpr int kPW = 20, kPH = 12;
            double sumL = 0.0, wallR = 0.0, wallB = 0.0;
            int wallCnt = 0, darkSubj = 0, subjTot = 0;
            for (int gy = 0; gy < kPH; ++gy) {
                const int py = (gy * (in.height - 1)) / (kPH - 1);
                const uint8_t* row = in.data.data() + (size_t)py * in.stride;
                for (int gx = 0; gx < kPW; ++gx) {
                    const int px = (gx * (in.width - 1)) / (kPW - 1);
                    const uint8_t* q = row + (size_t)px * 4;
                    const float b = q[0] * (1.0f / 255.0f);
                    const float g = q[1] * (1.0f / 255.0f);
                    const float r = q[2] * (1.0f / 255.0f);
                    const float l = 0.299f * r + 0.587f * g + 0.114f * b;
                    sumL += l;
                    const float mx = (std::max)(r, (std::max)(g, b));
                    const float mn = (std::min)(r, (std::min)(g, b));
                    const float sat = (mx > 1e-4f) ? ((mx - mn) / mx) : 0.0f;
                    if (l > 0.35f && sat < 0.42f && gy < 9) {
                        wallR += r;
                        wallB += b;
                        ++wallCnt;
                    }
                    if (gy >= 5 && gy <= 11 && gx >= 4 && gx <= 15) {
                        if (l < 0.28f) ++darkSubj;
                        ++subjTot;
                    }
                }
            }
            const double meanL = sumL / (double)(kPW * kPH);
            const double darkFrac = (subjTot > 0) ? ((double)darkSubj / (double)subjTot) : 0.0;
            const bool blueCast = (wallCnt >= 18 && wallR > 0.1 && (wallB / wallR) > 1.18);
            const bool tooDark = (meanL < 0.36 && darkFrac > 0.45);
            lightDiag_.valid = true;
            lightDiag_.tooDark = tooDark;
            lightDiag_.strongBlueCast = blueCast;
        }

        color_.SetGrade(gp);
    }

    // Animated FX pass (ambient particles, 468-pt expression bursts & face stickers).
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
                fp.stickerScale = params.stickerScale;
                fp.stickerOffsetY = params.stickerOffsetY;
            }
        }
        animFx_.Update(downstreamLm, downstreamTp, fp, timeSec, dtSec);
    }

    // Tail overlay pass (PNG borders, glow masks, logos). Zeroed during bypass
    // so "hold to compare" always shows the true clean camera picture.
    if (overlay_.Ready()) {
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

    const uint8_t* uploadPtr = useGpuSwizzle ? in.data.data() : rgbaScratch_.data();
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
    else if (reshape_)
        src->AddSink(reshape_);
    else if (freqSkinActive_)
        src->AddSink(freqSkin_.Shared());
    else
        src->AddSink(beauty_);
    // Feed secondary texture slots (Background + LUT + Overlay) before firing
    // slot 0 so GPUPixel's multi-input sinks mark ready on this frame.
    if (chroma_.Ready()) chroma_.RenderBackgroundInput();
    if (color_.Ready()) color_.RenderLutInput();
    if (warp_.Ready()) warp_.RenderDispInput();
    if (animFx_.Ready()) animFx_.RenderStickerInput();
    if (overlay_.Ready()) overlay_.RenderOverlayInput();
    src->Render();

    const uint8_t* out = sink_->GetRgbaBuffer();
    if (!out) {
        lastError_ = "SinkRawData returned no buffer";
        return false;
    }
    const int rawW = sink_->GetWidth();
    const int rawH = sink_->GetHeight();
    if (rawW <= 0 || rawH <= 0) return false;

    // True native 9:16 vertical stream (1080x1920 at 1080p, 720x1280 at 720p):
    // extracts the centered 9:16 strip and bilinear-scales cleanly with zero
    // pillarbox black bars for Douyin / WeChat Channels / OBS vertical mode.
    if (params.portrait916 && params.portraitNative) {
        int cropW = (int)std::lround((double)rawH * 9.0 / 16.0);
        if (cropW < 16) cropW = 16;
        if (cropW > rawW) cropW = rawW;
        const int cropX0 = (rawW - cropW) / 2;
        int dstW = 0, dstH = 0;
        if (rawH >= 1000) {
            dstW = 1080;
            dstH = 1920;
        } else if (rawH >= 700) {
            dstW = 720;
            dstH = 1280;
        } else {
            dstW = (cropW + 3) & ~3;
            dstH = rawH & ~3;
            if (dstW < 16) dstW = 16;
            if (dstH < 16) dstH = 16;
        }
        portraitScratch_.resize((size_t)dstW * dstH * 4);
        std::vector<int> x0Lut((size_t)dstW);
        std::vector<int> x1Lut((size_t)dstW);
        std::vector<int> wxLut((size_t)dstW);  // 0..256 fixed point
        const float xScale = (float)cropW / (float)dstW;
        for (int dx = 0; dx < dstW; ++dx) {
            float sx = (float)cropX0 + ((float)dx + 0.5f) * xScale - 0.5f;
            if (sx < (float)cropX0) sx = (float)cropX0;
            if (sx > (float)(cropX0 + cropW - 1)) sx = (float)(cropX0 + cropW - 1);
            int ix = (int)sx;
            int ix1 = ix + 1;
            if (ix1 >= cropX0 + cropW) ix1 = cropX0 + cropW - 1;
            x0Lut[(size_t)dx] = ix * 4;
            x1Lut[(size_t)dx] = ix1 * 4;
            wxLut[(size_t)dx] = (int)((sx - (float)ix) * 256.0f + 0.5f);
        }
        const float yScale = (float)rawH / (float)dstH;
        for (int dy = 0; dy < dstH; ++dy) {
            float sy = ((float)dy + 0.5f) * yScale - 0.5f;
            if (sy < 0.0f) sy = 0.0f;
            if (sy > (float)(rawH - 1)) sy = (float)(rawH - 1);
            const int iy = (int)sy;
            const int iy1 = (iy + 1 < rawH) ? (iy + 1) : (rawH - 1);
            const int wy = (int)((sy - (float)iy) * 256.0f + 0.5f);
            const int iwy = 256 - wy;
            const uint8_t* row0 = out + (size_t)iy * rawW * 4;
            const uint8_t* row1 = out + (size_t)iy1 * rawW * 4;
            uint8_t* dst = portraitScratch_.data() + (size_t)dy * dstW * 4;
            for (int dx = 0; dx < dstW; ++dx) {
                const int o0 = x0Lut[(size_t)dx];
                const int o1 = x1Lut[(size_t)dx];
                const int wx = wxLut[(size_t)dx];
                const int iwx = 256 - wx;
                const uint8_t* p00 = row0 + o0;
                const uint8_t* p10 = row0 + o1;
                const uint8_t* p01 = row1 + o0;
                const uint8_t* p11 = row1 + o1;
                for (int c = 0; c < 3; ++c) {
                    const int top = p00[c] * iwx + p10[c] * wx;
                    const int bot = p01[c] * iwx + p11[c] * wx;
                    dst[c] = (uint8_t)((top * iwy + bot * wy + 32768) >> 16);
                }
                dst[3] = 255;
                dst += 4;
            }
        }
        outputBuffer_ = portraitScratch_.data();
        outputWidth_ = dstW;
        outputHeight_ = dstH;
        return true;
    }

    outputBuffer_ = out;
    outputWidth_ = rawW;
    outputHeight_ = rawH;
    return true;
}
