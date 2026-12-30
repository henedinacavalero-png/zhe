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
    uint64_t seq = 0;       // original frame sequence, unchanged through a detector miss
    double sourceMs = 0;    // original steady_clock timestamp, not inference completion
    bool held = false;      // confirmed detection miss, NOT a worker timeout
    bool mouthCovered = false; // Stage-2 verified hand overlaps the mouth (diagnostics)
    float handScore = 0.0f;    // Stage-1 palm confidence for diagnostics
    static constexpr int kHandKeypoints = 21;
    bool hasHandMask = false;  // Stage-2 verified 21-pt hand landmarks near mouth
    float handPresence = 0.0f; // Stage-2 hand presence confidence (0..1)
    std::array<float, kHandKeypoints * 2> handPts{};  // normalised [0..1] full-frame (x,y)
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
    // sourceMs is the capture callback's steady_clock time in milliseconds (0 = now).
    void Submit(const uint8_t* bgra, int width, int height, int stride, uint64_t seq,
                double sourceMs = 0);

    // Enables/disables two-stage hand-over-mouth occlusion detection.
    // Disabled when lipstick & teeth whitening are off (0 CPU overhead).
    void SetHandOcclusionEnabled(bool enabled);

    // On source changes, discard even same-size pending/in-flight crops and tracks.
    void ResetTemporal();

    // Returns an invalid snapshot on expiry or a change in frame dimensions.
    FaceLandmarks Latest() const;

    // Waits up to maxWaitMs for processing through targetSeq. A timeout or a
    // brief miss can return an older, still-fresh snapshot with its original seq.
    FaceLandmarks WaitLatest(uint64_t targetSeq, int maxWaitMs) const;

    // Prefer current results; only reuse unconfirmed history younger than 80 ms.
    // For older landmarks allow the existing fade only on a fresh, confirmed
    // miss on the target frame. totalWaitMs includes firstWaitMs.
    FaceLandmarks WaitLatestSmooth(uint64_t targetSeq, int firstWaitMs = 4,
                                   int totalWaitMs = 14) const;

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