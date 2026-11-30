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

#include "log.h"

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

    // Face filters are factory instances (no subclassing). Any of them failing to
    // build falls back to the classic chain.
    warp_ = gpupixel::FaceWarpFilter::Create();
    makeup_ = gpupixel::MakeupFilter::Create();
    if (warp_ && makeup_) {
        warp_->filter()->AddSink(beauty_);
        beauty_->AddSink(makeup_->filter());
        makeup_->filter()->AddSink(brightness_);
    } else {
        warp_.reset();
        makeup_.reset();
        beauty_->AddSink(brightness_);
        lastError_ = "face filters unavailable, classic chain in use";
    }
    // The sink must always be terminated by the last filter, otherwise
    // SinkRawData::RenderToOutput activates a null framebuffer and faults.
    brightness_->AddSink(sink_);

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

    // ---- 468 landmarks -> factory-filter uniforms ----
    if (warp_ && makeup_) {
        const bool hasFace = landmarks_.valid && landmarks_.weight > 0.02f;
        gpupixel::FaceWarpParams wp;
        gpupixel::MakeupParams mp;
        wp.aspect = mp.aspect = (float)in.width / (float)in.height;
        wp.hasFace = mp.hasFace = hasFace;
        // The tracker always sees the un-mirrored camera frame, but the textures we
        // warp are already mirrored by the BGRA->RGBA pass above, so X has to be
        // flipped here or every landmark lands on the wrong side of the face.
        auto P = [&](int idx, float& ox, float& oy) {
            const float x = landmarks_.pts[idx * 2 + 0];
            ox = params.mirror ? (1.0f - x) : x;
            oy = landmarks_.pts[idx * 2 + 1];
        };
        if (hasFace) {
            float lx, ly, rx, ry, ox, oy;
            P(33, lx, ly);
            P(133, ox, oy);
            const float eyeLx = (lx + ox) * 0.5f, eyeLy = (ly + oy) * 0.5f;
            const float eyeHalf = std::sqrt((lx - ox) * (lx - ox) + (ly - oy) * (ly - oy)) * 0.5f;
            P(362, rx, ry);
            P(263, ox, oy);
            const float eyeRx = (rx + ox) * 0.5f, eyeRy = (ry + oy) * 0.5f;
            const float eyeHalfR = std::sqrt((rx - ox) * (rx - ox) + (ry - oy) * (ry - oy)) * 0.5f;
            P(234, lx, ly);
            P(454, rx, ry);
            const float faceHalfW = std::max(0.02f, std::fabs(rx - lx) * 0.5f);
            float chinX, chinY, jawLx, jawLy, jawRx, jawRy;
            P(152, chinX, chinY);
            P(172, jawLx, jawLy);
            P(397, jawRx, jawRy);
            float noseLx, noseLy, noseRx, noseRy;
            P(129, noseLx, noseLy);
            P(358, noseRx, noseRy);
            const float k = landmarks_.weight;
            wp.faceCx = (lx + rx) * 0.5f;
            wp.faceCy = (ly + ry) * 0.5f;
            wp.faceR = faceHalfW * 1.9f;
            wp.eyeLx = eyeLx; wp.eyeLy = eyeLy;
            wp.eyeRx = eyeRx; wp.eyeRy = eyeRy;
            wp.eyeR = std::max(0.02f, std::max(eyeHalf, eyeHalfR) * 1.8f);
            wp.cheekLx = lx; wp.cheekLy = ly;
            wp.cheekRx = rx; wp.cheekRy = ry;
            wp.chinX = chinX; wp.chinY = chinY;
            wp.chinHalfW = std::max(0.02f, std::fabs(jawRx - jawLx) * 0.5f);
            wp.noseLx = noseLx; wp.noseLy = noseLy;
            wp.noseRx = noseRx; wp.noseRy = noseRy;
            wp.noseHalfW = std::max(0.02f, std::fabs(noseRx - noseLx));
            wp.slim = MapFace(slimFaceV) * k;
            wp.bigEye = MapFace(bigEyeV) * k;
            wp.chin = MapFace(chinV) * k;
            wp.nose = MapFace(noseV) * k;
            // Mouth mask from the OUTER lip contour. Points 0/17 are the inner lip
            // seam, so using them as top/bottom made the ellipse stick out above the
            // upper lip (the tint landed on the philtrum). Take the extremes of the
            // outer ring instead and shrink slightly so it stays on the lips.
            float mlx, mly, mrx, mry;
            P(61, mlx, mly);
            P(291, mrx, mry);
            const int kLipTop[] = {0, 37, 39, 267, 269};
            const int kLipBot[] = {17, 84, 181, 314, 405};
            float topY = 1e9f, botY = -1e9f;
            for (int t : kLipTop) {
                float tx, ty;
                P(t, tx, ty);
                topY = std::min(topY, ty);
            }
            for (int t : kLipBot) {
                float tx, ty;
                P(t, tx, ty);
                botY = std::max(botY, ty);
            }
            mp.lipCx = (mlx + mrx) * 0.5f;
            mp.lipCy = (topY + botY) * 0.5f;
            mp.lipAx = std::max(0.01f, std::fabs(mrx - mlx) * 0.5f * 0.92f);
            mp.lipAy = std::max(0.006f, std::fabs(botY - topY) * 0.5f * 0.92f);
            // Inner mouth opening (78/308 corners, 13/14 seam) so the tint
            // forms a lip ring instead of painting over the teeth.
            float iclx, icly, icrx, icry, itopX, itopY, ibotX, ibotY;
            P(78, iclx, icly);
            P(308, icrx, icry);
            P(13, itopX, itopY);
            P(14, ibotX, ibotY);
            mp.lipInAx = std::max(0.006f, std::fabs(icrx - iclx) * 0.5f);
            mp.lipInAy = std::max(0.004f, std::fabs(ibotY - itopY) * 0.5f);
            // After mirroring the left corner can end up right of the right one;
            // the shader rotates by this angle, so keep it inside (-pi/2, pi/2).
            {
                float ax = mlx, ay = mly, bx = mrx, by = mry;
                if (ax > bx) {
                    std::swap(ax, bx);
                    std::swap(ay, by);
                }
                mp.lipAngle = std::atan2(by - ay, (bx - ax) * mp.aspect);
            }
            mp.cheekLx = lx; mp.cheekLy = ly + 0.02f;
            mp.cheekRx = rx; mp.cheekRy = ry + 0.02f;
            mp.cheekR = std::max(0.03f, faceHalfW * 0.55f);
            mp.eyeLx = eyeLx; mp.eyeLy = eyeLy;
            mp.eyeRx = eyeRx; mp.eyeRy = eyeRy;
            mp.eyeR = std::max(0.02f, std::max(eyeHalf, eyeHalfR) * 2.2f);
            mp.lipstick = MapFace(lipV) * k;
            mp.blusher = MapFace(blushV) * k;
            mp.brightEye = MapFace(brightV) * k;
            if (getenv("PARAM_DEBUG")) {
                static int dbg = 0;
                if ((dbg++ % 30) == 0) {
                    Logf("[param] face cy=%.3f cy_roi=%.3f r=%.3f | lip c=%.3f,%.3f ax=%.3f ay=%.3f ang=%.2f",
                         wp.faceCy, mp.lipCy, wp.faceR, mp.lipCx, mp.lipCy, mp.lipAx, mp.lipAy,
                         mp.lipAngle);
                }
            }
            const LipColor c = LipstickColor(params.lipstickColor);
            mp.lipR = c.r; mp.lipG = c.g; mp.lipB = c.b;
        }
        warp_->SetParams(wp);
        makeup_->SetParams(mp);
        warp_->Upload();
        makeup_->Upload();
    }

    auto src =
        gpupixel::SourceImage::CreateFromBuffer(in.width, in.height, 4, rgbaScratch_.data());
    if (!src) {
        lastError_ = "SourceImage::CreateFromBuffer failed";
        return false;
    }
    if (warp_)
        src->AddSink(warp_->filter());
    else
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
