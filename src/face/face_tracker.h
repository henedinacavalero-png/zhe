// ------------------------------------------------------------------
// face_tracker.h - YuNet detection + MediaPipe FaceMesh 468 landmarks
//
// Runs on its own thread so the render loop never blocks on inference:
// Submit() copies the frame into a single slot (older submissions are
// dropped), the worker detects, smooths with a One-Euro filter and
// publishes a snapshot that the render thread reads with Latest().
//
// All coordinates are normalised to the *full frame* (0..1), which is
// what the GPU filters expect.
// ------------------------------------------------------------------
#pragma once

#include <array>
#include <cstdint>
#include <memory>
#include <string>

struct FaceLandmarks {
    static constexpr int kCount = 468;
    std::array<float, kCount * 2> pts{};  // x0,y0,x1,y1,...
    float boxX = 0.0f;                    // face box, normalised
    float boxY = 0.0f;
    float boxW = 0.0f;
    float boxH = 0.0f;
    bool valid = false;     // landmarks from the most recent detection window
    float weight = 0.0f;    // smoothed 0..1 gate for all face-driven effects
    float yawFactor = 1.0f; // 1.0 = frontal, fades toward 0 on extreme side profile
    uint64_t seq = 0;       // frame sequence the last result came from
};

class FaceTracker {
public:
    FaceTracker();
    ~FaceTracker();

    // modelDir contains face_detection_yunet_2023mar.onnx + face_landmark_468.onnx
    bool Init(const std::string& modelDir, std::string& err);
    void Shutdown();

    // Copies a native-resolution BGRA crop when locked, otherwise the full frame.
    // The newest submission replaces any pending one; use increasing seq values.
    void Submit(const uint8_t* bgra, int width, int height, int stride, uint64_t seq);

    // Returns an invalid snapshot on expiry or a change in frame dimensions.
    FaceLandmarks Latest() const;

    // Waits up to maxWaitMs for processing through targetSeq. A timeout or a
    // brief miss can return an older, still-fresh snapshot with its original seq.
    FaceLandmarks WaitLatest(uint64_t targetSeq, int maxWaitMs) const;

    // Blocks until the worker finished everything submitted so far (tests).
    void WaitIdle();

    struct Stats {
        int frames = 0;      // frames processed by the worker
        int hits = 0;        // frames with a face
        double avgMs = 0.0;  // detect + landmarks, per frame
        double p95Ms = 0.0;
        double maxMs = 0.0;
        int badCoords = 0;   // landmarks outside 0..1 (should stay 0)
        float maxScore = 0.0f;  // highest YuNet score seen (diagnostic)
        // Std-dev (normalised units) of a few stable points, raw vs One-Euro.
        double jitterRaw = 0.0;
        double jitterSmooth = 0.0;
    };
    Stats TakeStats();       // resets the counters

    // Loads both sessions and prints their I/O signatures. Used by --model-check.
    static bool DescribeModels(const std::string& modelDir, std::string& out);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};