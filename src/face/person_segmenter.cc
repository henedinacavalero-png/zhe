// ------------------------------------------------------------------
// person_segmenter.cc - Dual-Engine AI Portrait Matting (MediaPipe + RVM HD)
// ------------------------------------------------------------------
#include "face/person_segmenter.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <limits>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <utility>
#include <vector>

#include "onnxruntime_cxx_api.h"

#include "face/ort_shared_env.h"
#include "log.h"

namespace {

constexpr int kRvmWidth = 448;
constexpr int kRvmHeight = 252;
constexpr int kRvmBalWidth = 320;
constexpr int kRvmBalHeight = 180;
constexpr float kRvmDownsampleRatio = 0.5f;

constexpr int kDml50Width = 448;
constexpr int kDml50Height = 252;
constexpr float kDml50HdDs = 0.50f;
constexpr float kDml50BalDs = 0.40f;

inline bool IsRvmEngine(MatteEngine e) {
    return e == MatteEngine::RvmHairHd || e == MatteEngine::RvmBalanced;
}
inline bool IsDmlEngine(MatteEngine e) {
    return e == MatteEngine::Rvm50DmlHd || e == MatteEngine::Rvm50DmlBal;
}
inline int RvmWidthFor(MatteEngine e) {
    return (e == MatteEngine::RvmBalanced) ? kRvmBalWidth : kRvmWidth;
}
inline int RvmHeightFor(MatteEngine e) {
    return (e == MatteEngine::RvmBalanced) ? kRvmBalHeight : kRvmHeight;
}
inline float DmlDsFor(MatteEngine e) {
    return (e == MatteEngine::Rvm50DmlBal) ? kDml50BalDs : kDml50HdDs;
}

std::wstring NarrowPathToWide(const std::string& s) {
    if (s.empty()) return {};
    int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s.c_str(), (int)s.size(), nullptr, 0);
    UINT cp = CP_UTF8;
    if (n <= 0) {
        cp = CP_ACP;
        n = MultiByteToWideChar(CP_ACP, 0, s.c_str(), (int)s.size(), nullptr, 0);
    }
    if (n <= 0) return std::wstring(s.begin(), s.end());
    std::wstring w((size_t)n, L'\0');
    MultiByteToWideChar(cp, 0, s.c_str(), (int)s.size(), w.data(), n);
    return w;
}

double NowMs() {
    using clock = std::chrono::steady_clock;
    return std::chrono::duration<double, std::milli>(clock::now().time_since_epoch()).count();
}

// The matte model ALWAYS sees the complete camera frame. Feeding it the cropped
// / re-placed canvas made it read the black margins beside the picture as
// foreground (the dark band under the feet) and made it lose the person as soon
// as the picture was dragged partly off the canvas. So the model input is now a
// plain aspect-fit downscale of the raw frame and crop / canvas placement is
// applied to the OUTPUT mask instead (see WarpMaskToCanvas).
struct FrameFit {
    float x0 = 0.0f, y0 = 0.0f, w = 1.0f, h = 1.0f;  // used source region, in uv
};

FrameFit ComputeFit(int srcW, int srcH, int dstW, int dstH) {
    FrameFit f;
    const float srcAspect = (float)srcW / (float)std::max(1, srcH);
    const float dstAspect = (float)dstW / (float)std::max(1, dstH);
    if (srcAspect > dstAspect) {
        f.h = dstAspect / srcAspect;  // letterbox top / bottom
        f.y0 = 0.5f * (1.0f - f.h);
    } else if (srcAspect < dstAspect) {
        f.w = srcAspect / dstAspect;  // pillarbox left / right
        f.x0 = 0.5f * (1.0f - f.w);
    }
    return f;
}

void SampleRawPlanarRgb(const uint8_t* bgra, int w, int h, int stride, const FrameFit& fit,
                        int dstW, int dstH, std::vector<float>& outNchw) {
    const size_t plane = (size_t)dstW * dstH;
    outNchw.resize(plane * 3);
    float* rPlane = outNchw.data();
    float* gPlane = outNchw.data() + plane;
    float* bPlane = outNchw.data() + plane * 2;

    constexpr float kBarR = 0.067f, kBarG = 0.075f, kBarB = 0.094f;
    constexpr float kInv255 = 1.0f / 255.0f;

    // Precompute X-axis bilinear indices & weights once per frame (dstW <= 512)
    // instead of repeating division/clamp/bounds checks for every pixel.
    struct XTap {
        int off0;
        int off1;
        float wx;
        bool inBar;
    };
    XTap xTaps[512];
    std::vector<XTap> xTapsDyn;
    XTap* xt = xTaps;
    if (dstW > 512) {
        xTapsDyn.resize((size_t)dstW);
        xt = xTapsDyn.data();
    }
    const float invDstW = 1.0f / (float)dstW;
    const float invFitW = 1.0f / fit.w;
    const float xEnd = fit.x0 + fit.w;
    const float maxFx = (float)(w - 1);
    for (int x = 0; x < dstW; ++x) {
        const float mx = ((float)x + 0.5f) * invDstW;
        if (mx < fit.x0 || mx >= xEnd) {
            xt[x] = {0, 0, 0.0f, true};
            continue;
        }
        const float u = (mx - fit.x0) * invFitW;
        const float fx = std::clamp(u * (float)w - 0.5f, 0.0f, maxFx);
        const int x0 = (int)fx;
        const int x1 = std::min(w - 1, x0 + 1);
        xt[x] = {x0 * 4, x1 * 4, fx - (float)x0, false};
    }

    const float invDstH = 1.0f / (float)dstH;
    const float invFitH = 1.0f / fit.h;
    const float yEnd = fit.y0 + fit.h;
    const float maxFy = (float)(h - 1);
    for (int y = 0; y < dstH; ++y) {
        const float my = ((float)y + 0.5f) * invDstH;
        const size_t rowOff = (size_t)y * dstW;
        if (my < fit.y0 || my >= yEnd) {
            for (int x = 0; x < dstW; ++x) {
                rPlane[rowOff + x] = kBarR;
                gPlane[rowOff + x] = kBarG;
                bPlane[rowOff + x] = kBarB;
            }
            continue;
        }
        const float v = (my - fit.y0) * invFitH;
        const float fy = std::clamp(v * (float)h - 0.5f, 0.0f, maxFy);
        const int y0 = (int)fy;
        const int y1 = std::min(h - 1, y0 + 1);
        const float wy = fy - (float)y0;
        const float iy = (1.0f - wy) * kInv255;
        const float cy = wy * kInv255;
        const uint8_t* row0 = bgra + (size_t)y0 * stride;
        const uint8_t* row1 = bgra + (size_t)y1 * stride;
        for (int x = 0; x < dstW; ++x) {
            const XTap& t = xt[x];
            if (t.inBar) {
                rPlane[rowOff + x] = kBarR;
                gPlane[rowOff + x] = kBarG;
                bPlane[rowOff + x] = kBarB;
                continue;
            }
            const float wx = t.wx;
            const float ix = 1.0f - wx;
            const uint8_t* p00 = row0 + t.off0;
            const uint8_t* p10 = row0 + t.off1;
            const uint8_t* p01 = row1 + t.off0;
            const uint8_t* p11 = row1 + t.off1;
            bPlane[rowOff + x] = (p00[0] * ix + p10[0] * wx) * iy + (p01[0] * ix + p11[0] * wx) * cy;
            gPlane[rowOff + x] = (p00[1] * ix + p10[1] * wx) * iy + (p01[1] * ix + p11[1] * wx) * cy;
            rPlane[rowOff + x] = (p00[2] * ix + p10[2] * wx) * iy + (p01[2] * ix + p11[2] * wx) * cy;
        }
    }
}

// Warps the raw-frame-space matte onto the canvas the shader draws:
// canvas uv -> cropped source uv -> zoom / mirror / flip / rotation -> raw uv
// -> mask texel. Exact CPU counterpart of TransformFilter's inverse UV mapping,
// so the matte stays locked to the person under any crop / scale / offset.
// Only the placed picture limits coverage. A true 4:3 crop happens later in
// BeautyEngine, at a potentially off-centre x0, after portrait compositing.
void WarpMaskToCanvas(const uint8_t* maskRgba, int mw, int mh, const FrameFit& fit,
                      float srcAspect, const TransformParams& xf, int outW, int outH,
                      std::vector<uint8_t>& rgbaOut) {
    // Match SampleRawPlanarRgb's half-open fit rectangle, including fractional
    // padding. Edge samples must clamp to image texels, not interpolate a bar.
    const float minX = std::ceil(fit.x0 * mw - 0.5f);
    const float minY = std::ceil(fit.y0 * mh - 0.5f);
    const float maxX = std::min(float(mw), std::ceil((fit.x0 + fit.w) * mw - 0.5f)) - 1;
    const float maxY = std::min(float(mh), std::ceil((fit.y0 + fit.h) * mh - 0.5f)) - 1;
    if (minX > maxX || minY > maxY) return;
    rgbaOut.assign((size_t)outW * outH * 4, 0);

    const float aspect = std::max(0.01f, srcAspect);
    const float z = std::max(xf.zoom, 1.0f);
    const bool hasZoom = z > 1.001f;
    const float invZ = 1.0f / z;
    const float maxShift = 0.5f * (1.0f - invZ);
    const float cx = 0.5f + xf.panX * maxShift;
    const float cy = 0.5f + xf.panY * maxShift;
    const bool identity = !hasZoom && !xf.mirror && !xf.flipV && xf.rotation == 0;

    const float cropSrcW = 1.0f - xf.cropL - xf.cropR;
    const float cropSrcH = 1.0f - xf.cropT - xf.cropB;
    const float cScale = std::max(0.01f, xf.canvasScale);
    const float dstWn = cropSrcW * cScale;
    const float dstHn = cropSrcH * cScale;
    const float dstMinX = (0.5f + xf.canvasOffX) - dstWn * 0.5f;
    const float dstMinY = (0.5f + xf.canvasOffY) - dstHn * 0.5f;
    const bool frameIdentity = xf.FrameIdentity();

    // Fast path for 99% of live classroom frames: uncropped, unzoomed, unrotated
    // (supports both normal and horizontal mirror) with 1D X lookup table.
    if (frameIdentity && !hasZoom && !xf.flipV && xf.rotation == 0) {
        struct MXTap {
            int off0;
            int off1;
            float wx;
        };
        MXTap xTaps[1024];
        std::vector<MXTap> xTapsDyn;
        MXTap* xt = xTaps;
        if (outW > 1024) {
            xTapsDyn.resize((size_t)outW);
            xt = xTapsDyn.data();
        }
        const float invOutW = 1.0f / (float)outW;
        for (int x = 0; x < outW; ++x) {
            float u = ((float)x + 0.5f) * invOutW;
            if (xf.mirror) u = 1.0f - u;
            const float sx = std::clamp((fit.x0 + u * fit.w) * (float)mw - 0.5f, minX, maxX);
            const int x0 = (int)sx;
            const int x1 = std::min(mw - 1, x0 + 1);
            xt[x] = {x0 * 4, x1 * 4, sx - (float)x0};
        }
        const float invOutH = 1.0f / (float)outH;
        for (int y = 0; y < outH; ++y) {
            const float v = ((float)y + 0.5f) * invOutH;
            const float sy = std::clamp((fit.y0 + v * fit.h) * (float)mh - 0.5f, minY, maxY);
            const int y0 = (int)sy;
            const int y1 = std::min(mh - 1, y0 + 1);
            const float wy = sy - (float)y0;
            const float iy = 1.0f - wy;
            const uint8_t* row0 = maskRgba + (size_t)y0 * mw * 4;
            const uint8_t* row1 = maskRgba + (size_t)y1 * mw * 4;
            uint8_t* dstRow = rgbaOut.data() + (size_t)y * outW * 4;
            for (int x = 0; x < outW; ++x) {
                const MXTap& t = xt[x];
                const float wx = t.wx;
                const float ix = 1.0f - wx;
                const float a0 = row0[t.off0] * ix + row0[t.off1] * wx;
                const float a1 = row1[t.off0] * ix + row1[t.off1] * wx;
                const uint8_t q = (uint8_t)std::clamp((int)(a0 * iy + a1 * wy + 0.5f), 0, 255);
                uint8_t* px = dstRow + (size_t)x * 4;
                px[0] = q;
                px[1] = q;
                px[2] = q;
                px[3] = 255;
            }
        }
        return;
    }

    for (int y = 0; y < outH; ++y) {
        const float outV = ((float)y + 0.5f) / (float)outH;
        for (int x = 0; x < outW; ++x) {
            const float outU = ((float)x + 0.5f) / (float)outW;

            float u = outU;
            float v = outV;
            bool visible = true;
            if (!frameIdentity) {
                if (outU < dstMinX || outU > dstMinX + dstWn || outV < dstMinY ||
                    outV > dstMinY + dstHn) {
                    visible = false;
                } else {
                    // Canvas -> cropped source region (same maths as the shader).
                    u = xf.cropL + (outU - dstMinX) / dstWn * cropSrcW;
                    v = xf.cropT + (outV - dstMinY) / dstHn * cropSrcH;
                }
            }

            if (visible && !identity) {
                if (hasZoom) {
                    u = (u - 0.5f) * invZ + cx;
                    v = (v - 0.5f) * invZ + cy;
                }
                if (xf.mirror) u = 1.0f - u;
                if (xf.flipV) v = 1.0f - v;
                if (xf.rotation == 2) {
                    u = 1.0f - u;
                    v = 1.0f - v;
                } else if (xf.rotation == 1 || xf.rotation == 3) {
                    const float dx = (u - 0.5f) * aspect;
                    const float dy = v - 0.5f;
                    const float rx = (xf.rotation == 1) ? dy : -dy;
                    const float ry = ((xf.rotation == 1) ? -dx : dx) * aspect;
                    u = rx + 0.5f;
                    v = ry + 0.5f;
                    if (u < 0.0f || u > 1.0f || v < 0.0f || v > 1.0f) visible = false;
                }
                if (visible) {
                    u = std::max(0.0f, std::min(1.0f, u));
                    v = std::max(0.0f, std::min(1.0f, v));
                }
            }
            if (!visible) continue;  // pre-zeroed -> alpha 0 -> background shows

            // raw uv -> model mask grid (the fit rect is exactly what the model saw)
            const float fx = (fit.x0 + u * fit.w) * (float)mw - 0.5f;
            const float fy = (fit.y0 + v * fit.h) * (float)mh - 0.5f;
            const float sx = std::clamp(fx, minX, maxX);
            const float sy = std::clamp(fy, minY, maxY);
            const int x0 = (int)sx;
            const int y0 = (int)sy;
            const int x1 = std::min(mw - 1, x0 + 1);
            const int y1 = std::min(mh - 1, y0 + 1);
            const float wx = sx - (float)x0;
            const float wy = sy - (float)y0;

            const float a =
                (float)maskRgba[((size_t)y0 * mw + x0) * 4] * (1.0f - wx) * (1.0f - wy) +
                (float)maskRgba[((size_t)y0 * mw + x1) * 4] * wx * (1.0f - wy) +
                (float)maskRgba[((size_t)y1 * mw + x0) * 4] * (1.0f - wx) * wy +
                (float)maskRgba[((size_t)y1 * mw + x1) * 4] * wx * wy;
            const uint8_t q = (uint8_t)std::max(0, std::min(255, (int)(a + 0.5f)));
            uint8_t* px = rgbaOut.data() + ((size_t)y * outW + x) * 4;
            px[0] = q;
            px[1] = q;
            px[2] = q;
            px[3] = 255;
        }
    }
}

}  // namespace

void WarpPortraitMaskToCanvas(const PortraitMask& raw, const TransformParams& xf, int outW,
                              int outH, PortraitMask& out) {
    out = PortraitMask{};
    if (!raw.valid || raw.width <= 0 || raw.height <= 0 || outW <= 0 || outH <= 0) return;
    if (raw.rgba.size() < (size_t)raw.width * raw.height * 4) return;
    if (!(raw.fitX0 >= 0 && raw.fitY0 >= 0 && raw.fitW > 0 && raw.fitH > 0 &&
          raw.fitX0 + raw.fitW <= 1.00001f && raw.fitY0 + raw.fitH <= 1.00001f &&
          xf.cropL + xf.cropR < 1.0f && xf.cropT + xf.cropB < 1.0f)) return;

    FrameFit fit;
    fit.x0 = raw.fitX0;
    fit.y0 = raw.fitY0;
    fit.w = raw.fitW;
    fit.h = raw.fitH;

    WarpMaskToCanvas(raw.rgba.data(), raw.width, raw.height, fit, raw.srcAspect, xf, outW, outH,
                     out.rgba);
    if (out.rgba.empty()) return;
    out.width = outW;
    out.height = outH;
    out.valid = true;
    out.seq = raw.seq;
    out.sourceMs = raw.sourceMs;
    out.generation = raw.generation;
    out.engine = raw.engine;
    out.srcAspect = raw.srcAspect;
}

bool CanUseNativePortraitMask(const PortraitMask& raw, const TransformParams& xf) {
    const bool native448 = raw.engine == MatteEngine::RvmHairHd ||
                           raw.engine == MatteEngine::Rvm50DmlHd ||
                           raw.engine == MatteEngine::Rvm50DmlBal;
    return raw.valid && raw.rawSpace && native448 &&
           raw.width == kRvmWidth && raw.height == kRvmHeight &&
           raw.rgba.size() == (size_t)kRvmWidth * kRvmHeight * 4 &&
           raw.fitX0 == 0.0f && raw.fitY0 == 0.0f && raw.fitW == 1.0f && raw.fitH == 1.0f &&
           !xf.crop43 && xf.FrameIdentity() && xf.zoom <= 1.001f && !xf.flipV && xf.rotation == 0;
}

void PreparePortraitMaskForRender(PortraitMask raw, const TransformParams& xf, int outH,
                                  PortraitMask& out) {
    if (!CanUseNativePortraitMask(raw, xf)) {
        WarpPortraitMaskToCanvas(raw, xf, 512, outH, out);
        return;
    }
    if (xf.mirror) {
        for (int y = 0; y < raw.height; ++y) {
            auto* row = raw.rgba.data() + (size_t)y * raw.width * 4;
            for (int x = 0; x < raw.width / 2; ++x) {
                auto* left = row + x * 4;
                std::swap_ranges(left, left + 4, row + (raw.width - 1 - x) * 4);
            }
        }
    }
    raw.rawSpace = false;
    out = std::move(raw);
}

struct PersonSegmenter::Impl {
    std::string modelDir;
    std::shared_ptr<OrtSharedState> ortState;

    // Fast MediaPipe session (256x144)
    std::unique_ptr<Ort::Session> fastSess;
    std::string fastInName;
    std::string fastOutName;
    bool fastInputNchw = true;
    int fastW = PortraitMask::kDefaultWidth;
    int fastH = PortraitMask::kDefaultHeight;

    // RVM HD Hair session (448x252 / 320x180, lazy-loaded when selected,
    // auto-unloaded when switched to FastMediaPipe or matting disabled)
    // Session construction/destruction must not stall Fast inference. The loader
    // never touches recurrence, frame buffers or the active generation.
    std::shared_ptr<Ort::Session> rvmSess;
    std::shared_ptr<Ort::Session> dmlSess;
    std::thread loader;
    bool wantRvm = false, wantDml = false, loading = false;
    float wantDmlDs = kDml50BalDs;
    float dmlLoadedDs = 0.0f;
    double loadRetryMs = 0;
    bool rvmAvailableOnDisk = false;
    bool dmlAvailableOnDisk = false;
    std::atomic<bool> dmlRuntimeFailed{false};
    std::vector<float> rvmRec[4];
    std::vector<int64_t> rvmRecShape[4];
    std::vector<Ort::Float16_t> dmlRec[4];
    std::vector<int64_t> dmlRecShape[4];
    int lastRvmW = 0, lastRvmH = 0;
    float lastDmlDs = 0.0f;

    std::atomic<int> requestedEngine{0};  // MatteEngine enum value
    std::atomic<float> recentMs{0.0f};
    std::atomic<int> consecutiveFailures{0};  // writes serialized by mu
    std::atomic<int> probeMinimumMs{0};

    // One lock orders reset, enqueue and publication, never inference or scaling.
    std::mutex mu;
    std::condition_variable cv;
    uint64_t generation = 1;
    double retryAfterMs = 0;
    int sourceW = 0, sourceH = 0;
    std::vector<float> pendingInput;
    std::vector<float> submitScratch;  // reusable caller-side staging buffer (zero per-frame alloc)
    uint64_t pendingSeq = 0;
    double pendingSourceMs = 0;
    FrameFit pendingFit;
    bool hasPending = false;
    bool unloadRvmRequested = false;
    bool shrinkArenaPending = false;
    bool busy = false;
    bool stop = false;
    PortraitMask latest;
    bool hasCompleted = false;

    void ResetLocked() {
        ++generation;
        hasPending = hasCompleted = false;
        latest = {};
        sourceW = sourceH = 0;
        recentMs.store(0.0f);
        consecutiveFailures.store(0);
        retryAfterMs = 0;
        cv.notify_all();
    }

    PortraitMask LatestLocked(int maxAgeMs) const {
        if (!latest.valid || stop) return {};
        const double age = NowMs() - latest.sourceMs;
        if (age < 0 || (maxAgeMs > 0 && age >= maxAgeMs)) return {};
        return latest;
    }

    // Worker-owned temporal EMA buffer (used for MediaPipe; RVM has native r1..r4)
    std::vector<float> emaAlpha;
    bool emaPrimed = false;

    // Stats
    mutable std::mutex statsMu;
    std::vector<double> timesMs;
    double fgSum = 0.0;
    int frames = 0;

    std::thread worker;
    std::atomic<bool> ready{false};

    void ResetRvmRecurrent(bool releaseMemory = false) {
        for (int i = 0; i < 4; ++i) {
            if (releaseMemory) {
                std::vector<float>().swap(rvmRec[i]);
            }
            rvmRec[i].assign(1, 0.0f);
            rvmRecShape[i] = {1, 1, 1, 1};
        }
    }

    void ResetDmlRecurrent(bool releaseMemory = false) {
        for (int i = 0; i < 4; ++i) {
            if (releaseMemory) {
                std::vector<Ort::Float16_t>().swap(dmlRec[i]);
            }
            dmlRec[i].assign(1, Ort::Float16_t(0.0f));
            dmlRecShape[i] = {1, 1, 1, 1};
        }
    }

    std::shared_ptr<Ort::Session> LoadRvm() {
        const auto path = NarrowPathToWide(modelDir + "\\rvm_mobilenetv3_fp32.onnx");
        unsigned hw = std::thread::hardware_concurrency();
        if (hw == 0) hw = 4;
        const int rvmThreads = (hw >= 12) ? 4 : ((hw >= 8) ? 3 : 2);
        Ort::SessionOptions opt;
        // Dedicated intra-op pool for CPU RVM so FaceMesh + HandPose never stall matting.
        ort_shared::ConfigureSessionOptions(*ortState, opt, /*useSharedArena=*/true, rvmThreads,
                                            /*useGlobalPool=*/false);
        auto session = std::make_shared<Ort::Session>(*ortState->env, path.c_str(), opt);
        // ONNX also performs lazy setup on first Run. Warm with synthetic zeros
        // before publishing the session. No worker history or live pixels here.
        const auto mem = Ort::MemoryInfo::CreateCpu(OrtArenaAllocator, OrtMemTypeDefault);
        const char* inputs[] = {"src", "r1i", "r2i", "r3i", "r4i", "downsample_ratio"};
        const char* outputs[] = {"fgr", "pha", "r1o", "r2o", "r3o", "r4o"};
        const int64_t frameDims[] = {1,3,kRvmBalHeight,kRvmBalWidth};
        const int64_t unit[] = {1,1,1,1};
        std::vector<float> pixels(3*kRvmBalWidth*kRvmBalHeight,0);
        float zero[4]{}, ratio = kRvmDownsampleRatio;
        std::vector<Ort::Value> tensors;
        tensors.emplace_back(Ort::Value::CreateTensor<float>(mem,pixels.data(),pixels.size(),frameDims,4));
        for (float& z : zero) tensors.emplace_back(Ort::Value::CreateTensor<float>(mem,&z,1,unit,4));
        tensors.emplace_back(Ort::Value::CreateTensor<float>(mem,&ratio,1,unit,1));
        session->Run(Ort::RunOptions{nullptr},inputs,tensors.data(),6,outputs,6);
        Logf("[SEG] RVM-MNv3 CPU ready (downsample=%.2f, dedicated_threads=%d)",
             kRvmDownsampleRatio, rvmThreads);
        return session;
    }

    std::shared_ptr<Ort::Session> LoadRvm50Dml(float ds) {
        const auto path = NarrowPathToWide(modelDir + "\\rvm_resnet50_fp16.onnx");
        Ort::SessionOptions opt;
        opt.SetGraphOptimizationLevel(GraphOptimizationLevel::ORT_ENABLE_ALL);
        opt.DisableMemPattern();
        opt.DisableCpuMemArena();
        opt.SetExecutionMode(ExecutionMode::ORT_SEQUENTIAL);
        opt.AddConfigEntry("session.disable_prepacking", "1");
        opt.AddConfigEntry("session.use_device_allocator_for_initializers", "1");
        opt.AddConfigEntry("session.intra_op.allow_spinning", "0");
        opt.AddConfigEntry("session.inter_op.allow_spinning", "0");
        if (ortState->hasGlobalPool) {
            opt.DisablePerSessionThreads();
        } else {
            opt.SetIntraOpNumThreads(1);
            opt.SetInterOpNumThreads(1);
        }
        opt.AddFreeDimensionOverrideByName("batch_size", 1);
        opt.AppendExecutionProvider("DML", {{"device_id", "0"}});
        auto session = std::make_shared<Ort::Session>(*ortState->env, path.c_str(), opt);

        // Warm 3 synthetic FP16 passes at exact (448x252, ds) so DX12 metacommands
        // compile before publishing the session (zero first-frame stutter).
        // Request only the 5 outputs we use (skip unused 3-channel fgr).
        const auto mem = Ort::MemoryInfo::CreateCpu(OrtArenaAllocator, OrtMemTypeDefault);
        const char* inputs[] = {"src", "r1i", "r2i", "r3i", "r4i", "downsample_ratio"};
        const char* outputs[] = {"pha", "r1o", "r2o", "r3o", "r4o"};
        const int64_t frameDims[] = {1, 3, kDml50Height, kDml50Width};
        const int64_t dsDims[] = {1};
        std::vector<Ort::Float16_t> pixels((size_t)3 * kDml50Width * kDml50Height,
                                           Ort::Float16_t(0.0f));
        std::vector<Ort::Float16_t> rec[4];
        std::vector<int64_t> recShape[4];
        for (int r = 0; r < 4; ++r) {
            rec[r].assign(1, Ort::Float16_t(0.0f));
            recShape[r] = {1, 1, 1, 1};
        }
        float ratio = ds;
        for (int pass = 0; pass < 3; ++pass) {
            std::vector<Ort::Value> tensors;
            tensors.reserve(6);
            tensors.emplace_back(Ort::Value::CreateTensor<Ort::Float16_t>(
                mem, pixels.data(), pixels.size(), frameDims, 4));
            for (int r = 0; r < 4; ++r) {
                tensors.emplace_back(Ort::Value::CreateTensor<Ort::Float16_t>(
                    mem, rec[r].data(), rec[r].size(), recShape[r].data(), recShape[r].size()));
            }
            tensors.emplace_back(Ort::Value::CreateTensor<float>(mem, &ratio, 1, dsDims, 1));
            auto outs = session->Run(Ort::RunOptions{nullptr}, inputs, tensors.data(), 6, outputs, 5);
            for (int r = 0; r < 4; ++r) {
                const auto& info = outs[1 + r].GetTensorTypeAndShapeInfo();
                recShape[r] = info.GetShape();
                const auto* ptr = outs[1 + r].GetTensorData<Ort::Float16_t>();
                rec[r].assign(ptr, ptr + info.GetElementCount());
            }
        }
        // Flush cold one-time protobuf parser & DX12 shader-compiler pages right after warmup.
        ort_shared::TrimWorkingSet();
        Logf("[SEG] RVM-ResNet50 FP16 DirectML ready (%dx%d ds=%.2f)", kDml50Width, kDml50Height,
             ds);
        return session;
    }

    bool DmlSessionMatchesLocked() const {
        if (!wantDml) return !bool(dmlSess);
        return bool(dmlSess) && std::fabs(dmlLoadedDs - wantDmlDs) < 0.01f;
    }

    void LoadLoop() {
        std::unique_lock<std::mutex> lk(mu);
        while (!stop) {
            cv.wait(lk, [&] {
                return stop || wantRvm != bool(rvmSess) || !DmlSessionMatchesLocked();
            });
            if (stop) break;
            loading = true;
            if (!DmlSessionMatchesLocked()) {
                auto oldSession = std::move(dmlSess);
                dmlLoadedDs = 0.0f;
                const bool opening = wantDml && !dmlRuntimeFailed.load();
                const float targetDs = wantDmlDs;
                lk.unlock();
                oldSession.reset();  // release old DX12 session before creating new fixed-ds one
                std::shared_ptr<Ort::Session> session;
                if (opening) {
                    try {
                        session = LoadRvm50Dml(targetDs);
                    } catch (const std::exception& e) {
                        Logf("[SEG] DirectML RVM-ResNet50 unavailable, falling back to CPU: %s",
                             e.what());
                        dmlRuntimeFailed.store(true);
                    }
                } else {
                    ort_shared::TrimWorkingSet();
                    Logf("[SEG] DirectML RVM-ResNet50 released");
                }
                lk.lock();
                if (opening && !session) {
                    wantDml = false;
                } else if (opening && session) {
                    dmlLoadedDs = targetDs;
                }
                dmlSess = std::move(session);
            } else if (wantRvm != bool(rvmSess)) {
                auto session = std::move(rvmSess);
                const bool opening = wantRvm;
                lk.unlock();
                if (opening) {
                    try { session = LoadRvm(); }
                    catch (const std::exception& e) { Logf("[SEG] preload failed: %s", e.what()); }
                } else {
                    session.reset();
                    Logf("[SEG] RVM model released");
                }
                lk.lock();
                if (opening && !session) {
                    loadRetryMs = NowMs() + 4000;
                    wantRvm = false;
                }
                rvmSess = std::move(session);
            }
            loading = false;
            cv.notify_all();
        }
    }

    void RunLoop() {
        auto mem = Ort::MemoryInfo::CreateCpu(OrtArenaAllocator, OrtMemTypeDefault);
        Ort::RunOptions normalRunOpts{nullptr};
        Ort::RunOptions shrinkRunOpts = ort_shared::MakeShrinkRunOptions();
        std::vector<float> localIn;
        std::vector<Ort::Float16_t> dmlInFp16;
        std::vector<float> rawMask;
        std::vector<float> nhwcScratch;
        std::vector<uint8_t> rgbaOut;
        uint64_t historyGeneration = 0;
        uint64_t runCounter = 0;

        const char* fastInNames[1] = {fastInName.c_str()};
        const char* fastOutNames[1] = {fastOutName.c_str()};
        const std::vector<int64_t> fastNchwDims = {1, 3, fastH, fastW};
        const std::vector<int64_t> fastNhwcDims = {1, fastH, fastW, 3};

        const char* rvmInNames[6] = {"src", "r1i", "r2i", "r3i", "r4i", "downsample_ratio"};
        const char* rvmOutNames[6] = {"fgr", "pha", "r1o", "r2o", "r3o", "r4o"};
        const char* dmlOutNames[5] = {"pha", "r1o", "r2o", "r3o", "r4o"};
        float dsVal = kRvmDownsampleRatio;
        const int64_t dsDims[1] = {1};

        for (;;) {
            uint64_t seq = 0, epoch = 0;
            double sourceMs = 0;
            MatteEngine engine = MatteEngine::FastMediaPipe;
            FrameFit fit;
            float srcAspect = 1.0f;
            bool doUnloadRvm = false;
            bool doShrink = false;
            bool haveJob = false;
            {
                std::unique_lock<std::mutex> lk(mu);
                cv.wait(lk, [&] { return stop || hasPending || unloadRvmRequested; });
                if (stop) break;
                if (unloadRvmRequested) {
                    unloadRvmRequested = false;
                    doUnloadRvm = true;
                    if (!hasPending) {
                        std::vector<float>().swap(pendingInput);
                        latest = {};
                        busy = true;
                    }
                }
                if (hasPending) {
                    localIn.swap(pendingInput);
                    engine = (MatteEngine)requestedEngine.load();
                    epoch = generation;
                    seq = pendingSeq;
                    sourceMs = pendingSourceMs;
                    fit = pendingFit;
                    srcAspect = (float)sourceW / (float)sourceH;
                    hasPending = false;
                    doShrink = shrinkArenaPending;
                    shrinkArenaPending = false;
                    haveJob = true;
                    busy = true;
                }
            }

            if (doUnloadRvm && !haveJob) {
                const bool hadHeavy = (lastRvmW != 0) || (lastDmlDs > 0.0f);
                ResetRvmRecurrent(true);
                ResetDmlRecurrent(true);
                lastRvmW = lastRvmH = 0;
                lastDmlDs = 0.0f;
                std::vector<float>().swap(localIn);
                std::vector<Ort::Float16_t>().swap(dmlInFp16);
                std::vector<float>().swap(rawMask);
                std::vector<float>().swap(nhwcScratch);
                std::vector<uint8_t>().swap(rgbaOut);
                std::vector<float>().swap(emaAlpha);
                emaPrimed = false;
                if (hadHeavy && fastSess) {
                    // Run one lightweight 256x144 pass (~1.5 ms) with arena shrinkage
                    // so heavy activation chunks in the shared CPU arena return to Windows.
                    try {
                        std::vector<float> zeroIn((size_t)fastW * fastH * 3, 0.0f);
                        const auto& dims = fastInputNchw ? fastNchwDims : fastNhwcDims;
                        Ort::Value tIn = Ort::Value::CreateTensor<float>(
                            mem, zeroIn.data(), zeroIn.size(), dims.data(), dims.size());
                        fastSess->Run(shrinkRunOpts, fastInNames, &tIn, 1, fastOutNames, 1);
                    } catch (...) {}
                }
                {
                    std::lock_guard<std::mutex> lk(mu);
                    shrinkArenaPending = !hadHeavy;
                    busy = false;
                }
                ort_shared::TrimHeap();
                cv.notify_all();
                continue;
            }
            if (!haveJob) {
                std::lock_guard<std::mutex> lk(mu);
                busy = false;
                cv.notify_all();
                continue;
            }

            const bool wantsRvm = IsRvmEngine(engine);
            const bool wantsDml = IsDmlEngine(engine);
            if (!wantsRvm && lastRvmW) {
                ResetRvmRecurrent(true);
                lastRvmW = lastRvmH = 0;
                doShrink = true;
            }
            if (!wantsDml && lastDmlDs > 0.0f) {
                ResetDmlRecurrent(true);
                lastDmlDs = 0.0f;
                doShrink = true;
            }
            const int w = wantsDml ? kDml50Width : (wantsRvm ? RvmWidthFor(engine) : fastW);
            const int h = wantsDml ? kDml50Height : (wantsRvm ? RvmHeightFor(engine) : fastH);
            const bool downsize = wantsRvm && (w < lastRvmW || h < lastRvmH);
            if (downsize) doShrink = true;
            ++runCounter;
            if (runCounter == 2u || (runCounter % 60u) == 0u) doShrink = true;
            const Ort::RunOptions& runOpts = doShrink ? shrinkRunOpts : normalRunOpts;

            double t0 = NowMs(), dt = 0;
            bool ok = false;
            double fgRatio = 0.0;
            std::string error;
            const char* stage = "inference";
            try {
                if (epoch != historyGeneration) emaPrimed = false;
                if (wantsDml) {
                    stage = "load";
                    const float targetDs = DmlDsFor(engine);
                    std::shared_ptr<Ort::Session> session;
                    {
                        std::unique_lock<std::mutex> lk(mu);
                        if (wantDml && std::fabs(wantDmlDs - targetDs) >= 0.01f) {
                            wantDmlDs = targetDs;
                            cv.notify_all();
                        }
                        cv.wait(lk, [&] {
                            return stop || epoch != generation || !wantDml ||
                                   (dmlSess && std::fabs(dmlLoadedDs - targetDs) < 0.01f);
                        });
                        if (stop || epoch != generation) {
                            busy = false;
                            cv.notify_all();
                            continue;
                        }
                        session = dmlSess;
                    }
                    if (!session) throw std::runtime_error("DirectML RVM-ResNet50 unavailable");
                    stage = "inference";
                    const bool dsChanged = std::fabs(lastDmlDs - targetDs) >= 0.01f;
                    if (epoch != historyGeneration || dsChanged) ResetDmlRecurrent(dsChanged);
                    lastDmlDs = targetDs;
                    t0 = NowMs();  // exclude DX12 compilation from auto-tier timings
                    const size_t pixCount = (size_t)w * h;
                    if (localIn.size() != pixCount * 3)
                        throw std::runtime_error("DirectML RVM input size mismatch");
                    dmlInFp16.resize(localIn.size());
                    for (size_t i = 0; i < localIn.size(); ++i) {
                        dmlInFp16[i] = Ort::Float16_t(localIn[i]);
                    }
                    float dmlDsVal = targetDs;
                    const std::vector<int64_t> srcDims = {1, 3, h, w};
                    std::vector<Ort::Value> ins;
                    ins.reserve(6);
                    ins.push_back(Ort::Value::CreateTensor<Ort::Float16_t>(
                        mem, dmlInFp16.data(), dmlInFp16.size(), srcDims.data(), srcDims.size()));
                    for (int r = 0; r < 4; ++r) {
                        ins.push_back(Ort::Value::CreateTensor<Ort::Float16_t>(
                            mem, dmlRec[r].data(), dmlRec[r].size(), dmlRecShape[r].data(),
                            dmlRecShape[r].size()));
                    }
                    ins.push_back(Ort::Value::CreateTensor<float>(mem, &dmlDsVal, 1, dsDims, 1));

                    auto outs = session->Run(normalRunOpts, rvmInNames, ins.data(), 6, dmlOutNames, 5);
                    if (outs.size() != 5) throw std::runtime_error("missing DirectML RVM output");

                    for (int r = 0; r < 4; ++r) {
                        const auto& rInfo = outs[1 + r].GetTensorTypeAndShapeInfo();
                        dmlRecShape[r] = rInfo.GetShape();
                        const size_t cnt = rInfo.GetElementCount();
                        if (rInfo.GetElementType() != ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT16 ||
                            dmlRecShape[r].size() != 4 || dmlRecShape[r][0] != 1 || !cnt)
                            throw std::runtime_error("invalid DirectML RVM recurrence");
                        const auto* rPtr = outs[1 + r].GetTensorData<Ort::Float16_t>();
                        if (!rPtr) throw std::runtime_error("empty DirectML RVM recurrence");
                        for (size_t i = 0; i < cnt; ++i) {
                            if (rPtr[i].IsNaN() || rPtr[i].IsInfinity())
                                throw std::runtime_error("nonfinite DirectML RVM recurrence");
                        }
                        dmlRec[r].assign(rPtr, rPtr + cnt);
                    }

                    const auto& phaInfo = outs[0].GetTensorTypeAndShapeInfo();
                    const auto shape = phaInfo.GetShape();
                    if (phaInfo.GetElementType() != ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT16 ||
                        shape.size() != 4 || shape[0] != 1 || shape[1] != 1 ||
                        shape[2] != h || shape[3] != w)
                        throw std::runtime_error("invalid DirectML RVM alpha tensor");
                    const auto* pha = outs[0].GetTensorData<Ort::Float16_t>();
                    if (!pha) throw std::runtime_error("empty DirectML RVM alpha");
                    rawMask.resize(pixCount);
                    double fgAccum = 0.0;
                    for (size_t i = 0; i < pixCount; ++i) {
                        if (pha[i].IsNaN() || pha[i].IsInfinity())
                            throw std::runtime_error("nonfinite DirectML RVM alpha");
                        float a = pha[i].ToFloat();
                        if (a < 0.0f) a = 0.0f;
                        if (a > 1.0f) a = 1.0f;
                        rawMask[i] = a;
                        fgAccum += a;
                    }
                    fgRatio = fgAccum / (double)pixCount;
                    ok = true;
                } else if (wantsRvm) {
                    stage = "load";
                    std::shared_ptr<Ort::Session> session;
                    {
                        std::unique_lock<std::mutex> lk(mu);
                        cv.wait(lk, [&] { return stop || epoch != generation || !wantRvm || rvmSess; });
                        if (stop || epoch != generation) {
                            busy = false;
                            cv.notify_all();
                            continue;
                        }
                        session = rvmSess;
                    }
                    if (!session) throw std::runtime_error("RVM unavailable");
                    stage = "inference";
                    if (epoch != historyGeneration || downsize) ResetRvmRecurrent(downsize);
                    lastRvmW = w;
                    lastRvmH = h;
                    t0 = NowMs();  // exclude lazy loading from auto-tier timings
                    const std::vector<int64_t> srcDims = {1, 3, h, w};
                    std::vector<Ort::Value> ins;
                    ins.reserve(6);
                    ins.push_back(Ort::Value::CreateTensor<float>(
                        mem, localIn.data(), localIn.size(), srcDims.data(), srcDims.size()));
                    for (int r = 0; r < 4; ++r) {
                        ins.push_back(Ort::Value::CreateTensor<float>(
                            mem, rvmRec[r].data(), rvmRec[r].size(), rvmRecShape[r].data(),
                            rvmRecShape[r].size()));
                    }
                    ins.push_back(Ort::Value::CreateTensor<float>(mem, &dsVal, 1, dsDims, 1));

                    auto outs = session->Run(runOpts, rvmInNames, ins.data(), 6, rvmOutNames, 6);
                    if (outs.size() != 6) throw std::runtime_error("missing RVM output");

                    // Never carry a bad recurrent tensor into an otherwise valid next frame.
                    for (int r = 0; r < 4; ++r) {
                        const auto& rInfo = outs[2 + r].GetTensorTypeAndShapeInfo();
                        rvmRecShape[r] = rInfo.GetShape();
                        const size_t cnt = rInfo.GetElementCount();
                        if (rInfo.GetElementType() != ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT ||
                            rvmRecShape[r].size() != 4 || rvmRecShape[r][0] != 1 || !cnt)
                            throw std::runtime_error("invalid RVM recurrence");
                        const float* rPtr = outs[2 + r].GetTensorData<float>();
                        if (!rPtr || !std::all_of(rPtr, rPtr + cnt, [](float f) { return std::isfinite(f); }))
                            throw std::runtime_error("invalid RVM recurrent values");
                        rvmRec[r].assign(rPtr, rPtr + cnt);
                    }

                    const auto& phaInfo = outs[1].GetTensorTypeAndShapeInfo();
                    const size_t pixCount = (size_t)w * h;
                    const auto shape = phaInfo.GetShape();
                    if (phaInfo.GetElementType() != ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT ||
                        shape.size() != 4 || shape[0] != 1 || shape[1] != 1 ||
                        shape[2] != h || shape[3] != w)
                        throw std::runtime_error("invalid RVM alpha tensor");
                    const float* pha = outs[1].GetTensorData<float>();
                    if (!pha) throw std::runtime_error("empty RVM alpha");
                    rawMask.resize(pixCount);
                    double fgAccum = 0.0;
                    for (size_t i = 0; i < pixCount; ++i) {
                        float a = pha[i];
                        if (!std::isfinite(a)) throw std::runtime_error("nonfinite RVM alpha");
                        if (a < 0.0f) a = 0.0f;
                        if (a > 1.0f) a = 1.0f;
                        rawMask[i] = a;
                        fgAccum += a;
                    }
                    fgRatio = fgAccum / (double)pixCount;
                    ok = true;
                } else if (fastSess) {
                    float* tensorPtr = localIn.data();
                    const std::vector<int64_t>* dimsPtr = &fastNchwDims;
                    if (!fastInputNchw) {
                        const size_t n = (size_t)fastW * fastH;
                        nhwcScratch.resize(n * 3);
                        const float* rp = localIn.data();
                        const float* gp = localIn.data() + n;
                        const float* bp = localIn.data() + n * 2;
                        for (size_t i = 0; i < n; ++i) {
                            nhwcScratch[i * 3 + 0] = rp[i];
                            nhwcScratch[i * 3 + 1] = gp[i];
                            nhwcScratch[i * 3 + 2] = bp[i];
                        }
                        tensorPtr = nhwcScratch.data();
                        dimsPtr = &fastNhwcDims;
                    }

                    Ort::Value inTensor = Ort::Value::CreateTensor<float>(
                        mem, tensorPtr, (size_t)fastW * fastH * 3, dimsPtr->data(),
                        dimsPtr->size());
                    auto outs = fastSess->Run(runOpts, fastInNames, &inTensor, 1, fastOutNames, 1);

                    if (outs.empty()) throw std::runtime_error("missing MediaPipe output");
                    const auto& info = outs[0].GetTensorTypeAndShapeInfo();
                    if (info.GetElementType() != ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT)
                        throw std::runtime_error("invalid MediaPipe alpha type");
                    const size_t total = info.GetElementCount();
                    const float* raw = outs[0].GetTensorData<float>();
                    const size_t pixCount = (size_t)fastW * fastH;

                    if (raw && (total == pixCount || total == pixCount * 2)) {
                        const bool twoCh = (total == pixCount * 2);
                        if (emaAlpha.size() != pixCount) {
                            emaAlpha.assign(pixCount, 0.0f);
                            emaPrimed = false;
                        }
                        double fgAccum = 0.0;
                        for (size_t i = 0; i < pixCount; ++i) {
                            float a = twoCh ? raw[i * 2 + 1] : raw[i];
                            if (!std::isfinite(a)) throw std::runtime_error("nonfinite MediaPipe alpha");
                            if (a < 0.0f) a = 0.0f;
                            if (a > 1.0f) a = 1.0f;

                            float sm = a;
                            if (emaPrimed) {
                                const float prev = emaAlpha[i];
                                const float diff = std::fabs(a - prev);
                                const float blend = std::min(1.0f, 0.58f + diff * 1.85f);
                                sm = prev + blend * (a - prev);
                            }
                            emaAlpha[i] = sm;
                            fgAccum += sm;
                        }
                        rawMask = emaAlpha;  // raw-space alpha; canvas warp is applied below
                        emaPrimed = true;
                        fgRatio = fgAccum / (double)pixCount;
                        ok = true;
                    }
                }
                if (!ok || !std::isfinite(fgRatio)) throw std::runtime_error("invalid mask output");
                const int probeMs = probeMinimumMs.load();
                if (probeMs > 0) {
                    const double remaining = probeMs - (NowMs() - t0);
                    if (remaining > 0) std::this_thread::sleep_for(std::chrono::duration<double, std::milli>(remaining));
                }
                dt = NowMs() - t0;

                // Publish the RAW-space matte. Warping it onto the canvas happens
                // in the render loop with the CURRENT frame transform, otherwise
                // the matte would trail the picture by one frame while dragging.
                rgbaOut.assign((size_t)w * h * 4, 255);
                for (size_t i = 0; i < (size_t)w * h; ++i) {
                    const uint8_t q = (uint8_t)std::max(
                        0, std::min(255, (int)(rawMask[i] * 255.0f + 0.5f)));
                    uint8_t* p = rgbaOut.data() + i * 4;
                    p[0] = p[1] = p[2] = q;
                }
            } catch (const std::exception& e) {
                ok = false;
                error = e.what();
            } catch (...) {
                ok = false;
                error = "unknown exception";
            }
            historyGeneration = ok ? epoch : 0;  // discard partially written recurrence on error

            int failures = 0, retryMs = 0;
            {
                std::lock_guard<std::mutex> lk(mu);
                if (!stop && generation == epoch) {
                    // A failed attempt completes the wait too, but must not leave
                    // the previous silhouette active or refresh its timestamp.
                    hasCompleted = true;
                    latest.valid = ok;
                    latest.seq = seq;
                    latest.sourceMs = sourceMs;
                    latest.generation = epoch;
                    latest.engine = engine;
                    failures = consecutiveFailures.load();
                    if (!ok) {
                        if (failures < std::numeric_limits<int>::max()) ++failures;
                        retryMs = 250 << std::min(failures - 1, 4);
                        retryAfterMs = NowMs() + retryMs;
                        // Discard a frame queued during Run; only retry on a fresh input.
                        hasPending = false;
                        consecutiveFailures.store(failures);
                    } else {
                        retryAfterMs = 0;
                        if (failures) consecutiveFailures.store(0);
                        latest.width = w;
                        latest.height = h;
                        latest.rgba.swap(rgbaOut);
                        latest.rawSpace = true;
                        latest.fitX0 = fit.x0;
                        latest.fitY0 = fit.y0;
                        latest.fitW = fit.w;
                        latest.fitH = fit.h;
                        latest.srcAspect = srcAspect;
                        const float prevMs = recentMs.load();
                        recentMs.store(prevMs <= 0.01f ? (float)dt : prevMs * 0.8f + (float)dt * 0.2f);
                        std::lock_guard<std::mutex> statsLock(statsMu);
                        ++frames;
                        fgSum += fgRatio;
                        if (timesMs.size() < 4096) timesMs.push_back(dt);
                    }
                }
                busy = false;
            }
            cv.notify_all();
            if (failures && ok) {
                Logf("[SEG] engine=%d recovered after %d failures", (int)engine, failures);
            } else if (failures && (failures <= 5 || failures % 15 == 0)) {
                Logf("[SEG] engine=%d %s failed (%d consecutive, retry in %d ms): %s",
                     (int)engine, stage, failures, retryMs, error.c_str());
            }
        }
    }
};

PersonSegmenter::PersonSegmenter() = default;
PersonSegmenter::~PersonSegmenter() { Shutdown(); }

bool PersonSegmenter::Init(const std::string& modelDir, std::string& err) {
    Shutdown();

    const std::string fastPath = modelDir + "\\selfie_segmentation_landscape.onnx";
    const std::wstring wFastPath = NarrowPathToWide(fastPath);
    if (GetFileAttributesW(wFastPath.c_str()) == INVALID_FILE_ATTRIBUTES) {
        err = "missing portrait matting model: " + fastPath;
        return false;
    }

    auto impl = std::make_unique<Impl>();
    impl->modelDir = modelDir;
    const std::wstring wRvmPath = NarrowPathToWide(modelDir + "\\rvm_mobilenetv3_fp32.onnx");
    impl->rvmAvailableOnDisk = (GetFileAttributesW(wRvmPath.c_str()) != INVALID_FILE_ATTRIBUTES);
    const std::wstring wDmlPath = NarrowPathToWide(modelDir + "\\rvm_resnet50_fp16.onnx");
    impl->dmlAvailableOnDisk = (GetFileAttributesW(wDmlPath.c_str()) != INVALID_FILE_ATTRIBUTES);

    try {
        impl->ortState = ort_shared::Acquire(err);
        if (!impl->ortState || !impl->ortState->env) return false;
        unsigned hw = std::thread::hardware_concurrency();
        if (hw == 0) hw = 4;
        const int fastThreads = (hw >= 8) ? 3 : 2;
        Ort::SessionOptions opt;
        ort_shared::ConfigureSessionOptions(*impl->ortState, opt, /*useSharedArena=*/true,
                                            fastThreads);

        impl->fastSess = std::make_unique<Ort::Session>(*impl->ortState->env, wFastPath.c_str(), opt);
        Ort::AllocatorWithDefaultOptions alloc;
        impl->fastInName = impl->fastSess->GetInputNameAllocated(0, alloc).get();
        impl->fastOutName = impl->fastSess->GetOutputNameAllocated(0, alloc).get();

        auto shape = impl->fastSess->GetInputTypeInfo(0).GetTensorTypeAndShapeInfo().GetShape();
        if (shape.size() == 4) {
            if (shape[1] == 3) {
                impl->fastInputNchw = true;
                if (shape[2] > 0) impl->fastH = (int)shape[2];
                if (shape[3] > 0) impl->fastW = (int)shape[3];
            } else if (shape[3] == 3) {
                impl->fastInputNchw = false;
                if (shape[1] > 0) impl->fastH = (int)shape[1];
                if (shape[2] > 0) impl->fastW = (int)shape[2];
            }
        }
    } catch (const std::exception& e) {
        err = std::string("failed to load portrait matting model: ") + e.what();
        return false;
    }

    impl_ = std::move(impl);
    try {
        if (impl_->rvmAvailableOnDisk || impl_->dmlAvailableOnDisk)
            impl_->loader = std::thread([p = impl_.get()] { p->LoadLoop(); });
        impl_->worker = std::thread([p = impl_.get()] { p->RunLoop(); });
    } catch (const std::exception& e) {
        err = e.what();
        Shutdown();
        return false;
    }
    impl_->ready.store(true);
    Logf("[SEG] ready (%s %dx%d %s, rvm50_dml=%s, rvm_cpu=%s)", impl_->fastInName.c_str(),
         impl_->fastW, impl_->fastH, impl_->fastInputNchw ? "NCHW" : "NHWC",
         impl_->dmlAvailableOnDisk ? "available" : "missing",
         impl_->rvmAvailableOnDisk ? "available" : "missing");
    return true;
}

void PersonSegmenter::Shutdown() {
    if (!impl_) return;
    impl_->ready.store(false);
    {
        std::lock_guard<std::mutex> lk(impl_->mu);
        impl_->stop = true;
        impl_->ResetLocked();
    }
    if (impl_->worker.joinable()) impl_->worker.join();
    if (impl_->loader.joinable()) impl_->loader.join();
    impl_->dmlSess.reset();
    impl_->rvmSess.reset();
    impl_->fastSess.reset();
    impl_->ortState.reset();
    impl_.reset();
    ort_shared::TrimHeap();
}

bool PersonSegmenter::Ready() const {
    return impl_ && impl_->ready.load();
}

bool PersonSegmenter::HasRvmModel() const {
    return impl_ && impl_->rvmAvailableOnDisk;
}

bool PersonSegmenter::HasRvm50DmlModel() const {
    return impl_ && impl_->dmlAvailableOnDisk && !impl_->dmlRuntimeFailed.load();
}

bool PersonSegmenter::PreloadRvm() {
    if (!HasRvmModel()) return false;
    std::lock_guard<std::mutex> lk(impl_->mu);
    if (impl_->stop || NowMs() < impl_->loadRetryMs) return false;
    if (!impl_->wantRvm) {
        impl_->wantRvm = true;
        impl_->cv.notify_all();
    }
    return bool(impl_->rvmSess);
}

bool PersonSegmenter::PreloadRvm50Dml(MatteEngine target) {
    if (!HasRvm50DmlModel()) return false;
    const float ds = DmlDsFor(target);
    std::lock_guard<std::mutex> lk(impl_->mu);
    if (impl_->stop || impl_->dmlRuntimeFailed.load()) return false;
    if (!impl_->wantDml || std::fabs(impl_->wantDmlDs - ds) >= 0.01f) {
        impl_->wantDml = true;
        impl_->wantDmlDs = ds;
        impl_->cv.notify_all();
    }
    return bool(impl_->dmlSess) && std::fabs(impl_->dmlLoadedDs - ds) < 0.01f;
}

MatteEngine PersonSegmenter::LiveTarget(MatteEngine desired) {
    if (IsDmlEngine(desired)) {
        if (!PreloadRvm50Dml(desired)) {
            if (HasRvmModel() && PreloadRvm()) return MatteEngine::RvmHairHd;
            return MatteEngine::FastMediaPipe;
        }
        const auto current = Engine();
        if (impl_ && !IsRvmEngine(current)) {
            std::lock_guard<std::mutex> lk(impl_->mu);
            if (impl_->wantRvm) {
                impl_->wantRvm = false;
                impl_->cv.notify_all();
            }
        }
        return current != desired && IsBusy() ? current : desired;
    }
    if (IsRvmEngine(desired)) {
        if (!PreloadRvm()) return MatteEngine::FastMediaPipe;
        const auto current = Engine();
        if (impl_ && !IsDmlEngine(current)) {
            std::lock_guard<std::mutex> lk(impl_->mu);
            if (impl_->wantDml) {
                impl_->wantDml = false;
                impl_->cv.notify_all();
            }
        }
        return current != desired && IsBusy() ? current : desired;
    }
    if (impl_ && Engine() == MatteEngine::FastMediaPipe) {
        std::lock_guard<std::mutex> lk(impl_->mu);
        if (impl_->wantRvm || impl_->wantDml) {
            impl_->wantRvm = false;
            impl_->wantDml = false;
            impl_->cv.notify_all();
        }
    }
    return desired;
}

void PersonSegmenter::SetEngine(MatteEngine engine) {
    if (!impl_) return;
    std::lock_guard<std::mutex> lk(impl_->mu);
    if (impl_->requestedEngine.exchange((int)engine) != (int)engine) {
        impl_->wantRvm = IsRvmEngine(engine) && impl_->rvmAvailableOnDisk &&
                         NowMs() >= impl_->loadRetryMs;
        impl_->wantDml = IsDmlEngine(engine) && impl_->dmlAvailableOnDisk &&
                         !impl_->dmlRuntimeFailed.load();
        if (impl_->wantDml) impl_->wantDmlDs = DmlDsFor(engine);
        impl_->ResetLocked();
    }
}

void PersonSegmenter::ReleaseHeavyResources() {
    if (!impl_) return;
    std::lock_guard<std::mutex> lk(impl_->mu);
    if (impl_->stop) return;
    std::vector<float>().swap(impl_->submitScratch);
    impl_->ResetLocked();
    impl_->wantRvm = false;
    impl_->wantDml = false;
    impl_->unloadRvmRequested = true;
    impl_->cv.notify_all();
}

MatteEngine PersonSegmenter::Engine() const {
    if (!impl_) return MatteEngine::FastMediaPipe;
    return (MatteEngine)impl_->requestedEngine.load();
}

bool PersonSegmenter::IsBusy() const {
    if (!impl_) return false;
    std::lock_guard<std::mutex> lk(impl_->mu);
    return impl_->busy || impl_->hasPending;
}

float PersonSegmenter::RecentMs() const {
    return impl_ ? impl_->recentMs.load() : 0.0f;
}

int PersonSegmenter::ConsecutiveFailures() const {
    return impl_ ? impl_->consecutiveFailures.load() : 0;
}

void PersonSegmenter::ResetTemporal() {
    if (!impl_) return;
    std::lock_guard<std::mutex> lk(impl_->mu);
    impl_->ResetLocked();
}

bool PersonSegmenter::Submit(const uint8_t* bgra, int width, int height, int stride, uint64_t seq,
                             const TransformParams& xf, double sourceMs) {
    if (!impl_ || !bgra || width <= 0 || height <= 0 || stride / 4 < width) return false;
    if (sourceMs == 0) sourceMs = NowMs();
    if (!std::isfinite(sourceMs)) return false;
    uint64_t epoch;
    MatteEngine eng;
    bool rvm, dml;
    std::vector<float> scratch;
    {
        std::lock_guard<std::mutex> lk(impl_->mu);
        if (impl_->stop) return false;
        if (impl_->sourceW && (width != impl_->sourceW || height != impl_->sourceH))
            impl_->ResetLocked();
        if (impl_->retryAfterMs && NowMs() < impl_->retryAfterMs) return false;
        impl_->sourceW = width;
        impl_->sourceH = height;
        epoch = impl_->generation;
        eng = Engine();
        rvm = IsRvmEngine(eng);
        dml = IsDmlEngine(eng);
        if (rvm && !impl_->rvmAvailableOnDisk) return false;
        if (dml && (!impl_->dmlAvailableOnDisk || impl_->dmlRuntimeFailed.load())) return false;
        if (rvm && !impl_->wantRvm && NowMs() >= impl_->loadRetryMs) {
            impl_->wantRvm = true;
            impl_->cv.notify_all();
        }
        if (dml && (!impl_->wantDml || std::fabs(impl_->wantDmlDs - DmlDsFor(eng)) >= 0.01f)) {
            impl_->wantDml = true;
            impl_->wantDmlDs = DmlDsFor(eng);
            impl_->cv.notify_all();
        }
        // Own the buffer while scaling; ReleaseHeavyResources may reset concurrently.
        scratch.swap(impl_->submitScratch);
    }
    const int dstW = dml ? kDml50Width : (rvm ? RvmWidthFor(eng) : impl_->fastW);
    const int dstH = dml ? kDml50Height : (rvm ? RvmHeightFor(eng) : impl_->fastH);

    const FrameFit fit = ComputeFit(width, height, dstW, dstH);
    SampleRawPlanarRgb(bgra, width, height, stride, fit, dstW, dstH, scratch);

    // The transform is applied to the OUTPUT matte (WarpPortraitMaskToCanvas) with
    // the current frame's parameters, never to what the model sees.
    (void)xf;

    {
        std::lock_guard<std::mutex> lk(impl_->mu);
        // An earlier Run may have failed while this frame was being scaled.
        if (impl_->stop || epoch != impl_->generation ||
            (impl_->retryAfterMs && NowMs() < impl_->retryAfterMs)) return false;
        impl_->pendingInput.swap(scratch);
        impl_->submitScratch.swap(scratch);
        impl_->pendingSeq = seq;
        impl_->pendingSourceMs = sourceMs;
        impl_->pendingFit = fit;
        impl_->hasPending = true;
    }
    impl_->cv.notify_all();
    return true;
}

PortraitMask PersonSegmenter::Latest() const {
    return WaitLatest(0, 0);
}

PortraitMask PersonSegmenter::LatestFresh(int maxAgeMs) const {
    return maxAgeMs > 0 ? WaitLatest(0, 0, maxAgeMs) : PortraitMask{};
}

PortraitMask PersonSegmenter::WaitLatest(uint64_t targetSeq, int maxWaitMs, int maxAgeMs) const {
    if (!impl_) return {};
    std::unique_lock<std::mutex> lk(impl_->mu);
    if (maxWaitMs > 0) {
        const uint64_t epoch = impl_->generation;
        impl_->cv.wait_for(lk, std::chrono::milliseconds(maxWaitMs), [&] {
            return impl_->stop || epoch != impl_->generation ||
                   (impl_->hasCompleted && impl_->latest.seq >= targetSeq) ||
                   (!impl_->busy && !impl_->hasPending);
        });
        if (epoch != impl_->generation) return {};
    }
    return impl_->LatestLocked(maxAgeMs);
}

void PersonSegmenter::SetProbeMinimumMs(int ms) {
    if (impl_) impl_->probeMinimumMs.store(std::clamp(ms, 0, 500));
}

void PersonSegmenter::WaitIdle() {
    if (!impl_) return;
    std::unique_lock<std::mutex> lk(impl_->mu);
    impl_->cv.wait(lk, [&] { return !impl_->hasPending && !impl_->busy &&
                                    !impl_->loading && impl_->wantRvm == bool(impl_->rvmSess) &&
                                    impl_->DmlSessionMatchesLocked() &&
                                    !impl_->unloadRvmRequested; });
}

PersonSegmenter::Stats PersonSegmenter::TakeStats() {
    Stats s;
    if (!impl_) return s;
    std::lock_guard<std::mutex> lk(impl_->statsMu);
    s.frames = impl_->frames;
    if (impl_->frames > 0) {
        s.avgFgRatio = impl_->fgSum / (double)impl_->frames;
    }
    if (!impl_->timesMs.empty()) {
        double sum = 0.0;
        for (double v : impl_->timesMs) sum += v;
        s.avgMs = sum / (double)impl_->timesMs.size();
        std::sort(impl_->timesMs.begin(), impl_->timesMs.end());
        s.maxMs = impl_->timesMs.back();
        const size_t p95Idx = (size_t)(impl_->timesMs.size() * 0.95);
        s.p95Ms = impl_->timesMs[std::min(p95Idx, impl_->timesMs.size() - 1)];
    }
    impl_->frames = 0;
    impl_->fgSum = 0.0;
    impl_->timesMs.clear();
    return s;
}
