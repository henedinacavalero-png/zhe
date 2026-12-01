// ------------------------------------------------------------------
// chroma_key_filter.h - Pure GPU YCbCr Chroma Key (Green/Blue Screen)
//
// 2-input GPUPixel filter built via GPUPixel's factory (never subclasses
// gpupixel::Filter). Mounted right after TransformFilter and before
// FaceWarpFilter / BeautyFaceFilter so hair & shoulder edges stay sharp
// and key hue is immune to downstream colour grading / .cube LUTs.
//
// Input slot 0: live transformed camera frame (RGBA)
// Input slot 1: cached background image SourceImage (or 1x1 dummy when
//               using solid studio colour mode), decoded via Windows WIC
//               with full UTF-16 Chinese path support.
// ------------------------------------------------------------------
#pragma once

#include <memory>
#include <string>
#include <vector>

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
constexpr int kSolidBgCount = 4;
const SolidBgPreset& GetSolidBgPreset(int index);

struct ChromaKeyParams {
    bool enabled = false;
    float keyR = 0.13f;        // 0..1 key backdrop colour (default studio green)
    float keyG = 0.70f;
    float keyB = 0.30f;
    float similarity = 0.40f;  // 0..1 (mapped from slider 0..10)
    float smoothness = 0.20f;  // 0..1 (mapped from slider 0..10)
    float spill = 0.50f;       // 0..1 (mapped from slider 0..10)
    int bgMode = 0;            // 0 = solid studio colour, 1 = custom image
    int solidIndex = 0;        // 0..3 (GetSolidBgPreset)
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

    void SetParams(const ChromaKeyParams& p);

    // Fires slot 1 before slot 0 renders each frame (zero pixel upload).
    void RenderBackgroundInput();

private:
    bool UploadBgRgba(const uint8_t* rgba, int w, int h);

    std::shared_ptr<gpupixel::Filter> filter_;
    std::shared_ptr<gpupixel::SourceImage> bgSource_;
    std::shared_ptr<gpupixel::SourceImage> dummySource_;

    int width_ = 1920;
    int height_ = 1080;
    int bgWidth_ = 1;
    int bgHeight_ = 1;
    std::string loadedPath_;
    bool bgLoaded_ = false;
    bool uploaded_ = false;
    ChromaKeyParams params_;
};
