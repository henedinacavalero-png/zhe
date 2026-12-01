// ------------------------------------------------------------------
// beauty_engine.h - GPUPixel pipeline wrapper
//
// camera frame (BGRA) -> BGRA->RGBA scratch (+ruddy)
//                     -> SourceImage -> BeautyFace -> Brightness
//                     -> SinkRawData (RGBA readback)
//
// NOTE: SourceRawData crashes inside GPUPixel 1.3.x on Windows
// (Filter::DoRender hits a null filter_program_), so the per-frame
// SourceImage path is used instead; the framebuffer factory pools
// framebuffers per size, so this does not leak GPU memory.
// ------------------------------------------------------------------
#pragma once

#include <memory>
#include <string>
#include <vector>

#include "beauty/color_effect_filter.h"
#include "frame.h"
#include "face/face_tracker.h"

namespace gpupixel {
class SourceRawData;
class SinkRawData;
class BeautyFaceFilter;
class BrightnessFilter;
class FaceReshapeFilter;
class LipstickFilter;
class BlusherFilter;
}  // namespace gpupixel

// Four everyday lipstick shades, kept in code so the lip mask stays pure maths.
struct LipColor {
    float r, g, b;
};
LipColor LipstickColor(int index);  // 0 豆沙 / 1 珊瑚 / 2 橘粉 / 3 正红

struct BeautyParams {
    // Defaults are all zero on purpose: a fresh install must look exactly like
    // the camera sees it ("原画"). The presets apply values in one click.
    float smooth = 0.0f;      // 磨皮 0..10 (non-linear curve, see beauty_engine.cc)
    float white = 0.0f;       // 美白 0..10
    float brightness = 0.0f;  // 亮度 -1..1 (additive, after beauty)
    bool mirror = false;      // 水平镜像
    float sharpen = 0.0f;     // 锐化补偿 0..10, only takes effect while smooth > 0
    float ruddy = 0.0f;       // 红润 0..10: warms skin only, neutrals untouched

    // Face-driven parameters. Kept in the struct so config.json and the UI can
    // round-trip them; the effects themselves are not wired to the GPU yet.
    float slimFace = 0.0f;    // 瘦脸
    float bigEye = 0.0f;      // 大眼
    float chin = 0.0f;        // 下巴
    float noseSlim = 0.0f;    // 瘦鼻
    float lipstick = 0.0f;    // 口红
    int lipstickColor = 0;    // 色号 0..3
    float blusher = 0.0f;     // 腮红
    float brightEye = 0.0f;   // 亮眼

    // Colour / light / LUT pass (ColorEffectFilter). Geometry-free on purpose.
    float shadowLift = 0.0f;     // 阴影补光 0..10
    float highlightRoll = 0.0f;  // 高光抑制 0..10 (压制白板/顶灯反光)
    float faceLight = 0.0f;      // 虚拟补光灯 0..10 (中心椭圆人像补光)
    float softGlow = 0.0f;       // 柔光美肤 0..10
    float contrast = 0.0f;       // 对比度 -5..5
    float vibrance = 0.0f;       // 自然饱和度 -5..5
    float warmth = 0.0f;         // 色温 -5..5 (负数去黄)
    float tint = 0.0f;           // 色调 -5..5 (正数去绿偏粉)
    int toneStyle = 0;           // 0..9 内置人像风格 (见 ToneStyleNameZh)
    float toneStrength = 0.0f;   // 内置风格强度 0..10
    std::string lutPath;         // 可选自定义 .cube 3D LUT 路径
    float lutStrength = 0.0f;    // .cube LUT 强度 0..10

    // "Hold to compare": zero the look parameters for this frame but keep
    // running through the same pipeline, so there is no re-link / stall.
    bool bypass = false;

    // Geometry (crop / mirror / flip / 180) applied in the same copy pass that
    // converts BGRA to RGBA for the GPU pipeline.
    OutputTransform xf;
};

class BeautyEngine {
public:
    BeautyEngine() = default;
    ~BeautyEngine();

    bool Init(const std::string& resourceRoot);
    void Shutdown();

    // Processes one frame; result is available via Output() until the next call.
    bool Process(Frame& in, const BeautyParams& params);

    // Landmarks from FaceTracker; an invalid snapshot switches the face effects off.
    void SetLandmarks(const FaceLandmarks& lm) { landmarks_ = lm; }

    const uint8_t* Output() const { return outputBuffer_; }
    int OutputWidth() const { return outputWidth_; }
    int OutputHeight() const { return outputHeight_; }

    const std::string& LastError() const { return lastError_; }
    bool HasFaceFilters() const { return reshape_ != nullptr; }

    // Exposed for the UI / tests so the displayed value matches the shader.
    static float MapSmooth(float sliderValue);   // 0..10 -> blurAlpha 0..1
    static float MapSharpen(float sliderValue);  // 0..10 -> sharpen 0..1
    static float MapWhite(float sliderValue);    // 0..10 -> whiten 0..0.5
    static float MapRuddy(float sliderValue);    // 0..10 -> 0..1 warm strength
    static float MapFace(float sliderValue);     // 0..10 -> 0..1 for face effects

private:
    std::shared_ptr<gpupixel::SinkRawData> sink_;
    std::shared_ptr<gpupixel::BeautyFaceFilter> beauty_;
    std::shared_ptr<gpupixel::BrightnessFilter> brightness_;
    ColorEffectFilter color_;   // portrait light / colour pass
    bool brightnessActive_ = true;  // false when the colour pass owns the trim
    std::shared_ptr<gpupixel::FaceReshapeFilter> reshape_;
    std::shared_ptr<gpupixel::LipstickFilter> lipstick_;
    std::shared_ptr<gpupixel::BlusherFilter> blusher_;

    std::vector<uint8_t> rgbaScratch_;

    const uint8_t* outputBuffer_ = nullptr;
    int outputWidth_ = 0;
    int outputHeight_ = 0;

    FaceLandmarks landmarks_;
    bool inited_ = false;
    std::string lastError_;
};
