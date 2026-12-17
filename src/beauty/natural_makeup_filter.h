// ------------------------------------------------------------------
// natural_makeup_filter.h - Local FaceMesh UV patches + GLSL makeup composite.
// Material masks follow post-sculpt landmarks; the colour pass samples the
// original image, not a pre-coloured overlay, to retain light and fine detail.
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
constexpr int kBrowStyleCount = 4;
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
    float eyeshadow = 0.0f;     // 0..1 眼影晕染
    int eyeshadowShade = 0;     // 0..5
    float eyelashes = 0.0f;     // 0..1 上下睫毛
    float eyeliner = 0.0f;      // 0..1 独立加深上眼线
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
    int browStyle = 0;          // 0=自然毛流, 1=平眉, 2=弯眉, 3=剑眉
};

struct Frame;

class NaturalMakeupFilter {
public:
    bool Init(const std::string& name = "natural_makeup");
    void Shutdown();

    void SetImageSize(int width, int height);

    void ResetEyeMotion();
    void Update(const FaceLandmarks& lm, const TransformParams& xf, const NaturalMakeupParams& p,
                const Frame& input, const FaceLandmarks& raw, bool bypass);
    // Feed slot 1 before each video frame, including bypass / no face.
    void RenderMaterialInput();

    gpupixel::Filter* Raw() const { return filter_.get(); }
    std::shared_ptr<gpupixel::Filter> Shared() const { return filter_; }
    bool Ready() const { return filter_ != nullptr; }

private:
    struct Materials;
    std::shared_ptr<Materials> materials_;
    std::shared_ptr<gpupixel::Filter> filter_;
    int width_ = 1920;
    int height_ = 1080;
    bool wasActive_ = true;
};
