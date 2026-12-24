// ------------------------------------------------------------------
// person_segmenter.h - Dual-Engine Real-time AI Portrait Matting
//
// Supports two selectable local ONNX engines (zero internet):
//   - FastMediaPipe (0): MediaPipe Selfie Segmentation Landscape (256x144,
//     ~2.5 ms CPU) + motion-adaptive temporal EMA smoothing.
//   - RvmHairHd (1): Robust Video Matting MobileNetV3 (448x252 Guided Filter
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
    FastMediaPipe = 0,  // 256x144 MediaPipe (~2.5ms high-end / ~6-9ms home PC)
    RvmHairHd = 1,      // 448x252 RVM HD Hair (~14ms high-end / ~45-70ms home PC)
    RvmBalanced = 2,    // 320x180 RVM Balanced (~7ms high-end / ~20-32ms home PC)
};

struct PortraitMask {
    static constexpr int kDefaultWidth = 256;
    static constexpr int kDefaultHeight = 144;
    int width = 0;
    int height = 0;
    std::vector<uint8_t> rgba;  // width * height * 4 (R=G=B=alpha 0..255, A=255)
    bool valid = false;
    uint64_t seq = 0;         // original input frame; NEVER increment for canvas rewarps
    double sourceMs = 0;      // steady_clock milliseconds at capture (or submission)
    uint64_t generation = 0;  // source / mode / model epoch
    MatteEngine engine = MatteEngine::FastMediaPipe;
    uint64_t uploadSeq = 0;   // optional independent texture revision set by the renderer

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

// Full-frame HD can stay on its native grid, including a lossless horizontal mirror.
bool CanUseNativePortraitMask(const PortraitMask& raw, const TransformParams& xf);
// Pass a moved snapshot to reuse its pixels. Other cases warp to 512 x outH.
// The caller owns the texture upload revision (uploadSeq).
void PreparePortraitMaskForRender(PortraitMask raw, const TransformParams& xf, int outH,
                                  PortraitMask& out);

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
    // Queue a load only. Never submit camera pixels or publish a dummy result.
    bool PreloadRvm(); // true once the session is available for a live switch

    // Switches between FastMediaPipe (0), RvmHairHd (1), and RvmBalanced (2) seamlessly.
    void SetEngine(MatteEngine engine);
    // Non-blocking live selection: keep producing Fast masks until RVM is loaded.
    MatteEngine LiveTarget(MatteEngine desired);
    MatteEngine Engine() const;

    // Non-blocking worker state check (lets live loop avoid redundant CPU downscales while busy).
    bool IsBusy() const;

    // Recent smoothed inference duration in milliseconds (for UI telemetry & auto tiering).
    float RecentMs() const;

    // Actual failed loads/runs in the current generation, not frames skipped
    // during backoff. Success, ResetTemporal and engine changes clear the count.
    int ConsecutiveFailures() const;

    // Invalidate published and in-flight work immediately on camera/mode changes.
    // The worker resets EMA & recurrent states before the next inference.
    void ResetTemporal();

    // Releases heavy models (RVM) and temporary scratch buffers when matting is
    // turned off or switched to FastMediaPipe. Safe to call repeatedly; models
    // lazy-reload automatically on next use.
    void ReleaseHeavyResources();

    // sourceMs is the capture callback's steady_clock time in milliseconds (0 = now).
    // True only if enqueued; backoff drops submissions without waiting or scaling.
    bool Submit(const uint8_t* bgra, int width, int height, int stride, uint64_t seq,
                const TransformParams& xf, double sourceMs = 0);

    // Non-blocking snapshots. Use LatestFresh for live asynchronous protection;
    // Latest does not expire so offline callers can inspect a completed inference.
    PortraitMask Latest() const;
    PortraitMask LatestFresh(int maxAgeMs) const;

    // Wait up to maxWaitMs for targetSeq, then return only a fresh result if
    // maxAgeMs > 0. A reused result always retains its actual seq/sourceMs.
    PortraitMask WaitLatest(uint64_t targetSeq, int maxWaitMs, int maxAgeMs = 0) const;

    // Blocks until any pending submission is processed (for deterministic tests).
    void WaitIdle();
    // Offline --matte-probe only. Never configured by a live camera or preset.
    void SetProbeMinimumMs(int ms);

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
