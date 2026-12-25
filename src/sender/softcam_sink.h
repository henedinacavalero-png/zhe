// One pending RGBA frame, swapped into a sender-owned buffer on wake.
// Softcam expects packed TOP-DOWN BGR, exactly 3*width*height bytes.
#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

struct SoftcamStats {
    uint64_t pushed = 0, sent = 0, dropped = 0;  // dropped = overwritten in slot
    uint64_t fresh = 0, repeated = 0, cancelled = 0;  // cancelled = pending at Stop
    uint64_t lastSeq = 0;  // source sequence, or push ordinal if not supplied
    // Queue: from slot publication to scSendFrame entry (includes worker scaling).
    // Convert: actual RGBA -> BGR time in Push (matching size) or on the worker.
    // captureToSend uses GetTickCount64 (coarser than steady_clock); -1 if absent.
    double queueMs = 0, convertMs = 0, captureToSendMs = -1;
    // Every completed call, including repeats. No receiver acknowledgement implied.
    double sendMs = 0, gapMs = 0, maxGapMs = 0;
    // Fresh = a newly submitted slot actually sent, regardless of pixels or seq.
    // The privacy placeholders are a subset of fresh, never counted again on repeat.
    uint64_t backgroundFresh = 0;
    uint64_t repeatStreak = 0, maxRepeatStreak = 0;  // consecutive repeat calls
    uint64_t longFreshGaps = 0;  // closed fresh-to-fresh gaps > 2 target periods
    // Ages since the last fresh / non-placeholder fresh send entry (Start until
    // the first such frame). Sampled even during stalls; frozen at Stop.
    double freshAgeMs = 0, pictureAgeMs = 0;
    double maxFreshGapMs = 0;  // since Start, includes open gap after first fresh
    // Stats(true) only: nearest ranks over the last 4096 fresh sends, not a
    // wall-time window. Gaps are between send entries, indexed by the later
    // fresh send; no sample for the first frame, repeats or open gap. -1 if empty.
    double queueP50Ms = -1, queueP95Ms = -1, captureP50Ms = -1, captureP95Ms = -1;
    double convertP50Ms = -1, convertP95Ms = -1, sendP50Ms = -1, sendP95Ms = -1;
    double freshGapP95Ms = -1, freshGapP99Ms = -1;
};

class SoftcamSink {
public:
    SoftcamSink() = default;
    ~SoftcamSink();

    bool Start(int width, int height, int targetFps, std::string& error);
    void Stop();
    // Queues a top-down RGBA frame. Input geometry may change between pushes.
    void Push(const uint8_t* rgba, int width, int height, int64_t captureTickMs = 0,
              uint64_t frameSeq = 0, bool backgroundOnly = false);

    bool IsConnected() const;
    // Coherent snapshot, reset on successful Start. Request percentiles infrequently.
    SoftcamStats Stats(bool percentiles = false) const;
    bool Running() const { return running_.load(); }
    int Width() const { return width_.load(); }
    int Height() const { return height_.load(); }

    // Diagnostic sink: use the same worker and conversion without opening Softcam.
    using ProbeSend = void (*)(void* context, const uint8_t* bgr);
    // referenceScale selects the original scalar bilinear path for A/B probes.
    SoftcamSink(ProbeSend send, void* context, bool referenceScale = false)
        : probeSend_(send), context_(context), referenceScale_(referenceScale) {}

private:
    void ThreadMain();
    void CloseHandles();

    using Clock = std::chrono::steady_clock;
    struct FrameInfo {
        int width, height;
        int64_t captureTickMs;
        uint64_t seq;
        Clock::time_point queued;
        Clock::duration packed;  // producer-side conversion, attached to this slot
        bool backgroundOnly;
    };
    struct Timing { double queue, convert, capture, send, freshGap; };
    static constexpr size_t kHistory = 4096;

    // Serialize camera lifetime separately. Never hold mutex_ during a join or
    // a Softcam call; Stop joins the worker before destroying either handle.
    mutable std::mutex lifecycle_;
    void* camera_ = nullptr;
    void* wake_ = nullptr;  // auto-reset event shared by Push, Stop and the worker
    void* timer_ = nullptr;
    ProbeSend probeSend_ = nullptr;
    void* context_ = nullptr;
    bool referenceScale_ = false;
    std::thread thread_;
    std::atomic<bool> running_{false};
    std::atomic<int> width_{0}, height_{0};
    int targetFps_ = 30;
    std::vector<uint8_t> sendRgba_, sendBuf_;

    mutable std::mutex mutex_;
    std::vector<uint8_t> slot_;
    FrameInfo slotInfo_{};
    bool hasNew_ = false;
    bool slotIsBgr_ = false;
    SoftcamStats stats_;
    Clock::time_point lastFresh_{}, lastPicture_{}, stoppedAt_{};
    std::vector<Timing> history_;
};
