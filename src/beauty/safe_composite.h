#pragma once

#include <cstdint>
#include <string>
#include <vector>

struct BeautyParams;
struct Frame;
struct PortraitMask;

// CPU compositor: valid canvas matte, with a stricter confidence floor than the
// GPU shader so low-threshold noise never opens the real camera background.

// Processing-thread fallback. The caller supplies a fresh canvas-space matte
// and applies the final 4:3 crop / portrait rotation only after success.
class SafeComposite {
public:
    // Shared with the GPU gate: rejects malformed/ambiguous masks and a
    // foreground-only matte that would expose the live camera background.
    static bool ValidMatte(const PortraitMask& mask, const BeautyParams& params);
    // On false, discard the result and draw an opaque solid instead.
    bool Render(const Frame& in, const BeautyParams& params, const PortraitMask& mask,
                std::vector<uint8_t>& out);
    void Reset();

private:
    void PrepareBackdrop(const std::string& path, int w, int h, uint32_t solid);

    std::string path_;
    int bgWidth_ = 0, bgHeight_ = 0;
    uint32_t bgSolid_ = 0;
    std::vector<uint8_t> backdrop_;  // cover-fitted user image only, never camera pixels
    struct Tap {
        int offset;  // camera byte offset along this axis, or -1 outside the picture
        int nearest, other, weight;  // canvas matte, weight in 1/256 units
    };
    std::vector<Tap> columns_, rows_;
    std::vector<uint8_t> matte_;
};
