#pragma once

#include <memory>
#include <vector>
#include "face/face_tracker.h"
#include "frame.h"

// A small face-local texture, not a second video stream. RGB holds a neutral-centred
// retouch curve per channel; alpha is the current, post-sculpt mesh's skin coverage.
struct PortraitMap {
    static constexpr int kSize = 192;
    std::vector<uint8_t> rgba;
    float x = 0, y = 0, w = 0, h = 0;
    float light = 0.55f, yellow = 0.0f, redness = 0.0f, confidence = 0.0f;
    // Screen-space lip centre and inverse axes (normalized to the local map).
    float lipX = 0, lipY = 0, lipUx = 0, lipUy = 0, lipVx = 0, lipVy = 0;
    float jawX = 0, jawY = 0;
};

class PortraitDetail {
public:
    PortraitDetail();
    ~PortraitDetail();
    void Reset();
    void Shutdown();
    void SetOffline(bool on) {  // deterministic still / clip rendering
        if (offline_ != on) {
            offline_ = on;
            Reset();
        }
    }
    void SetFluentMode(bool enabled);
    const PortraitMap& Update(const Frame& frame, const FaceLandmarks& raw,
                              const FaceLandmarks& displayed, float smooth);
private:
    // Drop frame-dependent data immediately; the worker keeps only the model warm.
    void InvalidateRetouch();
    struct Worker;
    std::unique_ptr<Worker> worker_;
    PortraitMap map_;
    std::vector<float> correction_;
    bool offline_ = false;
    bool fluent_ = false;
    bool retouching_ = false;
    double lastTime_ = 0;
    float smoothGain_ = 0.0f;
};
