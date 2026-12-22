// ------------------------------------------------------------------
// face_warp_filter.h - GPU 16-bit Dense Displacement Field Face Sculpting Engine
//
// Architecture:
//   - CPU synthesizes a 256x144 backward displacement field from the current
//     smoothed 468-point mesh. Face-oval and eyelid constraints, plus local
//     kernels for detail controls, run in bounded regions of the grid.
//   - Encodes (dx, dy) into a standard GL_RGBA8 texture at 16-bit precision
//     (1/65535 UV, linear-interpolation exact across byte carries, zero float
//     texture extensions required -> 100% compatible with legacy iGPUs & GLSL 1.20).
//   - Fragment shader executes O(1) constant work (1 displacement fetch + 1 image
//     fetch) regardless of how many sculpt sliders are active.
//   - Outputs warped screen-space 468 landmarks so downstream Makeup & Stickers
//     stay locked onto sculpted eyes, lips, nose, brows, and jawline.
// ------------------------------------------------------------------
#pragma once

#include <cmath>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "beauty/transform_filter.h"
#include "face/face_tracker.h"

namespace gpupixel {
class Filter;
class SourceImage;
}  // namespace gpupixel

struct FaceWarpParams {
    // 1) 比例 (Proportion)
    float headShrink = 0.0f;    // 头包脸 0..1
    float crownHeight = 0.0f;   // 高颅顶 -1..1
    float crownWidth = 0.0f;    // 宽颅顶 -1..1
    float crownWidthL = 0.0f;   // 宽颅顶-左 -1..1
    float crownWidthR = 0.0f;   // 宽颅顶-右 -1..1
    float midFace = 0.0f;       // 中庭 -1..1
    float philtrum = 0.0f;      // 人中 -1..1
    float lowerFace = 0.0f;     // 下庭 -1..1

    // 2) 脸型 (Face Shape)
    float slimFace = 0.0f;      // 瘦脸 0..1
    float smallFace = 0.0f;     // 小脸 0..1（收脸宽、提下半脸、缩短下巴）
    float carveFace = 0.0f;     // 削脸 0..1（修下颌角）
    float vFace = 0.0f;         // V脸 0..1
    float narrowFace = 0.0f;    // 窄脸 0..1
    float cheekbone = 0.0f;     // 瘦颧骨 -1..1
    float cheekboneL = 0.0f;    // 瘦颧骨-左 -1..1
    float cheekboneR = 0.0f;    // 瘦颧骨-右 -1..1
    float jawbone = 0.0f;       // 瘦下颌骨 -1..1
    float jawboneL = 0.0f;      // 瘦下颌骨-左 -1..1
    float jawboneR = 0.0f;      // 瘦下颌骨-右 -1..1
    float chin = 0.0f;          // 下巴 -1..1 (-短 / +长)
    float forehead = 0.0f;      // 发际线 -1..1 (-低 / +高)

    // 3) 眼睛 (Eyes)
    float bigEye = 0.0f;        // 大眼 0..1
    float bigEyeL = 0.0f;       // 大眼-左 -1..1
    float bigEyeR = 0.0f;       // 大眼-右 -1..1
    float eyeHeight = 0.0f;     // 眼高 -1..1
    float eyeWidth = 0.0f;      // 眼宽 -1..1
    float eyeDist = 0.0f;       // 眼距 -1..1
    float eyePosY = 0.0f;       // 眼位 -1..1
    float innerCorner = 0.0f;   // 内眼角 -1..1
    float innerCornerL = 0.0f;  // 内眼角-左 -1..1
    float innerCornerR = 0.0f;  // 内眼角-右 -1..1
    float outerCorner = 0.0f;   // 外眼角 -1..1
    float outerCornerL = 0.0f;  // 外眼角-左 -1..1
    float outerCornerR = 0.0f;  // 外眼角-右 -1..1
    float eyeTilt = 0.0f;       // 眼倾斜 -1..1
    float lowerLid = 0.0f;      // 眼睑下至 -1..1
    float lowerLidL = 0.0f;     // 眼睑下至-左 -1..1
    float lowerLidR = 0.0f;     // 眼睑下至-右 -1..1

    // 4) 鼻子 (Nose)
    float noseSlim = 0.0f;      // 瘦鼻 0..1
    float noseWing = 0.0f;      // 瘦鼻翼 -1..1
    float noseWingL = 0.0f;     // 瘦鼻翼-左 -1..1
    float noseWingR = 0.0f;     // 瘦鼻翼-右 -1..1
    float noseBridge = 0.0f;    // 窄鼻梁 -1..1
    float noseTip = 0.0f;       // 鼻尖 -1..1
    float noseShiftX = 0.0f;    // 正鼻 -1..1
    float nosePosY = 0.0f;      // 鼻位 -1..1

    // 5) 嘴巴 (Mouth)
    float mouthSize = 0.0f;     // 嘴巴大小 -1..1
    float lipPlump = 0.0f;      // 丰唇 -1..1
    float lipPlumpUpper = 0.0f; // 丰唇-上唇 -1..1
    float lipPlumpLower = 0.0f; // 丰唇-下唇 -1..1
    float smile = 0.0f;         // 微笑唇 0..1
    float mouthTilt = 0.0f;     // 嘴倾斜 -1..1
    float mouthShiftX = 0.0f;   // 嘴平移 -1..1
    float mouthPosY = 0.0f;     // 嘴位 -1..1

    // 6) 眉毛 (Eyebrows)
    float browThick = 0.0f;     // 眉粗 -1..1
    float browLength = 0.0f;    // 眉长 -1..1
    float browLengthL = 0.0f;   // 眉长-左 -1..1
    float browLengthR = 0.0f;   // 眉长-右 -1..1
    float browDist = 0.0f;      // 眉距 -1..1
    float browTilt = 0.0f;      // 眉倾斜 -1..1
    float browPosY = 0.0f;      // 眉位 -1..1
    float browArch = 0.0f;      // 眉峰 -1..1
    float browArchL = 0.0f;     // 眉峰-左 -1..1
    float browArchR = 0.0f;     // 眉峰-右 -1..1

    // 7) 保护开关
    bool glassesProtect = false;  // 戴眼镜防镜框畸变保护

    bool AnyActive() const {
        const float* vals[] = {
            &headShrink,  &crownHeight,  &crownWidth,   &crownWidthL,  &crownWidthR,
            &midFace,     &philtrum,     &lowerFace,    &slimFace,     &vFace,
            &narrowFace,  &cheekbone,    &cheekboneL,   &cheekboneR,   &jawbone,
            &jawboneL,    &jawboneR,     &chin,         &forehead,     &bigEye,
            &bigEyeL,     &bigEyeR,      &eyeHeight,    &eyeWidth,     &eyeDist,
            &eyePosY,     &innerCorner,  &innerCornerL, &innerCornerR, &outerCorner,
            &outerCornerL,&outerCornerR, &eyeTilt,      &lowerLid,     &lowerLidL,
            &lowerLidR,   &noseSlim,     &noseWing,     &noseWingL,    &noseWingR,
            &noseBridge,  &noseTip,      &noseShiftX,   &nosePosY,     &mouthSize,
            &lipPlump,    &lipPlumpUpper,&lipPlumpLower,&smile,        &mouthTilt,
            &mouthShiftX, &mouthPosY,    &browThick,    &browLength,   &browLengthL,
            &browLengthR, &browDist,     &browTilt,     &browPosY,     &browArch,
            &browArchL,   &browArchR,   &smallFace,    &carveFace,
        };
        for (const float* v : vals) {
            if (std::fabs(*v) > 0.002f) return true;
        }
        return false;
    }
};

class FaceWarpFilter {
public:
    FaceWarpFilter() = default;
    ~FaceWarpFilter() { Shutdown(); }

    bool Init(const std::string& name = "FaceWarpFilter");
    void Shutdown();

    bool Ready() const { return filter_ != nullptr; }
    bool IsActive() const { return activeNow_; }
    std::shared_ptr<gpupixel::Filter> Shared() const { return filter_; }

    void SetImageSize(int width, int height);
    void Update(const FaceLandmarks& lm, const TransformParams& xf, const FaceWarpParams& p);

    // Must be called once per frame right before primary source Render() so the
    // displacement field input slot (slot 1) has a valid bound framebuffer.
    void RenderDispInput();
    void BindDispInputOnGlThread();

    // Post-transform + post-warp 468 landmarks (ready for downstream Makeup & Stickers
    // with identity TransformParams{}).
    const FaceLandmarks& WarpedScreenLandmarks() const { return warpedScreenLm_; }
    // Largest pixel shift in the last uploaded field (0 when inactive).
    float MaxShiftPx() const { return activeNow_ ? maxShiftPx_ : 0.0f; }

private:
    // 256x144 16-bit dense displacement grid (2.56x denser than 160x90 for silky
    // sub-pixel eye, nose-wing, lip and glasses-frame contours; O(1) on GPU).
    static constexpr int kGridW = 256;
    static constexpr int kGridH = 144;
    static constexpr float kMaxDisp = 0.12f;

    std::shared_ptr<gpupixel::Filter> filter_;
    std::shared_ptr<gpupixel::SourceImage> dummyDispSource_;
    std::shared_ptr<gpupixel::SourceImage> dispSource_;

    std::vector<float> dispX_;
    std::vector<float> dispY_;
    std::vector<uint8_t> dispRgba_;
    std::vector<float> scratch_;  // reusable spatial smoothing buffer, never frame history

    FaceLandmarks warpedScreenLm_;
    int width_ = 1920;
    int height_ = 1080;
    bool activeNow_ = false;
    bool wasActive_ = false;
    float maxShiftPx_ = 0.0f;
};
