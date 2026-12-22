// ------------------------------------------------------------------
// animated_fx_filter.h - Single-pass 2-input GPU Animations, Expression
//                        Triggers & Face-Anchored PNG Stickers
//
// Input slot 0: live beauty + colour-graded 1080p camera frame
// Input slot 1: optional face-anchored transparent PNG sticker (or 1x1 dummy)
//
// Built via GPUPixel's factory (never subclasses gpupixel::Filter).
// Zero CPU cost for ambient animations; expressions reuse existing 468-pt
// FaceLandmarks with zero extra ONNX models.
// ------------------------------------------------------------------
#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "beauty/sticker_fit.h"
#include "beauty/transform_filter.h"
#include "face/face_tracker.h"

namespace gpupixel {
class Filter;
class SourceImage;
}  // namespace gpupixel

constexpr int kAnimStyleCount = 7;   // 0 = none, 1..6 = 6 ambient animations
const char* AnimStyleNameZh(int index);

constexpr int kVideoFxCount = 13;    // 0 = none, 1..12 = 12 Douyin-style GPU creative effects
const char* VideoFxNameZh(int index);
const char* VideoFxThumbFile(int index);

struct StickerEntry {
    std::string name;      // display stem (UTF-8)
    std::string fullPath;  // absolute path (UTF-8)
};

// Scans <dir> for *.png / *.jpg / *.jpeg / *.bmp (sorted, UTF-8).
std::vector<StickerEntry> ScanStickerDir(const std::string& dirUtf8);

struct ExpressionLiveState {
    bool smile = false;
    bool mouthOpen = false;
    bool wink = false;
    bool browRaise = false;
};

struct AnimatedFxParams {
    // 12 Douyin-style real-time GPU creative camera effects
    int videoFxStyle = 0;         // 0=关闭, 1..12 见 VideoFxNameZh
    float videoFxStrength = 0.8f; // 0..1

    // 6 full-screen GPU ambient animations
    int animStyle = 0;         // 0=无, 1=星光, 2=樱花, 3=爱心, 4=飘雪, 5=气泡, 6=追光
    float animStrength = 0.0f; // 0..1
    float animSpeed = 0.5f;    // 0..1 (mapped to 0.35x .. 2.2x)

    // 4 real-time 468-pt micro-expression triggers
    bool exprSmile = false;
    bool exprMouth = false;
    bool exprWink = false;
    bool exprBrow = false;

    // Face-anchored transparent PNG sticker
    float stickerScale = 1.0f;    // 0.4 .. 2.2
    float stickerOffsetY = 0.0f;  // -0.5 .. +0.5 (positive toward chin)
    bool stickerEnabled = false;
    bool legacyPlacement = false; // existing scene adjusted on the original canvas
};

class AnimatedFxFilter {
public:
    AnimatedFxFilter() = default;
    ~AnimatedFxFilter() { Shutdown(); }

    bool Init(const std::string& name = "AnimatedFxFilter");
    void Shutdown();

    bool Ready() const { return filter_ != nullptr; }
    bool IsActive() const { return wasActive_; }
    std::shared_ptr<gpupixel::Filter> Shared() const { return filter_; }

    void SetImageSize(int width, int height);

    // Loads & caches a transparent PNG/JPG face sticker (UTF-8 path).
    bool SetStickerFile(const std::string& utf8Path);
    bool HasLoadedSticker() const { return stickerLoaded_; }

    // Updates time, micro-expression detection/bursts, face anchor & GPU uniforms.
    void Update(const FaceLandmarks& lm, const TransformParams& xf, const AnimatedFxParams& p,
                float timeSec, float dtSec);

    ExpressionLiveState LiveExpressions() const { return liveExpr_; }

    // Fires slot 1 (sticker texture or 1x1 dummy) before slot 0 renders.
    void RenderStickerInput();
    void BindStickerInputOnGlThread();

private:
    struct StickerPlacement {
        float cx = 0, cy = 0, hx = 0, hy = 0, angle = 0;
    };
    bool PlaceSticker(const FaceLandmarks& lm, const TransformParams& xf,
                      const AnimatedFxParams& p, StickerPlacement& out);

    std::shared_ptr<gpupixel::Filter> filter_;
    std::shared_ptr<gpupixel::SourceImage> stickerSource_;
    std::shared_ptr<gpupixel::SourceImage> dummySource_;

    int width_ = 1920;
    int height_ = 1080;
    int stickerW_ = 1;
    int stickerH_ = 1;
    int stickerTrimX_ = 0, stickerTrimY_ = 0;
    const sticker_fit::Fit* stickerFit_ = nullptr;
    sticker_fit::Anchor legacyAnchor_ = sticker_fit::Anchor::Band;
    float lastSpan_ = 0.0f;  // only damp subpixel size noise; never delay the pivot
    std::string loadedPath_;
    bool stickerLoaded_ = false;
    bool wasActive_ = true;

    // Adaptive expression baselines & smooth burst envelopes (0..1)
    float baseSmileRatio_ = 0.0f;
    float baseEar_ = 0.0f;
    float baseBrowGap_ = 0.0f;
    bool basePrimed_ = false;

    float smileBurst_ = 0.0f;
    float mouthBurst_ = 0.0f;
    float winkBurst_ = 0.0f;
    float browBurst_ = 0.0f;
    float winkPosX_ = 0.5f;
    float winkPosY_ = 0.45f;
    ExpressionLiveState liveExpr_{};
};
