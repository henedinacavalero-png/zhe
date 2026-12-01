// ------------------------------------------------------------------
// person_segmenter.h - Real-time AI Portrait Matting (No Green Screen)
//
// Runs MediaPipe Selfie Segmentation Landscape (256x144, Apache-2.0, ~2.1 ms
// on CPU via delay-loaded ONNX Runtime) on its own worker thread:
//   - Submit() downscales & mirrors/zooms the live BGRA frame directly into
//     a 256x144 planar RGB tensor (~0.15 ms, matching TransformFilter UV
//     mapping bit-for-bit) into a single pending slot (never queues).
//   - Worker runs ONNX inference + motion-adaptive temporal EMA smoothing
//     (zero hair flicker when still, zero trailing ghosting on fast motion).
//   - WaitLatest(seq, maxWaitMs) synchronises the alpha matte to the exact
//     frame in ~2-3 ms while keeping a hard latency bound for 30 fps.
// ------------------------------------------------------------------
#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "beauty/transform_filter.h"

struct PortraitMask {
    static constexpr int kWidth = 256;
    static constexpr int kHeight = 144;
    std::vector<uint8_t> rgba;  // kWidth * kHeight * 4 (R=G=B=alpha 0..255, A=255)
    bool valid = false;
    uint64_t seq = 0;
};

class PersonSegmenter {
public:
    PersonSegmenter();
    ~PersonSegmenter();

    // Loads models/selfie_segmentation_landscape.onnx and starts the worker.
    bool Init(const std::string& modelDir, std::string& err);
    void Shutdown();
    bool Ready() const;

    // Resets temporal EMA history (e.g. after switching camera or re-enabling).
    void ResetTemporal();

    // Downscales one BGRA frame with TransformFilter UV parity and wakes worker.
    void Submit(const uint8_t* bgra, int width, int height, int stride, uint64_t seq,
                const TransformParams& xf);

    // Non-blocking latest smoothed matte.
    PortraitMask Latest() const;

    // Bounded wait for matte >= targetSeq (usually returns in ~2-3 ms).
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
