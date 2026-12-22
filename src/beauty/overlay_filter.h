// ------------------------------------------------------------------
// overlay_filter.h - GPU PNG/JPG frame, glow-mask & logo overlay pass
//
// Runs at the TAIL of the GPUPixel chain (after BeautyFace & ColorEffect):
//   ... -> ColorEffectFilter -> OverlayFilter -> SinkRawData
//
// Placing overlays last guarantees logos, borders and atmospheric light-leak
// masks stay razor-sharp and never suffer skin blur or LUT colour shifts.
// Decodes PNG/JPG/BMP via Windows Imaging Component (WIC) with full UTF-16
// support (Chinese filenames work natively, zero extra dependencies).
// ------------------------------------------------------------------
#pragma once

#include <memory>
#include <string>
#include <vector>

namespace gpupixel {
class Filter;
class SourceImage;
}  // namespace gpupixel

struct OverlayEntry {
    std::string name;      // display name without extension (UTF-8)
    std::string fullPath;  // full path (UTF-8)
};

// Layout modes for the overlay texture:
//   0 = Full-screen frame / atmosphere mask
//   1 = Top-Left corner logo
//   2 = Top-Right corner logo
//   3 = Bottom-Left corner logo
//   4 = Bottom-Right corner logo
constexpr int kOverlayModeCount = 5;
const char* OverlayModeNameZh(int mode);

struct OverlayParams {
    int mode = 0;           // 0..4
    int blendMode = 0;      // 0 = Normal Alpha, 1 = Screen (glow/light-leak mask)
    float opacity = 0.0f;   // 0..1
    float scale = 0.18f;    // corner width fraction (0.05..0.60)
    float margin = 0.03f;   // corner edge margin fraction (0..0.12)
};

class OverlayFilter {
public:
    bool Init(const std::string& name = "overlay");
    void Shutdown();

    void SetImageSize(int width, int height);
    void SetParams(const OverlayParams& p);
    bool SetOverlayFile(const std::string& path);

    bool HasLoadedOverlay() const { return loaded_; }
    const std::string& LoadedPath() const { return loadedPath_; }
    const std::string& LastError() const { return lastError_; }

    // Call once per frame right before SourceImage::Render() to mark slot 1 ready.
    void RenderOverlayInput();
    void BindOverlayInputOnGlThread();

    gpupixel::Filter* Raw() const { return filter_.get(); }
    std::shared_ptr<gpupixel::Filter> Shared() const { return filter_; }
    bool Ready() const { return filter_ != nullptr; }

private:
    void BindSource(const std::shared_ptr<gpupixel::SourceImage>& src, int imgW, int imgH);

    std::shared_ptr<gpupixel::Filter> filter_;
    std::shared_ptr<gpupixel::SourceImage> emptyTex_;
    std::shared_ptr<gpupixel::SourceImage> activeTex_;

    OverlayParams params_{};
    bool uploaded_ = false;
    int frameW_ = 1920;
    int frameH_ = 1080;
    int ovW_ = 1;
    int ovH_ = 1;
    bool loaded_ = false;
    std::string loadedPath_;
    std::string lastError_;
};

// Scans `dir` for *.png, *.jpg, *.jpeg files (UTF-8 names, sorted).
std::vector<OverlayEntry> ScanOverlayDir(const std::string& dir);
