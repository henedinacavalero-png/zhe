// ------------------------------------------------------------------
// beauty_engine.cc
//
// camera frame (BGRA) -> BGRA->RGBA scratch (+ruddy) -> SourceImage
//                     -> BeautyFace -> Brightness -> SinkRawData
// ------------------------------------------------------------------
#include "beauty/beauty_engine.h"

#include <gpupixel/gpupixel.h>

#include "beauty/face_warp_filter.h"
#include "beauty/makeup_filter.h"

#include <cmath>
#include <cstring>

namespace {

float Clamp01(float v) {
    if (v < 0.0f) return 0.0f;
    if (v > 1.0f) return 1.0f;
    return v;
}

// Warm one RGBA pixel. strength is 0..256 fixed point so the inner loop stays
// integer-only; the redness weight keeps greys and backgrounds neutral.
inline void ApplyRuddy(uint8_t* d, int strength) {
    const int r = d[0];
    const int b = d[2];
    int redness = r - b;
    if (redness <= 0) return;
    if (redness > 40) redness = 40;  // 40 is a typical skin redness
    const int w = (strength * redness) / 40;
    if (w <= 0) return;
    const int nr = r + ((255 - r) * w) / 1600;
    const int nb = b - (b * w) / 2400;
    d[0] = (uint8_t)(nr > 255 ? 255 : nr);
    d[2] = (uint8_t)(nb < 0 ? 0 : nb);
}

}  // namespace

float BeautyEngine::MapSmooth(float sliderValue) {
    const float t = Clamp01(sliderValue / 10.0f);
    return std::pow(t, 1.5f);
}

float BeautyEngine::MapSharpen(float sliderValue) {
    return Clamp01(sliderValue / 10.0f);
}

float BeautyEngine::MapWhite(float sliderValue) {
    return Clamp01(sliderValue / 20.0f);
}

float BeautyEngine::MapRuddy(float sliderValue) {
    if (sliderValue <= 0.0f) return 0.0f;
    const float t = Clamp01(sliderValue / 10.0f);
    return std::pow(t, 0.75f);
}

float BeautyEngine::MapFace(float sliderValue) {
    if (sliderValue <= 0.0f) return 0.0f;
    const float t = Clamp01(sliderValue / 10.0f);
    return std::pow(t, 0.8f);
}

LipColor LipstickColor(int index) {
    switch (index) {
        case 1: return {0.93f, 0.42f, 0.36f};   // 活力珊瑚
        case 2: return {0.95f, 0.50f, 0.42f};   // 元气橘粉
        case 3: return {0.80f, 0.16f, 0.22f};   // 气质正红
        default: return {0.78f, 0.34f, 0.40f};  // 自然豆沙
    }
}

BeautyEngine::~BeautyEngine() {
    Shutdown();
}

bool BeautyEngine::Init(const std::string& resourceRoot) {
    if (inited_) return true;

    gpupixel::GPUPixel::SetResourcePath(resourceRoot);

    beauty_ = gpupixel::BeautyFaceFilter::Create();
    brightness_ = gpupixel::BrightnessFilter::Create(0.0f);
    sink_ = gpupixel::SinkRawData::Create();
    if (!beauty_ || !brightness_ || !sink_) {
        lastError_ = "core GPUPixel filters failed to create";
        return false;
    }

    // Face filters are factory instances (no subclassing). Disabled until the
    // gpupixel.dll crash is fixed, see STAGE3B_LOG.md §11.
    warp_.reset();
    makeup_.reset();
    beauty_->AddSink(brightness_);

    inited_ = true;
    return true;
}

void BeautyEngine::Shutdown() {
    if (!inited_) return;
    warp_.reset();
    makeup_.reset();
    beauty_.reset();
    brightness_.reset();
    sink_.reset();
    rgbaScratch_.clear();
    inited_ = false;
    outputBuffer_ = nullptr;
    outputWidth_ = 0;
    outputHeight_ = 0;
}

bool BeautyEngine::Process(Frame& in, const BeautyParams& params) {
    if (!inited_) {
        lastError_ = "engine not initialised";
        return false;
    }
    if (!in.Valid()) {
        lastError_ = "invalid input frame";
        return false;
    }

    // "Hold to compare": every look parameter drops to zero but the frame still
    // travels the same chain, so switching costs nothing and cannot stall.
    float smooth = params.smooth;
    float white = params.white;
    float brightness = params.brightness;
    float sharpen = params.sharpen;
    float ruddy = params.ruddy;
    float slimFaceV = params.slimFace;
    float bigEyeV = params.bigEye;
    float chinV = params.chin;
    float noseV = params.noseSlim;
    float lipV = params.lipstick;
    float blushV = params.blusher;
    float brightV = params.brightEye;
    if (params.bypass) {
        smooth = 0.0f;
        white = 0.0f;
        brightness = 0.0f;
        sharpen = 0.0f;
        ruddy = 0.0f;
        slimFaceV = bigEyeV = chinV = noseV = lipV = blushV = brightV = 0.0f;
    }

    // BGRA -> RGBA (GPUPixel expects RGBA), optional horizontal mirror, ruddy.
    const size_t needed = (size_t)in.width * in.height * 4;
    if (rgbaScratch_.size() != needed) rgbaScratch_.resize(needed);

    const int outStride = in.width * 4;
    const int ruddyFixed = (int)(MapRuddy(ruddy) * 256.0f);
    for (int y = 0; y < in.height; ++y) {
        const uint8_t* srcRow = in.data.data() + (size_t)y * in.stride;
        uint8_t* dst = rgbaScratch_.data() + (size_t)y * outStride;
        if (params.mirror) {
            for (int x = 0; x < in.width; ++x) {
                const uint8_t* s = srcRow + (size_t)(in.width - 1 - x) * 4;
                uint8_t* d = dst + (size_t)x * 4;
                d[0] = s[2];
                d[1] = s[1];
                d[2] = s[0];
                d[3] = s[3];
                if (ruddyFixed > 0) ApplyRuddy(d, ruddyFixed);
            }
        } else {
            for (int x = 0; x < in.width; ++x) {
                const uint8_t* s = srcRow + (size_t)x * 4;
                uint8_t* d = dst + (size_t)x * 4;
                d[0] = s[2];
                d[1] = s[1];
                d[2] = s[0];
                d[3] = s[3];
                if (ruddyFixed > 0) ApplyRuddy(d, ruddyFixed);
            }
        }
    }

    beauty_->SetBlurAlpha(MapSmooth(smooth));
    beauty_->SetWhite(MapWhite(white));
    beauty_->SetSharpen(MapSharpen(sharpen));
    brightness_->setBrightness(brightness);

    auto src =
        gpupixel::SourceImage::CreateFromBuffer(in.width, in.height, 4, rgbaScratch_.data());
    if (!src) {
        lastError_ = "SourceImage::CreateFromBuffer failed";
        return false;
    }
    src->AddSink(beauty_);
    src->Render();

    const uint8_t* out = sink_->GetRgbaBuffer();
    if (!out) {
        lastError_ = "SinkRawData returned no buffer";
        return false;
    }
    outputBuffer_ = out;
    outputWidth_ = sink_->GetWidth();
    outputHeight_ = sink_->GetHeight();
    return outputWidth_ > 0 && outputHeight_ > 0;
}
