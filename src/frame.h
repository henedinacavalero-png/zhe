// ------------------------------------------------------------------
// frame.h - one captured video frame, owned memory
// ------------------------------------------------------------------
#pragma once

#include <cstdint>
#include <vector>

// Geometry applied while copying the captured frame into the beauty pipeline:
// 4:3 centre crop plus mirror / vertical flip / 180-degree rotation.
// 90/270 are intentionally not implemented yet (deferred in the 2B plan).
struct OutputTransform {
    int cropX = 0;
    int cropY = 0;
    int cropW = 0;  // 0 = use the whole frame
    int cropH = 0;
    bool mirror = false;
    bool flipV = false;
    int rotate = 0;  // 0 or 180

    bool Cropped() const { return cropW > 0 && cropH > 0; }
};

enum class PixelFormat {
    BGRA,   // 4 bytes/px, memory order B,G,R,A
    RGBA,   // 4 bytes/px, memory order R,G,B,A
};

struct Frame {
    std::vector<uint8_t> data;
    int width = 0;
    int height = 0;
    int stride = 0;          // bytes per row of `data`
    PixelFormat format = PixelFormat::BGRA;
    int64_t timestampNs = 0; // source timestamp, 0 if unknown
    int64_t captureTickMs = 0;

    bool Valid() const { return !data.empty() && width > 0 && height > 0; }

    void Allocate(int w, int h, PixelFormat f) {
        width = w;
        height = h;
        format = f;
        stride = w * 4;
        data.resize(static_cast<size_t>(stride) * h);
    }
};