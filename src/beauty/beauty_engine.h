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

#include "beauty/animated_fx_filter.h"
#include "beauty/chroma_key_filter.h"
#include "beauty/color_effect_filter.h"
#include "beauty/face_warp_filter.h"
#include "beauty/freq_skin_filter.h"
#include "beauty/natural_makeup_filter.h"
#include "beauty/overlay_filter.h"
#include "beauty/transform_filter.h"
#include "frame.h"
#include "face/face_tracker.h"

namespace gpupixel {
class Filter;
class GPUPixelFramebuffer;
class Source;
class SourceImage;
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
    float smooth = 0.0f;      // 磨皮 0..10 (Frequency Separation low-freq smooth)
    float skinTexture = 6.0f; // 质感保留 0..10 (Frequency Separation high-freq texture retention)
    float white = 0.0f;       // 美白 0..10
    float brightness = 0.0f;  // 亮度 -1..1 (additive, after beauty)
    bool mirror = false;      // 水平镜像
    float sharpen = 0.0f;     // 锐化补偿 0..10, only takes effect while smooth > 0
    float ruddy = 0.0f;       // 红润 0..10: warms skin only, neutrals untouched

    // Face-driven parameters. Makeup / skin-detail (darkCircle / nasolabial /
    // lipstick / blusher / eyebrow / brightEye / whitenTeeth) is wired to
    // NaturalMakeupFilter; restrained reshape (slimFace / bigEye / chin /
    // noseSlim / smile / forehead) is wired to FaceWarpFilter (default 0).
    float slimFace = 0.0f;    // 瘦脸 0..10
    float bigEye = 0.0f;      // 大眼 0..10
    float chin = 0.0f;        // 下巴 -5..+5 (- 短 / + 长)
    float noseSlim = 0.0f;    // 瘦鼻 0..10
    float smile = 0.0f;       // 微笑嘴角 0..10
    float forehead = 0.0f;    // 额头 / 发际线 -5..+5 (- 低 / + 高)
    FaceWarpParams sculpt;    // v5.0 YY 7大分区精细五官整形（比例/脸型/眼睛/鼻子/嘴巴/眉毛/保护）
    float darkCircle = 0.0f;  // 祛黑眼圈 0..10
    float nasolabial = 0.0f;  // 淡化法令纹 0..10
    float eyebrow = 0.0f;     // 自然画眉 0..10
    int browStyle = 0;        // 毛流 / 平眉 / 弯眉 / 剑眉
    int browColor = 0;        // 眉色 0..3 (见 GetBrowColor)
    float lipstick = 0.0f;    // 口红 0..10
    int lipstickColor = 0;    // 色号 0..7 (见 GetLipShade)
    int lipFinish = 0;        // 质感 0=丝绒哑光 / 1=水光唇釉 / 2=渐变咬唇
    float blusher = 0.0f;     // 腮红 0..10
    int blusherStyle = 0;     // 腮红风格 0..3 (见 BlushStyleNameZh)
    float contour = 0.0f;     // 立体修容与鼻影高光 0..10
    float eyeMakeup = 0.0f;   // 一体眼妆强度 0..10（眼影、眼线、睫毛按风格同步递进）
    int eyeStyle = 0;         // 眼妆风格 0..5 (见 GetEyeStyle)
    float aegyoSal = 0.0f;    // 立体卧蚕 0..10
    float contactLens = 0.0f; // 自然美瞳 0..10
    int contactShade = 0;     // 瞳色 0..3 (见 GetContactShade)
    float brightEye = 0.0f;   // 亮眼 0..10
    float whitenTeeth = 0.0f; // 亮牙 0..10

    // Colour / light / LUT pass (ColorEffectFilter). Geometry-free on purpose.
    bool autoColorAlign = false; // 智能白平衡与背光提亮（可选 GPU 校准，默认关闭保持原机画质）
    float shadowLift = 0.0f;     // 阴影补光 0..10
    float highlightRoll = 0.0f;  // 高光抑制 0..10 (压制白板/顶灯反光)
    float faceLight = 0.0f;      // 虚拟补光灯 0..10 (中心椭圆人像补光)
    float softGlow = 0.0f;       // 柔光美肤 0..10
    float contrast = 0.0f;       // 对比度 -5..5
    float vibrance = 0.0f;       // 自然饱和度 -5..5
    float warmth = 0.0f;         // 色温 -5..5 (负数去黄)
    float tint = 0.0f;           // 色调 -5..5 (正数去绿偏粉)
    int toneStyle = 0;           // 0..10 内置人像风格 (见 ToneStyleNameZh)
    float toneStrength = 0.0f;   // 内置风格强度 0..10
    std::string lutPath;         // 可选自定义 .cube 3D LUT 路径
    float lutStrength = 0.0f;    // .cube LUT 强度 0..10

    // Framing / geometry transform pass (TransformFilter).
    float zoom = 1.0f;           // 数字变焦 1.0..2.0
    float panX = 0.0f;           // 水平移位 -1..1
    float panY = 0.0f;           // 垂直移位 -1..1
    bool flipV = false;          // 垂直翻转
    int rotation = 0;            // 0=0° / 1=90° / 2=180° / 3=270°
    bool crop43 = false;           // 真 4:3 无黑边课堂画幅 (e.g. 1440x1080)
    bool crop43AutoCenter = false; // 4:3 时 AI 人脸自动居中跟随（默认关闭）
    float crop43Pan = 0.0f;        // 4:3 水平取景微调 -1..+1 (0=居中)

    // Free crop + canvas placement (v5.5, replaces the removed 9:16 portrait).
    // crop*: normalised source margins, each 0..0.45, cropL+cropR <= 0.85 and
    //        cropT+cropB <= 0.85. All zero = show the whole frame.
    // canvas*: where the cropped picture sits on the output canvas.
    float cropL = 0.0f;
    float cropR = 0.0f;
    float cropT = 0.0f;
    float cropB = 0.0f;
    float canvasScale = 1.0f;    // 0.15 .. 2.0
    float canvasOffX = 0.0f;     // -1 .. 1 (normalised, 0 = centred)
    float canvasOffY = 0.0f;     // -1 .. 1

    // Legacy 9:16 fields: parsed from old configs/presets but no longer applied.
    bool portrait916 = false;
    bool portraitNative = true;

    // Pure GPU Ambient Animations & Face Stickers.
    int videoFxStyle = 0;        // retired (kept for config compatibility, always 0)
    float videoFxStrength = 8.0f;
    int animStyle = 0;           // 0=无, 1..6 见 AnimStyleNameZh
    float animStrength = 6.0f;   // 动画强度 0..10
    float animSpeed = 5.0f;      // 动画速度 0..10
    bool exprSmile = false;      // 微笑触发爱心
    bool exprMouth = false;      // 张嘴触发星光礼花
    bool exprWink = false;       // 眨眼触发眼角星芒
    bool exprBrow = false;       // 挑眉触发头顶星环
    std::string stickerPath;     // 面部跟随透明 PNG 贴纸路径
    bool stickerLegacyPlacement = false; // 已经手调过的旧贴纸沿用原坐标
    float stickerScale = 1.0f;   // 贴纸缩放 0.4..2.2
    float stickerOffsetY = 0.0f; // 贴纸纵向偏移 -0.5..+0.5

    // Session-only layer eye-mute toggles (Left-Top Layer Tree: hide without losing sliders).
    bool muteSkin = false;
    bool muteWarp = false;
    bool muteMakeup = false;
    bool muteFilter = false;
    bool muteChroma = false;
    bool muteExpr = false;
    bool muteAnim = false;
    bool muteOverlay = false;

    // PNG frame / glow mask / logo overlay pass (OverlayFilter).
    std::string overlayPath;     // 可选透明 PNG / JPG 贴图路径
    int overlayMode = 0;         // 0 全屏遮罩 / 1 左上 / 2 右上 / 3 左下 / 4 右下
    int overlayBlend = 0;        // 0 正常透明 / 1 滤色光效
    float overlayOpacity = 0.0f; // 不透明度 0..10
    float overlayScale = 0.18f;  // 角标宽度占比 0.05..0.60
    float overlayMargin = 0.03f; // 角标边距 0..0.12

    // Smart Matting pass (ChromaKeyFilter): AI Portrait Matting + Green/Blue Screen.
    bool chromaEnabled = false;
    int chromaKeyMode = 0;           // 0 = AI 前景抠图（无绿幕）, 1 = 绿/蓝幕抠图
    float chromaKeyR = 0.13f;        // 0..1 幕布背景色（默认标准绿幕）
    float chromaKeyG = 0.70f;
    float chromaKeyB = 0.30f;
    bool chromaProtectPerson = true;  // 绿/蓝幕：用轻量分割保护人物内部
    float chromaKeySimilarity = 4.0f;
    float chromaKeySmoothness = 2.5f;
    float chromaKeySpill = 5.0f;
    float chromaSimilarity = 4.0f;   // AI 前景阈值（保留旧键名） 0..10
    float chromaSmoothness = 2.5f;   // 边缘平滑 / 羽化 0..10
    float chromaSpill = 5.0f;        // 去绿边 / 边缘去白边 0..10
    float chromaBgBlur = 6.0f;       // 背景虚化强度 0..10（背景虚化模式）
    int chromaBgMode = 0;            // 0 纯色背景 / 1 图片背景 / 2 背景虚化
    int chromaSolidIndex = 4;        // 0..4 纯色预设（默认暗灰演播，贴合无绿幕前景抠图）
    std::string chromaBgPath;        // 可选自定义背景图路径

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

    // Wait for the current frame's retouch map only in the offline renderer.
    void SetFluentMode(bool enabled) { portraitDetail_.SetFluentMode(enabled); }
    void SetOfflinePortrait(bool enabled) { portraitDetail_.SetOffline(enabled); }

    // Diagnostic toggle: dynamic inactive-pass bypass + direct FBO readback (default ON).
    // Turning it off forces the full static 8-filter + SinkRawData chain for bit-exact A/B tests.
    void SetDynamicBypassEnabled(bool enabled) { dynamicBypass_ = enabled; }
    bool DynamicBypassEnabled() const { return dynamicBypass_; }
    int LastActivePassCount() const { return lastActivePassCount_; }
    bool LastBackgroundOnly() const { return lastBackgroundOnly_; }

    // Final output orientation, independent of presets, framing and bypass.
    // Set on the processing thread; takes effect on the next Process().
    void SetPortraitOutput(bool enabled) { portraitOutput_ = enabled; }

    // Copy a packed, top-down RGBA image into a distinct height-by-width buffer.
    // Shared by the final output stage and the pixel/performance probe.
    static void RotateRgba90Ccw(const uint8_t* src, int width, int height, uint8_t* dst);

    // Landmarks from FaceTracker; an invalid snapshot switches the face effects off.
    void SetLandmarks(const FaceLandmarks& lm) { landmarks_ = lm; }
    // Landmarks after the last sculpt, in output coordinates; input landmarks
    // when no sculpt control is active.
    const FaceLandmarks& SculptedLandmarks() const {
        return warp_.IsActive() ? warp_.WarpedScreenLandmarks() : landmarks_;
    }
    float SculptShiftPx() const { return warp_.MaxShiftPx(); }

    // Fixed green/blue screen edge treatment (0..1), picked on real footage.
    static constexpr float kScreenEdgeSmoothness = 0.6f;
    static constexpr float kScreenEdgeSpill = 0.7f;
    static TransformParams Framing(const BeautyParams& params);
    // Actual 4:3 window used by the last frame, before output rotation.
    int Crop43Origin() const { return lastCrop43X0_; }
    // Full portrait matte or optional protection for chroma key.
    void ResetChromaHistory() { chroma_.ResetHistory(); }
    void SetPortraitMask(const PortraitMask& mask) { portraitMask_ = mask; }

    struct FrameLightDiag {
        bool valid = false;
        bool tooDark = false;
        bool strongBlueCast = false;
    };
    FrameLightDiag LightDiag() const { return lightDiag_; }

    // Resets the temporal EMA state of auto WB + backlight WDR alignment
    // (call when attaching or switching cameras so it converges immediately).
    void ResetAutoColorAlign() {
        portraitDetail_.Reset();
        makeup_.ResetEyeMotion();
        autoWbR_ = 1.0f;
        autoWbG_ = 1.0f;
        autoWbB_ = 1.0f;
        autoExp_ = 1.0f;
        autoWdr_ = 0.0f;
        autoAlignFrames_ = 0;
        sceneLight_ = -1.0f;
        lightDiag_ = FrameLightDiag{};
        lightDiagTick_ = 0;
    }

    // Live 468-pt micro-expression status for UI trigger lights.
    ExpressionLiveState LiveExpressions() const { return animFx_.LiveExpressions(); }

    const uint8_t* Output() const { return outputBuffer_; }
    int OutputWidth() const { return outputWidth_; }
    int OutputHeight() const { return outputHeight_; }

    const std::string& LastError() const { return lastError_; }
    bool HasFaceFilters() const {
        return warp_.Ready() || makeup_.Ready() || reshape_ != nullptr || (inited_ && !triedWarp_);
    }

    // Exposed for the UI / tests so the displayed value matches the shader.
    static float MapSmooth(float sliderValue);   // 0..10 -> blurAlpha 0..1
    static float MapSharpen(float sliderValue);  // 0..10 -> sharpen 0..1
    static float MapWhite(float sliderValue);    // 0..10 -> whiten 0..0.5
    static float MapRuddy(float sliderValue);    // 0..10 -> 0..1 warm strength
    static float MapFace(float sliderValue);     // 0..10 -> 0..1 for face effects

private:
    bool ProcessFrame(Frame& in, const BeautyParams& params, bool requireMatte);
    bool FinishOutput(const uint8_t* out, int rawW, int rawH, const BeautyParams& params,
                      const TransformParams& tp, const FaceLandmarks& downstreamLm);
    void EnsureTransform();
    void EnsureChroma();
    void EnsureWarp();
    void EnsureFreqSkin();
    void EnsureMakeup();
    void EnsureColor();
    void EnsureAnimFx();
    void EnsureOverlay();
    bool EnsureSink();

    std::shared_ptr<gpupixel::SinkRawData> sink_;
    std::shared_ptr<gpupixel::BeautyFaceFilter> beauty_;
    std::shared_ptr<gpupixel::BrightnessFilter> brightness_;
    TransformFilter transform_;       // front framing pass (zoom/pan/mirror/flip/rot/4:3)
    ChromaKeyFilter chroma_;          // YCbCr green/blue screen key + background replacement
    FaceWarpFilter warp_;             // restrained local reshape (slim/eye/nose/chin)
    FreqSkinFilter freqSkin_;         // single-pass GPU Frequency Separation skin retouching
    NaturalMakeupFilter makeup_;      // face-local UV makeup and detail pass
    ColorEffectFilter color_;         // portrait light / colour / 3D LUT pass
    AnimatedFxFilter animFx_;         // GPU ambient animations / expression bursts / face stickers
    OverlayFilter overlay_;           // tail PNG frame / glow mask / logo pass
    double animClockStartMs_ = 0.0;
    double animLastTickMs_ = 0.0;
    bool brightnessActive_ = true;  // false when the colour pass owns the trim
    bool freqSkinActive_ = false;   // true when FreqSkinFilter replaces GPUPixel BeautyFaceFilter
    PortraitDetail portraitDetail_;
    std::shared_ptr<gpupixel::FaceReshapeFilter> reshape_;
    std::shared_ptr<gpupixel::LipstickFilter> lipstick_;
    std::shared_ptr<gpupixel::BlusherFilter> blusher_;

    std::vector<uint8_t> rgbaScratch_;
    std::vector<uint8_t> readbackScratch_;
    std::vector<uint8_t> crop43Scratch_;
    std::shared_ptr<gpupixel::Source> inputSrc_[2];
    std::shared_ptr<gpupixel::GPUPixelFramebuffer> chainFb_[2];
    int chainFbW_ = 0;
    int chainFbH_ = 0;
    int inputW_ = 0;
    int inputH_ = 0;
    int inputSlot_ = 0;
    const void* linkedSrc_ = nullptr;
    bool linkedDirectReadback_ = false;
    std::vector<gpupixel::Filter*> linkedChain_;
    bool dynamicBypass_ = true;
    bool chromaWasActive_ = false;
    bool glTouched_ = false;
    bool triedTransform_ = false;
    bool triedChroma_ = false;
    bool triedWarp_ = false;
    bool triedFreqSkin_ = false;
    bool triedMakeup_ = false;
    bool triedColor_ = false;
    bool triedAnimFx_ = false;
    bool triedOverlay_ = false;
    int lastActivePassCount_ = 0;
    bool lastBackgroundOnly_ = false;
    float crop43SmoothX_ = 0.5f;
    bool crop43TrackInit_ = false;
    int lastCrop43X0_ = 0;
    bool portraitOutput_ = false;
    std::vector<uint8_t> portraitScratch_;

    const uint8_t* outputBuffer_ = nullptr;
    int outputWidth_ = 0;
    int outputHeight_ = 0;

    FaceLandmarks landmarks_;
    PortraitMask portraitMask_;
    float autoWbR_ = 1.0f;
    float autoWbG_ = 1.0f;
    float autoWbB_ = 1.0f;
    float autoExp_ = 1.0f;
    float autoWdr_ = 0.0f;
    int autoAlignFrames_ = 0;
    float sceneLight_ = -1.0f;
    FrameLightDiag lightDiag_{};
    int lightDiagTick_ = 0;
    bool inited_ = false;
    std::string lastError_;
};
