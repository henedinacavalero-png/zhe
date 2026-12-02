// ------------------------------------------------------------------
// natural_makeup_filter.h - Single-pass GPU Makeup Engine v2
//
// Full-face real-time 9-layer GLSL 1.20 makeup locked onto MediaPipe 468
// landmarks (post-sculpt warped landmarks so makeup never drifts):
//   1. Lipstick (8 shades x 3 finishes: matte / gloss / gradient bite)
//   2. Teeth whitening (open-mouth gated)
//   3. Blusher (4 styles: apple / drunk-igari+nose / peach / sculpted)
//   4. 3D Contour & Nose-Bridge Highlight (shadow sides + luminous ridge)
//   5. Two-zone Gradient Eyeshadow (6 palettes: base + outer-V + pearl)
//   6. Precision Upper Eyeliner (exact lash-curve polyline + soft wing)
//   7. Aegyo-Sal / Lying Silkworm (soft lower-lid pearl puff + crease)
//   8. Colored Contact Lenses (4 natural iris shades + limbal ring)
//   9. Natural Feathered Eyebrow (4 brow colors) + Bright Eye + Concealer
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

constexpr int kLipShadeCount = 8;
constexpr int kLipFinishCount = 3;
constexpr int kBlushStyleCount = 4;
constexpr int kEyeshadowShadeCount = 6;
constexpr int kBrowColorCount = 4;
constexpr int kContactShadeCount = 4;

struct LipShade {
    const char* nameZh;
    float r, g, b;
};

const LipShade& GetLipShade(int index);
const char* LipFinishNameZh(int index);
const char* BlushStyleNameZh(int index);
const LipShade& GetEyeshadowShade(int index);
const LipShade& GetBrowColor(int index);
const LipShade& GetContactShade(int index);

struct NaturalMakeupParams {
    float lipstick = 0.0f;      // 0..1
    int lipShade = 0;           // 0..7
    int lipFinish = 0;          // 0=丝绒哑光, 1=水光唇釉, 2=渐变咬唇
    float blusher = 0.0f;       // 0..1
    int blushStyle = 0;         // 0..3
    float contour = 0.0f;       // 0..1 立体修容与鼻影高光
    float eyeshadow = 0.0f;     // 0..1
    int eyeshadowShade = 0;     // 0..5
    float eyeliner = 0.0f;      // 0..1 精准上眼线
    int eyelinerColor = 0;      // 0=自然黑, 1=柔雾棕
    float aegyoSal = 0.0f;      // 0..1 立体卧蚕
    float contactLens = 0.0f;   // 0..1 自然美瞳
    int contactShade = 0;       // 0..3
    float brightEye = 0.0f;     // 0..1
    float whitenTeeth = 0.0f;   // 0..1
    float darkCircle = 0.0f;    // 0..1 under-eye concealer
    float nasolabial = 0.0f;    // 0..1 nasolabial fold softening
    float eyebrow = 0.0f;       // 0..1 natural eyebrow definition
    int browColor = 0;          // 0..3 眉色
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
