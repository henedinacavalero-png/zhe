// ------------------------------------------------------------------
// natural_makeup_filter.h - Single-pass GPU natural makeup (lips / blush / eye / teeth)
//
// Uses exact MediaPipe 468 polygon contours (20-pt outer lip + 12-pt inner
// mouth) with fast AABB rejection so 98%+ of pixels exit in 4 float compares.
// Supports 6 lipstick shades, 3 blusher styles, elliptical eye brightening,
// and open-mouth teeth whitening - all in one GLSL 1.20 pass (~0.3 ms at 1080p)
// with zero geometric warping.
// ------------------------------------------------------------------
#pragma once

#include <array>
#include <memory>
#include <string>

#include "beauty/transform_filter.h"
#include "face/face_tracker.h"

namespace gpupixel {
class Filter;
}

constexpr int kLipShadeCount = 6;
constexpr int kBlushStyleCount = 3;
constexpr int kEyeshadowShadeCount = 4;

struct LipShade {
    const char* nameZh;
    float r, g, b;
};

const LipShade& GetLipShade(int index);
const char* BlushStyleNameZh(int index);
const LipShade& GetEyeshadowShade(int index);

struct NaturalMakeupParams {
    float lipstick = 0.0f;      // 0..1
    int lipShade = 0;           // 0..5
    float blusher = 0.0f;       // 0..1
    int blushStyle = 0;         // 0..2
    float eyeshadow = 0.0f;     // 0..1
    int eyeshadowShade = 0;     // 0..3
    float brightEye = 0.0f;     // 0..1
    float whitenTeeth = 0.0f;   // 0..1
    float darkCircle = 0.0f;    // 0..1 under-eye concealer
    float nasolabial = 0.0f;    // 0..1 nasolabial fold softening
    float eyebrow = 0.0f;       // 0..1 natural eyebrow definition
};

class NaturalMakeupFilter {
public:
    bool Init(const std::string& name = "natural_makeup");
    void Shutdown();

    void SetImageSize(int width, int height);

    // Computes transformed landmark uniforms and uploads them only when active.
    void Update(const FaceLandmarks& lm, const TransformParams& xf, const NaturalMakeupParams& p);

    gpupixel::Filter* Raw() const { return filter_.get(); }
    std::shared_ptr<gpupixel::Filter> Shared() const { return filter_; }
    bool Ready() const { return filter_ != nullptr; }

private:
    std::shared_ptr<gpupixel::Filter> filter_;
    int width_ = 1920;
    int height_ = 1080;
    bool wasActive_ = true;
};
