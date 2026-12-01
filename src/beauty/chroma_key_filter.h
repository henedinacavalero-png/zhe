// ------------------------------------------------------------------
// chroma_key_filter.h - Unified 3-input GPU Smart Matting Filter
//
// Supports BOTH:
//   - keyMode == 0: AI Portrait Matting (no green screen) using a 256x144
//     PersonSegmenter alpha matte on slot 2 + GPU Joint Bilateral Upsample
//     aligned to the 1080p RGB frame + inward foreground color pull to strip
//     whiteboard/bright-wall halos around dark hair.
//   - keyMode == 1: Pure GPU YCbCr Chroma Key (green/blue screen) with
//     adaptive low-saturation luma guard and despill.
//
// Supports 3 background modes:
//   - bgMode == 0: Solid studio backdrop (5 presets incl. YY dark studio gray)
//   - bgMode == 1: Custom virtual background image (WIC PNG/JPG/BMP, cover fit)
//   - bgMode == 2: Foreground-aware DSLR Bokeh background blur
//
// Built via GPUPixel's factory (never subclasses gpupixel::Filter).
// Input slot 0: live transformed 1080p camera frame (RGBA)
// Input slot 1: cached background image SourceImage (or 1x1 dummy)
// Input slot 2: 256x144 AI portrait alpha matte SourceImage (or 1x1 dummy)
// ------------------------------------------------------------------
#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "face/person_segmenter.h"

namespace gpupixel {
class Filter;
class SourceImage;
}  // namespace gpupixel

struct BgEntry {
    std::string name;      // display stem (UTF-8)
    std::string fullPath;  // absolute path (UTF-8)
};

// Scans <dir> for *.png / *.jpg / *.jpeg / *.bmp (sorted, UTF-8).
std::vector<BgEntry> ScanBackgroundDir(const std::string& dirUtf8);

struct SolidBgPreset {
    const char* nameZh;
    float r, g, b;
};
constexpr int kSolidBgCount = 5;
const SolidBgPreset& GetSolidBgPreset(int index);

struct ChromaKeyParams {
    bool enabled = false;
    int keyMode = 0;           // 0 = AI portrait matting (no green screen), 1 = green/blue chroma key
    float keyR = 0.13f;        // 0..1 key backdrop colour (default studio green)
    float keyG = 0.70f;
    float keyB = 0.30f;
    float similarity = 0.40f;  // 0..1 (mapped from slider 0..10; AI = threshold, chroma = distance)
    float smoothness = 0.25f;  // 0..1 (mapped from slider 0..10; edge feather)
    float spill = 0.50f;       // 0..1 (mapped from slider 0..10; AI = dehalo, chroma = despill)
    float bgBlur = 0.60f;      // 0..1 (mapped from slider 0..10; Bokeh blur radius when bgMode == 2)
    int bgMode = 0;            // 0 = solid studio colour, 1 = custom image, 2 = background blur
    int solidIndex = 0;        // 0..4 (GetSolidBgPreset)
};

class ChromaKeyFilter {
public:
    ChromaKeyFilter() = default;
    ~ChromaKeyFilter() { Shutdown(); }

    bool Init(const std::string& name = "ChromaKeyFilter");
    void Shutdown();

    bool Ready() const { return filter_ != nullptr; }
    std::shared_ptr<gpupixel::Filter> Shared() const { return filter_; }

    void SetImageSize(int width, int height);

    // Loads & caches a background image (PNG/JPG/BMP). Empty path clears image.
    bool SetBackgroundFile(const std::string& utf8Path);
    bool HasLoadedBackground() const { return bgLoaded_; }

    // Uploads a new 256x144 AI portrait matte to slot 2 when mask.seq advances.
    void SetPortraitMask(const PortraitMask& mask);
    bool HasValidMask() const { return maskValid_; }

    void SetParams(const ChromaKeyParams& p);

    // Fires slot 1 (background) and slot 2 (AI mask) before slot 0 renders.
    void RenderBackgroundInput();

private:
    bool UploadBgRgba(const uint8_t* rgba, int w, int h);

    std::shared_ptr<gpupixel::Filter> filter_;
    std::shared_ptr<gpupixel::SourceImage> bgSource_;
    std::shared_ptr<gpupixel::SourceImage> dummySource_;
    std::shared_ptr<gpupixel::SourceImage> maskSource_;
    std::shared_ptr<gpupixel::SourceImage> dummyMaskSource_;

    int width_ = 1920;
    int height_ = 1080;
    int bgWidth_ = 1;
    int bgHeight_ = 1;
    std::string loadedPath_;
    bool bgLoaded_ = false;
    bool maskValid_ = false;
    uint64_t lastMaskSeq_ = 0;
    bool uploaded_ = false;
    ChromaKeyParams params_;
};
