// ------------------------------------------------------------------
// transform_filter.h - GPU camera framing pass (zoom / pan / mirror / flip / rotate / 4:3)
//
// Runs at the front of the GPUPixel chain:
//   SourceImage -> TransformFilter -> [reshape] -> BeautyFace -> ColorEffect -> Overlay -> Sink
//
// Pure single-pass GLSL 1.20 (~0.25 ms at 1080p). Also exposes a matching CPU
// point mapper so 468 face landmarks stay aligned with any zoom/pan/mirror/flip.
// ------------------------------------------------------------------
#pragma once

#include <memory>
#include <string>

namespace gpupixel {
class Filter;
}

struct TransformParams {
    float zoom = 1.0f;     // 1.0 .. 2.0
    float panX = 0.0f;     // -1.0 .. 1.0 (clamped within zoom margin: no black bars)
    float panY = 0.0f;     // -1.0 .. 1.0
    bool mirror = false;   // horizontal mirror
    bool flipV = false;    // vertical flip
    int rotation = 0;         // 0=0, 1=90 CW, 2=180, 3=270 CW
    bool crop43 = false;      // 4:3 broadcast pillarbox inside 16:9 frame
    bool portrait916 = false; // legacy, no longer applied
    bool swapRB = false;      // GPU BGRA->RGBA swizzle (avoids 8.3 MB/frame CPU copy)

    // Free crop + canvas placement. All zero / scale 1 / offset 0 = identity.
    float cropL = 0.0f;
    float cropR = 0.0f;
    float cropT = 0.0f;
    float cropB = 0.0f;
    float canvasScale = 1.0f;
    float canvasOffX = 0.0f;
    float canvasOffY = 0.0f;

    // True when no crop and no canvas move/scale is in effect.
    bool FrameIdentity() const {
        return cropL + cropR + cropT + cropB < 0.0005f &&
               canvasScale > 0.999f && canvasScale < 1.001f &&
               canvasOffX > -0.0005f && canvasOffX < 0.0005f &&
               canvasOffY > -0.0005f && canvasOffY < 0.0005f;
    }
};

class TransformFilter {
public:
    bool Init(const std::string& name = "transform");
    void Shutdown();

    void SetParams(const TransformParams& p);
    void SetImageSize(int width, int height);

    gpupixel::Filter* Raw() const { return filter_.get(); }
    std::shared_ptr<gpupixel::Filter> Shared() const { return filter_; }
    bool Ready() const { return filter_ != nullptr; }

    // Maps a normalised raw-camera landmark (0..1, y down) into the transformed
    // output frame space so face effects track zoomed/mirrored video accurately.
    static void MapPointForward(const TransformParams& p, float aspect, float& x, float& y);

private:
    std::shared_ptr<gpupixel::Filter> filter_;
    TransformParams params_{};
    bool uploaded_ = false;
    int width_ = 0;
    int height_ = 0;
};
