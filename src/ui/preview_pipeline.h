#pragma once

#include <algorithm>
#include <cstdint>
#include <mutex>
#include <utility>
#include <vector>

namespace preview {

// Producer scratch, one replaceable slot and one UI-owned frame. A slow Map,
// popup conversion or Present never pins the slot. Both halves travel together.
struct FramePair {
    std::vector<uint8_t> beauty, raw;
    int w = 0, h = 0;
    uint64_t source = 0, stamp = 0, picture = 0;  // upload id vs. effective source sequence
    bool portrait = false, ai = false;

    bool Matches(uint64_t epoch, bool vertical, bool requireAi) const {
        return stamp && source == epoch && portrait == vertical && (!requireAi || ai) &&
               w > 0 && h > 0 && beauty.size() == size_t(w) * h * 4;
    }
};

class Mailbox {
public:
    void Publish(FramePair& stage) {
        std::lock_guard<std::mutex> lock(mu_);
        std::swap(slot_, stage);
        pending_ = true;
    }
    void TakeLatest(FramePair& front) {
        std::lock_guard<std::mutex> lock(mu_);
        if (!pending_) return;
        std::swap(slot_, front);
        pending_ = false;
    }
    void Clear() {
        FramePair retired;
        std::lock_guard<std::mutex> lock(mu_);
        std::swap(slot_, retired);  // retired releases storage after unlocking
        pending_ = false;
    }
private:
    std::mutex mu_;
    FramePair slot_;
    bool pending_ = false;
};

// Count a rendered picture once, even if AI priming and the aligned render
// both ran. A successful compatibility composite is a real picture too.
struct Pictures {
    uint64_t count = 0, lastSeq = 0;
    double lastMs = 0;
    bool backgroundOnly = false, failed = false;

    void Record(uint64_t seq, double now, bool priming, bool background, bool aiUnavailable) {
        failed = aiUnavailable;
        backgroundOnly = background;
        if (priming || background || failed || seq <= lastSeq) return;
        ++count;
        lastSeq = seq;
        lastMs = now;
    }
};

enum class State { Starting, Live, Slow, Stalled, Background, Failed };

// Sample on the UI clock, not inside the video loop: a blocked capture,
// compositor or sender cannot keep the last good number on screen forever.
struct Meter {
    State state = State::Starting;
    double fps = 0;

    void Sample(double now, const Pictures& rendered, bool connected, uint64_t delivered,
                double senderAgeMs, int target) {
        const uint64_t count = connected ? delivered : rendered.count;
        const bool stale = (rendered.count && now - rendered.lastMs >= 1000) ||
                           (connected && senderAgeMs >= 1000);
        if (start_ < 0 || sender_ != connected || count < base_ || stale || now - start_ > 2000) {
            start_ = now;
            base_ = count;
            sender_ = connected;
            fps = 0;
        }
        const double elapsed = now - start_;
        if (elapsed >= 500) {
            const double rate = (count - base_) * 1000.0 / elapsed;
            fps = fps > 0 ? .65 * fps + .35 * rate : rate;
            start_ = now;
            base_ = count;
        }
        if (rendered.failed) state = State::Failed;
        else if (rendered.backgroundOnly) state = State::Background;
        else if (stale) state = State::Stalled;
        else if (!rendered.count || fps < .5) state = State::Starting;
        else state = fps < target * .60 ? State::Slow : State::Live;
    }
private:
    double start_ = -1;
    uint64_t base_ = 0;
    bool sender_ = false;
};

// Only successful Present calls with a new effective source sequence count.
// Redraws, raw-side changes and placeholders do not reset the open gap.
struct Presentation {
    uint64_t lastPicture = 0;
    double lastMs = -1, maxGapMs = 0;
    unsigned fresh = 0, over50 = 0, over100 = 0;

    void Present(uint64_t picture, double now) {
        if (!picture || picture == lastPicture) return;
        if (lastMs >= 0) {
            const double gap = now - lastMs;
            maxGapMs = std::max(maxGapMs, gap);
            over50 += gap > 50;
            over100 += gap > 100;
        }
        lastMs = now;
        lastPicture = picture;
        ++fresh;
    }
    void NextWindow() {
        fresh = over50 = over100 = 0;
        maxGapMs = 0;
    }
};

}  // namespace preview
