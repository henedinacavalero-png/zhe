// ------------------------------------------------------------------
// color_effect_filter.h - portrait light & colour pass (pure GPU)
//
// One extra fragment-shader trip in the existing chain:
//   SourceImage -> BeautyFaceFilter -> ColorEffectFilter -> BrightnessFilter -> Sink
//
// It carries four things that all matter for a backlit classroom shot and none
// of which touch geometry (so the "no face warp" guarantee holds):
//   shadowLift  - raise shadows, roll off highlights (whiteboard behind must not clip)
//   softGlow    - tiny 8-tap scatter, the film "black mist" look, skin only
//   warmth      - +/- red/blue balance for cool-white or warm-mellow skin
//   toneStyle   - 4 built-in portrait grades (neutral / cool-clear / warm-pink / filmic)
//
// Created through gpupixel::Filter::CreateWithFragmentShaderString inside
// GPUPixelContext::SyncRunWithContext (the factory does not enter the context
// itself). Uniforms are only re-uploaded when a value actually changed, and the
// upload itself runs inside the same context.
// ------------------------------------------------------------------
#pragma once

#include <memory>
#include <string>

namespace gpupixel {
class Filter;
}

class ColorEffectFilter {
public:
    // Must be called on the render thread; enters the GPUPixel context itself.
    bool Init(const std::string& name = "color_effect");
    void Shutdown();

    // All values already mapped to their shader ranges:
    //   shadowLift 0..1, softGlow 0..1, warmth -1..1,
    //   toneStyle 0..3, toneStrength 0..1.
    void SetParams(float shadowLift, float softGlow, float warmth, int toneStyle,
                   float toneStrength);
    void SetExposure(float exposure);
    // Skin-only warming (0..1, mapped via BeautyEngine::MapRuddy). Folded into
    // this GPU pass so the CPU frame-copy loop stays on the 32-bit fast path.
    void SetRuddy(float ruddy);

    // Frame size, so the glow pass knows one texel.
    void SetImageSize(int width, int height);

    gpupixel::Filter* Raw() const { return filter_.get(); }
    std::shared_ptr<gpupixel::Filter> Shared() const { return filter_; }
    bool Ready() const { return filter_ != nullptr; }

private:
    std::shared_ptr<gpupixel::Filter> filter_;
    // Cached uniforms: GPUPixel re-renders every frame, but the look parameters
    // only change when the user drags something.
    float shadowLift_ = -1.0f;
    float softGlow_ = -1.0f;
    float warmth_ = -2.0f;
    int toneStyle_ = -1;
    float toneStrength_ = -1.0f;
    float exposure_ = -99.0f;
    float ruddy_ = -1.0f;
    int width_ = 0;
    int height_ = 0;
};