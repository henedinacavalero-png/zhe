// ------------------------------------------------------------------
// color_effect_filter.h - portrait light & pro colour grading pass
//
// Single GPU fragment-shader pass (GPUPixel factory filter):
//   slot 0: main video stream
//
// Carries all geometry-free portrait lighting & grading controls:
//   ruddy         - skin-weighted warming (legacy fallback without FreqSkinFilter)
//   toneStyle     - original + 10 built-in portrait grades (0..10) + toneStrength (0..1)
//   shadowLift    - open backlit shadows while protecting deep blacks
//   highlightRoll - roll off harsh whiteboard / ceiling-light highlights
//   faceLight     - skin-weighted fill (legacy fallback without FreqSkinFilter)
//   softGlow      - 4-tap black-mist highlight scatter
//   contrast      - smooth mid-pivot contrast (-1..1)
//   vibrance      - skin-safe natural saturation (-1..1)
//   warmth        - cool/warm white balance (-1..1)
//   tint          - green/magenta fluorescent LED cast trim (-1..1)
//   exposure      - additive brightness trim (-1..1)
// ------------------------------------------------------------------
#pragma once

#include <memory>
#include <string>

namespace gpupixel {
class Filter;
}  // namespace gpupixel

// Original plus 10 built-in portrait tone styles (index 0..10).
constexpr int kToneStyleCount = 11;
const char* ToneStyleNameZh(int index);

struct ColorGradeParams {
    float sharpen = 0.0f;        // 0..1 independent edge-aware USM sharpen
    float shadowLift = 0.0f;     // 0..1
    float highlightRoll = 0.0f;  // 0..1
    float faceLight = 0.0f;      // 0..1
    float softGlow = 0.0f;       // 0..1
    float contrast = 0.0f;       // -1..1
    float vibrance = 0.0f;       // -1..1
    float warmth = 0.0f;         // -1..1
    float tint = 0.0f;           // -1..1
    int toneStyle = 0;           // 0..10
    float sceneLight = 0.5f;     // smoothed camera median for the natural grade
    float toneStrength = 0.0f;   // 0..1
};

class ColorEffectFilter {
public:
    // Must be called on the render thread; enters the GPUPixel context itself.
    bool Init(const std::string& name = "color_effect");
    void Shutdown();

    void SetGrade(const ColorGradeParams& p);
    void SetExposure(float exposure);
    void SetRuddy(float ruddy);
    void SetImageSize(int width, int height);

    gpupixel::Filter* Raw() const { return filter_.get(); }
    std::shared_ptr<gpupixel::Filter> Shared() const { return filter_; }
    bool Ready() const { return filter_ != nullptr; }

private:
    std::shared_ptr<gpupixel::Filter> filter_;

    ColorGradeParams grade_{};
    bool gradeUploaded_ = false;
    float exposure_ = -99.0f;
    float ruddy_ = -1.0f;
    int width_ = 0;
    int height_ = 0;
};
