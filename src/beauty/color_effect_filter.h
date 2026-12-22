// ------------------------------------------------------------------
// color_effect_filter.h - portrait light, pro colour grading & 3D LUT pass
//
// Single GPU fragment-shader pass (2-texture GPUPixel factory filter):
//   slot 0: main video stream (from BeautyFaceFilter)
//   slot 1: 2D-unwrapped 3D .cube LUT strip (cached SourceImage, zero per-frame upload)
//
// Carries all geometry-free portrait lighting & grading controls:
//   ruddy         - skin-weighted warming (legacy fallback without FreqSkinFilter)
//   toneStyle     - original + 10 built-in portrait grades (0..10) + toneStrength (0..1)
//   custom .cube  - arbitrary 17^3/33^3/64^3 3D LUT + lutStrength (0..1)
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
class SourceImage;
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
    float sceneLight = 0.5f;    // smoothed camera median for the natural grade
    float toneStrength = 0.0f;   // 0..1
    float lutStrength = 0.0f;    // 0..1

    // Automatic camera white-balance + backlight WDR alignment (step 00 in shader)
    bool autoAlign = false;
    float autoWbR = 1.0f;
    float autoWbG = 1.0f;
    float autoWbB = 1.0f;
    float autoExp = 1.0f;
    float autoWdr = 0.0f;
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

    // Loads a .cube file into slot 1 (cached by path; empty path binds identity).
    bool SetLutFile(const std::string& path);
    bool HasLoadedLut() const { return lutLoaded_; }
    const std::string& LoadedLutPath() const { return loadedLutPath_; }
    const std::string& LastLutError() const { return lastLutError_; }

    // Must be called once per frame right before SourceImage::Render() so slot 1
    // marks ready inside GPUPixel's multi-input sink without re-uploading pixels.
    void RenderLutInput();
    void BindLutInputOnGlThread();

    gpupixel::Filter* Raw() const { return filter_.get(); }
    std::shared_ptr<gpupixel::Filter> Shared() const { return filter_; }
    bool Ready() const { return filter_ != nullptr; }

private:
    void BindLutSource(const std::shared_ptr<gpupixel::SourceImage>& src, float lutSize);

    std::shared_ptr<gpupixel::Filter> filter_;
    std::shared_ptr<gpupixel::SourceImage> identityLut_;
    std::shared_ptr<gpupixel::SourceImage> activeLut_;

    ColorGradeParams grade_{};
    bool gradeUploaded_ = false;
    float exposure_ = -99.0f;
    float ruddy_ = -1.0f;
    float lutSize_ = 2.0f;
    int width_ = 0;
    int height_ = 0;

    bool lutLoaded_ = false;
    std::string loadedLutPath_;
    std::string lastLutError_;
};
