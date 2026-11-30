// ------------------------------------------------------------------
// face_warp_filter.h - geometry warp driven by 468-point landmarks
//
// Integration note: this does NOT inherit gpupixel::Filter. Deriving from the
// exported Filter in our exe crashed inside gpupixel.dll (0xC0000005 at
// +0x151c6, reproducible with the default shader and with no uniforms set).
// The supported path is gpupixel::Filter::CreateWithFragmentShaderString(),
// which gives us a plain Filter we drive through its GL program.
//
// Uniform uploads must happen on the GL context thread, so Upload() wraps them
// in GPUPixelContext::SyncRunWithContext.
// ------------------------------------------------------------------
#pragma once

#include <memory>

#include "gpupixel/filter/filter.h"

namespace gpupixel {

struct FaceWarpParams {
    bool hasFace = false;
    float aspect = 1.0f;

    float faceCx = 0.5f, faceCy = 0.5f;
    float faceR = 0.35f;

    float eyeLx = 0.4f, eyeLy = 0.4f;
    float eyeRx = 0.6f, eyeRy = 0.4f;
    float eyeR = 0.05f;

    float cheekLx = 0.32f, cheekLy = 0.55f;
    float cheekRx = 0.68f, cheekRy = 0.55f;

    float chinX = 0.5f, chinY = 0.78f;
    float chinHalfW = 0.08f;

    float noseLx = 0.44f, noseLy = 0.55f;
    float noseRx = 0.56f, noseRy = 0.55f;
    float noseHalfW = 0.07f;

    float slim = 0.0f;
    float bigEye = 0.0f;
    float chin = 0.0f;
    float nose = 0.0f;
};

class FaceWarpFilter {
public:
    static std::shared_ptr<FaceWarpFilter> Create();

    // The library object to put in the chain.
    std::shared_ptr<Filter> filter() const { return filter_; }

    void SetParams(const FaceWarpParams& p) { params_ = p; }
    void Upload();  // must be called before Render, on the caller thread

private:
    std::shared_ptr<Filter> filter_;
    FaceWarpParams params_;
};

}  // namespace gpupixel