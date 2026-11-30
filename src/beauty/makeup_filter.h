// ------------------------------------------------------------------
// makeup_filter.h - lipstick / blusher / bright-eye
//
// Same integration note as FaceWarpFilter: no inheritance from the exported
// Filter class, only a factory-created instance driven through its GL program.
// ------------------------------------------------------------------
#pragma once

#include <memory>

#include "gpupixel/filter/filter.h"

namespace gpupixel {

struct MakeupParams {
    bool hasFace = false;
    float aspect = 1.0f;

    // Lips: centre, half-length along the mouth, half height across it.
    float lipCx = 0.5f, lipCy = 0.6f;
    float lipAx = 0.08f, lipAy = 0.03f;      // outer lip ellipse
    float lipInAx = 0.06f, lipInAy = 0.012f;  // inner mouth opening (teeth stay clean)
    float lipAngle = 0.0f;
    float lipstick = 0.0f;
    float lipR = 0.78f, lipG = 0.30f, lipB = 0.36f;

    float cheekLx = 0.33f, cheekLy = 0.58f;
    float cheekRx = 0.67f, cheekRy = 0.58f;
    float cheekR = 0.09f;
    float blusher = 0.0f;

    float eyeLx = 0.42f, eyeLy = 0.42f;
    float eyeRx = 0.58f, eyeRy = 0.42f;
    float eyeR = 0.045f;
    float brightEye = 0.0f;
};

class MakeupFilter {
public:
    static std::shared_ptr<MakeupFilter> Create();

    std::shared_ptr<Filter> filter() const { return filter_; }

    void SetParams(const MakeupParams& p) { params_ = p; }
    void Upload();

private:
    std::shared_ptr<Filter> filter_;
    MakeupParams params_;
};

}  // namespace gpupixel