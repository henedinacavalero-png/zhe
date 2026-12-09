// ------------------------------------------------------------------
// person_segmenter.h - Dual-Engine Real-time AI Portrait Matting
//
// Supports two selectable local ONNX engines (zero internet):
//   - FastMediaPipe (0): MediaPipe Selfie Segmentation Landscape (256x144,
//     ~2.5 ms CPU) + motion-adaptive temporal EMA smoothing.
//   - RvmHairHd (1): Robust Video Matting MobileNetV3 (512x288 Guided Filter
//     output with 4-layer recurrent temporal states r1..r4) for razor-sharp
//     hair strands, thin glasses rims & zero flicker during motion.
// ------------------------------------------------------------------
#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "beauty/transform_filter.h"

enum class MatteEngine : int {
    FastMediaPipe = 0,
    RvmHairHd = 1,
};

struct PortraitMask {
    static constexpr int kDefaultWidth = 256;
    static constexpr int kDefaultHeight = 144;
    int width = 0;
    int height = 0;
    std::vector<uint8_t> rgba;  // width * height * 4 (R=G=B=alpha 0..255, A=255)
    bool valid = false;
    uint64_t seq = 0;

    // The model always sees the complete camera frame, so the published matte is
    // in RAW-frame space. fit* is the letterbox rect the model saw (uv) and
    // srcAspect the raw frame aspect; both are needed to warp it onto the canvas.
    bool rawSpace = false;
    float fitX0 = 0.0f, fitY0 = 0.0f, fitW = 1.0f, fitH = 1.0f;
    float srcAspect = 1.0f;
};

// Warps a raw-space matte onto the canvas with the CURRENT frame transform, so
// the matte tracks crop / scale / offset with no one-frame lag while dragging.
// Pixels outside the placed picture get alpha 0 (background shows through).
void WarpPortraitMaskToCanvas(const PortraitMask& raw, const TransformParams& xf, int outW,
                              int outH, PortraitMask& out);

class PersonSegmenter {
public:
    PersonSegmenter();
    ~PersonSegmenter();

    // Loads FastMediaPipe immediately and detects/lazy-loads RVM HD model on demand.
    bool Init(const std::string& modelDir, std::string& err);
    void Shutdown();
    bool Ready() const;

    // Checks whether models/rvm_mobilenetv3_fp32.onnx is installed on disk.
    bool HasRvmModel() const;

    // Switches between FastMediaPipe (0) and RvmHairHd (1) seamlessly on worker.
    void SetEngine(MatteEngine engine);
    MatteEngine Engine() const;

    // Recent smoothed inference duration in milliseconds (for UI telemetry).
    float RecentMs() const;

    // Resets temporal EMA & RVM recurrent states (camera switch / mode change).
    void ResetTemporal();

    // Downscales one BGRA frame with TransformFilter UV parity and wakes worker.
    void Submit(const uint8_t* bgra, int width, int height, int stride, uint64_t seq,
                const TransformParams& xf);

    // Non-blocking latest smoothed matte.
    PortraitMask Latest() const;

    // Bounded wait for matte >= targetSeq.
    PortraitMask WaitLatest(uint64_t targetSeq, int maxWaitMs) const;

    // Blocks until any pending submission is processed (for deterministic tests).
    void WaitIdle();

    struct Stats {
        int frames = 0;
        double avgMs = 0.0;
        double p95Ms = 0.0;
        double maxMs = 0.0;
        double avgFgRatio = 0.0;
    };
    Stats TakeStats();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
