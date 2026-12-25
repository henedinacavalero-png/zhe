#pragma once

#include <cstdint>
#include <string>
#include <vector>

// Windows symbolic link / DevicePath is session-local. Never persist or log it.
// An index is only meaningful within its own backend's enumeration snapshot.
struct CaptureDevice {
    std::string name;
    std::string path;
    bool directShow = false;
    int index = -1;
};

inline std::string CaptureKey(const std::string& s) {
    const auto begin = s.find_first_not_of(" \t\r\n");
    if (begin == std::string::npos) return {};
    auto key = s.substr(begin, s.find_last_not_of(" \t\r\n") - begin + 1);
    for (char& c : key) if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
    return key;
}

// Fail closed on ambiguity, including two devices with the same friendly name.
// A known path must never silently degrade to a name-only match.
inline int MatchCaptureDevice(const std::vector<std::string>& names, const std::string& name,
                              const std::vector<std::string>& paths = {}, const std::string& path = {}) {
    const auto key = CaptureKey(name), id = CaptureKey(path);
    if (key.empty() || (!id.empty() && paths.size() != names.size())) return -1;
    int match = -1;
    for (int i = 0; i < (int)names.size(); ++i) {
        if (CaptureKey(names[i]) != key || (!id.empty() && CaptureKey(paths[i]) != id)) continue;
        if (match != -1) return -1;
        match = i;
    }
    return match;
}

inline bool SameCaptureDevice(const CaptureDevice& a, const CaptureDevice& b) {
    return !a.path.empty() && CaptureKey(a.path) == CaptureKey(b.path) &&
           CaptureKey(a.name) == CaptureKey(b.name);
}

// UI-thread policy only. A callback counter is monotonic across source resets.
// Never infer device loss from pixel content, slow delivery or a paused UI pump.
class CaptureRecovery {
public:
    enum class Action { None, Standby, Resume, Retry };
    void Reset(double now) {
        *this = {};
        lastPoll_ = now;
    }
    Action Poll(double now, double lastArrival, uint64_t sequence, bool streaming) {
        const bool longPause = now - lastPoll_ >= 3500;
        lastPoll_ = now;
        if (!streaming) {
            if (!stopped_) {
                stopped_ = true;
                retryAt_ = now + 500;  // let USB enumeration and backend cleanup settle
                if (!waiting_) { waiting_ = true; return Action::Standby; }
            }
            if (now >= retryAt_) return Action::Retry;
        } else if (!stopped_) {
            if (!waiting_ && now - lastArrival >= 3500) {
                waiting_ = true;
                baseline_ = sequence;
                return Action::Standby;
            }
            if (waiting_ && sequence != baseline_ && now - lastArrival < 1000) {
                Reset(now);
                return Action::Resume;
            }
        }
        // A sleep/long scheduler pause is not a failed reconnect. Don't inherit
        // a 20s missing-device backoff on wake, or reconnect a live stream.
        if (longPause && stopped_) retryAt_ = now + 500;
        return Action::None;
    }
    int Failed(double now) {
        const int delay = 2500 << failures_;
        if (failures_ < 3) ++failures_;
        retryAt_ = now + delay;
        return delay;
    }
private:
    uint64_t baseline_ = 0;
    double lastPoll_ = 0, retryAt_ = 0;
    bool waiting_ = false, stopped_ = false;
    int failures_ = 0;
};
