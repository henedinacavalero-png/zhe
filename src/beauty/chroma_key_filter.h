// ------------------------------------------------------------------
// chroma_key_filter.h - Unified 4-input GPU Smart Matting Filter
//
// Supports BOTH:
//   - keyMode == 0: AI Portrait Matting (no green screen) using an RVM
//     PersonSegmenter alpha matte on slot 2 + GPU Joint Bilateral Upsample
//     aligned to the 1080p RGB frame + inward foreground color pull to strip
//     whiteboard/bright-wall halos around dark hair.
//   - keyMode == 1: GPU green/blue screen key with optional high-confidence
//     portrait protection, shadow-adaptive hue matching and edge despill.
//
// Supports 3 background modes:
//   - bgMode == 0: Solid studio backdrop (5 presets incl. YY dark studio gray)
//   - bgMode == 1: Custom virtual background image (WIC PNG/JPG/BMP, cover fit)
//   - bgMode == 2: Foreground-aware DSLR Bokeh background blur
//
// Built via GPUPixel's factory (never subclasses gpupixel::Filter).
// Input slot 0: live transformed 1080p camera frame (RGBA)
// Input slot 1: cached background image SourceImage (or 1x1 dummy)
// Input slot 2: AI matte. Slot 3: previous camera texture (or dummy).
// ------------------------------------------------------------------
#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "face/person_segmenter.h"

namespace gpupixel {
class Filter;
class Source;
class SourceImage;
}  // namespace gpupixel

struct FaceLandmarks;

struct BgEntry {
    std::string name;      // display stem (UTF-8)
    std::string fullPath;  // absolute path (UTF-8)
};

// Scans <dir> for *.png / *.jpg / *.jpeg / *.bmp (sorted, UTF-8).
std::vector<BgEntry> ScanBackgroundDir(const std::string& dirUtf8);
// Top-down RGBA8, capped at 1280x720 like the GPU background texture.
bool DecodeBackdrop(const std::string& path, std::vector<uint8_t>& rgba, int& w, int& h);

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
    bool protectPerson = false; // chroma only; ignored without a valid portrait mask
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
    // Frees the 1080p background SourceImage (CPU+GPU ~16.6 MB) when not needed.
    void ReleaseBackground();

    // Cache by texture revision, not the original frame number of a rewarped mask.
    void SetPortraitMask(const PortraitMask& mask);
    // True when mask can be uploaded via glTexSubImage2D without allocating a new SourceImage.
    bool CanUploadMaskInPlace(const PortraitMask& mask) const;
    // Zero-extra-hop version for BeautyEngine's batched GL thread pass (in-place only).
    void SetPortraitMaskOnGlThread(const PortraitMask& mask);
    void ReleasePortraitMask();
    bool HasValidMask() const { return maskValid_; }

    bool SetParams(const ChromaKeyParams& p);
    // glfast upload/readback helpers only check arguments, not GL driver errors.
    static bool GlOkOnGlThread();
    static unsigned LastGlErrorOnGlThread();
    void SetCompatibility(bool compatible) { compatible_ = compatible; }
    void ResetHistory();
    bool UsesSource(const std::shared_ptr<gpupixel::Source>& s) const {
        return previous_ && previous_ == s;
    }
    void PrepareEdges(const std::shared_ptr<gpupixel::Source>& source,
                      const TransformParams& framing, const FaceLandmarks& face,
                      int64_t captureMs, bool bypass);
    void PrepareEdgesOnGlThread(const std::shared_ptr<gpupixel::Source>& source,
                                const TransformParams& framing, const FaceLandmarks& face,
                                int64_t captureMs, bool bypass);

    // Fires slot 1 (background) and slot 2 (AI mask) before slot 0 renders.
    void RenderBackgroundInput();
    bool BindBackgroundInputOnGlThread();

private:
    bool UploadBgRgba(const uint8_t* rgba, int w, int h);

    std::shared_ptr<gpupixel::Filter> filter_;
    std::shared_ptr<gpupixel::Source> bgSource_;
    std::shared_ptr<gpupixel::Source> dummySource_;
    std::shared_ptr<gpupixel::Source> maskSource_;
    std::shared_ptr<gpupixel::Source> dummyMaskSource_;

    std::shared_ptr<gpupixel::Source> previous_;
    int64_t previousMs_ = 0;
    bool previousBgra_ = false;
    int width_ = 0;
    int height_ = 0;
    int bgWidth_ = 1;
    int bgHeight_ = 1;
    std::string loadedPath_;
    bool bgLoaded_ = false;
    bool compatible_ = false;
    bool maskValid_ = false;
    int maskWidth_ = 0;
    int maskHeight_ = 0;
    uint64_t lastMaskRevision_ = 0;
    uint64_t lastMaskGeneration_ = 0;
    int lastEffBgMode_ = -1;
    bool lastMaskReady_ = false;
    bool uploaded_ = false;
    ChromaKeyParams params_;
};
