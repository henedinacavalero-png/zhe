// ------------------------------------------------------------------
// animated_fx_filter.h - Single-pass 2-input GPU Face-Anchored PNG Stickers
//
// Input slot 0: live beauty + colour-graded 1080p camera frame
// Input slot 1: optional face-anchored transparent PNG sticker (or 1x1 dummy)
//
// Built via GPUPixel's factory (never subclasses gpupixel::Filter).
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

struct StickerEntry {
    std::string name;      // display stem (UTF-8)
    std::string fullPath;  // absolute path (UTF-8)
};

// Scans <dir> for *.png / *.jpg / *.jpeg / *.bmp (sorted, UTF-8).
std::vector<StickerEntry> ScanStickerDir(const std::string& dirUtf8);

struct AnimatedFxParams {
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

    // Updates face anchor & GPU uniforms for the active sticker.
    void Update(const FaceLandmarks& lm, const TransformParams& xf, const AnimatedFxParams& p);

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
};
