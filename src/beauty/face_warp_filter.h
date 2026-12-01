// ------------------------------------------------------------------
// face_warp_filter.h - Restrained, glasses- & whiteboard-safe GPU face warp
//
// Single-pass GLSL 1.20 filter built via GPUPixel's factory (never subclasses
// gpupixel::Filter). Mounted after TransformFilter and before BeautyFaceFilter
// so landmarks stay aligned under zoom / pan / mirror / flip / rotation.
//
// Safety guarantees:
//   - Slim Face uses ONLY lower-jaw / below-glasses contour points with
//     inward-shifted, compact C2 kernels so glasses rims & background
//     whiteboard straight lines remain mathematically untouched.
//   - Big Eye radius stays inside the eye socket / glasses lens.
//   - Slim Nose & Chin Sculpt use tight local kernels with restrained caps.
//   - All 0 sliders (or bypass / invalid face) take a 1-instruction passthrough.
// ------------------------------------------------------------------
#pragma once

#include <memory>
#include <string>

#include "beauty/transform_filter.h"
#include "face/face_tracker.h"

namespace gpupixel {
class Filter;
}

struct FaceWarpParams {
    float slimFace = 0.0f;  // 0..1 mapped strength
    float bigEye = 0.0f;    // 0..1 mapped strength
    float noseSlim = 0.0f;  // 0..1 mapped strength
    float chin = 0.0f;      // -1..+1 signed (- = shorten, + = lengthen)
    float smile = 0.0f;     // 0..1 subtle mouth-corner lift
    float forehead = 0.0f;  // -1..+1 signed (- = lower hairline, + = raise hairline)
};

class FaceWarpFilter {
public:
    FaceWarpFilter() = default;
    ~FaceWarpFilter() { Shutdown(); }

    bool Init(const std::string& name = "FaceWarpFilter");
    void Shutdown();

    bool Ready() const { return filter_ != nullptr; }
    std::shared_ptr<gpupixel::Filter> Shared() const { return filter_; }

    void SetImageSize(int width, int height);
    void Update(const FaceLandmarks& lm, const TransformParams& xf, const FaceWarpParams& p);

private:
    std::shared_ptr<gpupixel::Filter> filter_;
    int width_ = 1920;
    int height_ = 1080;
    bool wasActive_ = false;
};
