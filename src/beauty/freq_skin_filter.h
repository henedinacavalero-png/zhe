// ------------------------------------------------------------------
// freq_skin_filter.h - GPU Frequency Separation Skin Retouching Filter
//
// Replaces GPUPixel's multi-pass surface blur with a single-pass 3-band
// Frequency Separation shader:
//   - Low-frequency bilateral band (L): evens skin tone & clears blemishes
//     without crossing dark hair / eyeglass rims / whiteboard edges.
//   - Mid-frequency blotch band (M - L): selectively attenuated by `smooth`.
//   - High-frequency micro-texture (I - M): preserved according to
//     `textureKeep` so natural pores, eyelashes & text stay crisp instead
//     of turning waxy/plastic.
//   - Porcelain skin whitening with highlight rolloff & anti-yellow balance.
// ------------------------------------------------------------------
#pragma once

#include <memory>
#include <string>

namespace gpupixel {
class Filter;
}

struct FreqSkinParams {
    float smooth = 0.0f;       // 0..1 (mapped from 0..10)
    float textureKeep = 0.6f;  // 0..1 (mapped from 0..10; default 0.60 preserves pores)
    float white = 0.0f;        // 0..1 (mapped from 0..10)
};

// Soft face-region gate in screen texcoords (y down, same as landmarks).
// on = 0 disables the gate (colour probability only).
struct FaceGate {
    float on = 0.0f;
    float cx = 0.5f, cy = 0.5f;  // face centre
    float sx = 0.0f, sy = 0.0f;  // centre -> cheek edge (half width)
    float dx = 0.0f, dy = 0.0f;  // centre -> chin
};

class FreqSkinFilter {
public:
    FreqSkinFilter() = default;
    ~FreqSkinFilter() { Shutdown(); }

    bool Init(const std::string& name = "FreqSkinFilter");
    void Shutdown();

    bool Ready() const { return filter_ != nullptr; }
    std::shared_ptr<gpupixel::Filter> Shared() const { return filter_; }

    void SetImageSize(int width, int height);
    void SetParams(const FreqSkinParams& p);
    void SetFaceGate(const FaceGate& g);

private:
    std::shared_ptr<gpupixel::Filter> filter_;
    int width_ = 0;
    int height_ = 0;
    bool uploaded_ = false;
    FreqSkinParams params_;
    bool gateUploaded_ = false;
    FaceGate gate_;
};
