// ------------------------------------------------------------------
// face_tracker.cc
//
// Threading contract:
//   Submit()  - called by the capture/render thread, copies one BGRA frame
//               into a single slot and wakes the worker. If the worker is
//               still busy the previous pending frame is replaced, so a slow
//               inference can never build a queue (no unbounded latency).
//   Latest()  - called by the render thread, returns the last smoothed
//               snapshot. Never blocks on inference.
//
// Every coordinate published is normalised to the full frame, so consumers
// do not need to know about the letterbox / ROI maths.
// ------------------------------------------------------------------
#include "face/face_tracker.h"

#ifndef NOMINMAX
#define NOMINMAX  // std::min/std::max next to windows.h
#endif
#include <windows.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <thread>
#include <vector>

#include "onnxruntime_cxx_api.h"

#include "face/ort_shared_env.h"
#include "log.h"

namespace {

// Converts a narrow path (either UTF-8 or system ANSI from GetModuleFileNameA)
// into UTF-16 so non-ASCII folders like "Desktop\清颜相机" resolve properly.
std::wstring NarrowPathToWide(const std::string& s) {
    if (s.empty()) return {};
    int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s.c_str(), (int)s.size(), nullptr, 0);
    UINT cp = CP_UTF8;
    if (n <= 0) {
        cp = CP_ACP;
        n = MultiByteToWideChar(CP_ACP, 0, s.c_str(), (int)s.size(), nullptr, 0);
    }
    if (n <= 0) return std::wstring(s.begin(), s.end());
    std::wstring w(n, L'\0');
    MultiByteToWideChar(cp, 0, s.c_str(), (int)s.size(), w.data(), n);
    return w;
}

constexpr float kScoreThreshold = 0.45f;
constexpr double kMaxAgeMs = 520.0;  // allow graceful hold + smooth fade-out on brief half-face misses
constexpr uint64_t kMaxLagFrames = 16;

double NowMs() {
    using namespace std::chrono;
    return duration<double, std::milli>(steady_clock::now().time_since_epoch()).count();
}

struct MeshCrop {
    float x, y;
    int side;
};

MeshCrop MakeCrop(float x, float y, float bw, float bh, int w, int h) {
    const float side = std::max(bw * w, bh * h) * 1.5f;
    const int size = (int)std::lround(std::max(48.0f, std::min((float)std::max(w, h), side)));
    return {(x + bw * 0.5f) * w - size * 0.5f, (y + bh * 0.5f) * h - size * 0.5f, size};
}

// The slot owns source pixels. Keep full-frame geometry even when only a native
// resolution crop (or a 640px-wide full-frame downscale for YuNet) was copied.
struct InputFrame {
    std::vector<uint8_t> pixels;
    // Small full-frame copy for the palm detector: hand cover must be judged
    // on the whole frame, never on a face-ROI crop that may cut the hand off.
    std::vector<uint8_t> palmPixels;
    int palmCols = 0, palmRows = 0;
    int w = 0, h = 0, left = 0, top = 0, cols = 0, rows = 0;
    bool isFullFrame = false;
    bool downscaled = false;
    uint64_t seq = 0;
    double sourceMs = 0;

    void BuildPalm(const uint8_t* src, int width, int height, int stride) {
        const int pw = std::min(width, 320);
        const int ph = std::max(1, (int)std::lround((double)height * pw / (double)width));
        palmCols = pw;
        palmRows = ph;
        palmPixels.resize((size_t)pw * ph * 4);
        const float sx = (float)width / (float)pw;
        const float sy = (float)height / (float)ph;
        for (int y = 0; y < ph; ++y) {
            const int srcY = std::min(height - 1, (int)((y + 0.5f) * sy));
            const uint8_t* sRow = src + (size_t)srcY * stride;
            uint8_t* dRow = palmPixels.data() + (size_t)y * pw * 4;
            for (int x = 0; x < pw; ++x) {
                const int srcX = std::min(width - 1, (int)((x + 0.5f) * sx));
                std::memcpy(dRow + (size_t)x * 4, sRow + (size_t)srcX * 4, 4);
            }
        }
    }

    void Copy(const uint8_t* src, int width, int height, int stride, const MeshCrop& crop,
              bool needPalm) {
        w = width;
        h = height;
        if (needPalm) {
            BuildPalm(src, width, height, stride);
        } else {
            palmCols = palmRows = 0;
        }
        if (crop.side > 0) {
            isFullFrame = false;
            downscaled = false;
            left = std::clamp((int)std::floor(crop.x) - 1, 0, w - 1);
            top = std::clamp((int)std::floor(crop.y) - 1, 0, h - 1);
            cols = std::clamp((int)std::ceil(crop.x + crop.side) + 1, left + 1, w) - left;
            rows = std::clamp((int)std::ceil(crop.y + crop.side) + 1, top + 1, h) - top;
            const size_t pitch = (size_t)cols * 4;
            const size_t bytes = pitch * rows;
            if (bytes <= 1536u * 1024u && pixels.capacity() > 3u * 1024u * 1024u) {
                std::vector<uint8_t>().swap(pixels);
            }
            if (pixels.size() < bytes) pixels.resize(bytes);
            src += (size_t)top * stride + (size_t)left * 4;
            if (pitch == (size_t)stride) {
                std::memcpy(pixels.data(), src, bytes);
            } else {
                for (int y = 0; y < rows; ++y)
                    std::memcpy(pixels.data() + y * pitch, src + (size_t)y * stride, pitch);
            }
            return;
        }

        // Full-frame acquisition for YuNet (640x640) + initial FaceMesh (192x192):
        // downscale >640px inputs to 640px wide (~0.9 MB instead of 8.3 MB!) so
        // FaceTracker never holds two 8.3 MB 1080p buffers in RAM.
        isFullFrame = true;
        left = top = 0;
        if (w > 640) {
            downscaled = true;
            cols = 640;
            rows = std::max(1, (int)std::lround((double)h * 640.0 / (double)w));
            const size_t bytes = (size_t)cols * (size_t)rows * 4;
            if (pixels.capacity() > 3u * 1024u * 1024u) std::vector<uint8_t>().swap(pixels);
            pixels.resize(bytes);
            const float sx = (float)w / (float)cols;
            const float sy = (float)h / (float)rows;
            for (int y = 0; y < rows; ++y) {
                const int srcY = std::min(h - 1, (int)((y + 0.5f) * sy));
                const uint8_t* sRow = src + (size_t)srcY * stride;
                uint8_t* dRow = pixels.data() + (size_t)y * cols * 4;
                for (int x = 0; x < cols; ++x) {
                    const int srcX = std::min(w - 1, (int)((x + 0.5f) * sx));
                    std::memcpy(dRow + (size_t)x * 4, sRow + (size_t)srcX * 4, 4);
                }
            }
        } else {
            downscaled = false;
            cols = w;
            rows = h;
            const size_t pitch = (size_t)cols * 4;
            const size_t bytes = pitch * rows;
            if (pixels.size() < bytes) pixels.resize(bytes);
            if (pitch == (size_t)stride) {
                std::memcpy(pixels.data(), src, bytes);
            } else {
                for (int y = 0; y < rows; ++y)
                    std::memcpy(pixels.data() + y * pitch, src + (size_t)y * stride, pitch);
            }
        }
    }
};

struct Snapshot {
    FaceLandmarks face;
    int w = 0, h = 0;

    bool Fresh(int width, int height, uint64_t seq, double now) const {
        return face.valid && w == width && h == height && seq >= face.seq &&
               seq - face.seq <= kMaxLagFrames && now >= face.sourceMs &&
               now - face.sourceMs <= kMaxAgeMs;
    }
};

// One-Euro filter: ultra-stable when sitting still (low minCutoff suppresses
// low-light / glasses micro-jitter), while high beta opens cutoff immediately
// on head turns or blinks for near-zero lag.
struct OneEuro {
    float minCutoff = 1.6f;
    float beta = 32.0f;
    float dCutoff = 1.5f;
    float xPrev = 0.0f;
    float dxPrev = 0.0f;
    double tPrev = 0.0;
    bool primed = false;

    static float Alpha(float cutoff, float dt) {
        const float tau = 1.0f / (2.0f * 3.14159265f * cutoff);
        return 1.0f / (1.0f + tau / dt);
    }

    void Reset() { primed = false; }

    float Filter(float x, double t, float motionAlpha, float cutoffScale = 1.0f,
                 float betaScale = 1.0f) {
        if (!primed) {
            primed = true;
            xPrev = x;
            dxPrev = 0.0f;
            tPrev = t;
            return x;
        }
        float dt = (float)((t - tPrev) / 1000.0);
        tPrev = t;
        if (dt <= 0.0f || dt > 0.5f) dt = 1.0f / 30.0f;  // stale or first tick
        const float dx = (x - xPrev) / dt;
        const float aD = Alpha(dCutoff, dt);
        const float dxHat = aD * dx + (1.0f - aD) * dxPrev;
        dxPrev = dxHat;
        const float cutoff = minCutoff * cutoffScale + (beta * betaScale) * std::fabs(dxHat);
        const float a = std::max(motionAlpha, Alpha(cutoff, dt));
        const float xHat = a * x + (1.0f - a) * xPrev;
        xPrev = xHat;
        return xHat;
    }
};

struct FaceBox {
    float x = 0, y = 0, w = 0, h = 0;
    float score = 0;
    // YuNet's own 5 landmarks (eyeL, eyeR, nose, mouthL, mouthR), normalised to
    // the 640x640 input. Used to build a face-aligned crop for FaceMesh.
    float kps[10] = {0};
};

}  // namespace

struct FaceTracker::Impl {
    std::shared_ptr<OrtSharedState> ortState;
    Ort::SessionOptions detOpts;
    Ort::SessionOptions meshOpts;
    Ort::SessionOptions palmOpts;
    Ort::SessionOptions handOpts;
    std::unique_ptr<Ort::Session> det;
    std::unique_ptr<Ort::Session> mesh;
    std::unique_ptr<Ort::Session> palm;
    std::unique_ptr<Ort::Session> hand;
    std::vector<std::string> palmInNames, palmOutNames;
    std::vector<std::string> handInNames, handOutNames;
    std::vector<int64_t> palmInShape, handInShape;
    int palmW = 192, palmH = 192;
    int handW = 224, handH = 224;
    std::vector<float> palmBuf;
    std::vector<float> handBuf;
    std::atomic<bool> handEnabled{true};

    struct PalmCand {
        float x1, y1, x2, y2;       // normalised [0..1] box (for NMS & mouth proximity)
        float cx, cy, bw, bh;       // in palmPixels pixel coords
        float k0x, k0y, k2x, k2y;   // wrist & middle-MCP in palmPixels pixel coords
        float score;
    };
    std::vector<PalmCand> palms;
    uint64_t handFrame = 0;
    int handEnterStreak = 0;
    int handMissStreak = 0;
    bool lastHandLogged = false;

    // Two-stage MediaPipe hand-over-mouth occlusion:
    //   Stage 1: palm_detection_mediapipe_2023feb.onnx (192x192) proposes candidates
    //            near the mouth (high recall, ~13 ms every 2nd frame when idle).
    //   Stage 2: handpose_estimation_mediapipe_2023feb.onnx (224x224, ~7.7 ms) runs
    //            ONLY on candidates near the mouth, verifies true hand presence
    //            (rejecting 100% of chin/cheek false positives), and outputs exact
    //            21 finger/palm keypoints for pixel-level local masking.
    void DetectAndVerifyHand(const uint8_t* bgra, int iw, int ih, int stride,
                             const FaceLandmarks& face, bool& outHasHand,
                             float& outPalmScore, float& outPresence,
                             std::array<float, FaceLandmarks::kHandKeypoints * 2>& outPts) {
        outHasHand = false;
        outPalmScore = 0.0f;
        outPresence = 0.0f;
        palms.clear();
        if (!palm || !hand || !face.valid || iw < 8 || ih < 8 ||
            palmW != 192 || palmH != 192 || handW != 224 || handH != 224) return;

        // Compute mouth bounding box in normalised [0..1] coords.
        static constexpr int mIds[] = {61, 291, 0, 17, 37, 267, 84, 314, 13, 14};
        float mMinX = 1e9f, mMinY = 1e9f, mMaxX = -1e9f, mMaxY = -1e9f;
        for (int id : mIds) {
            mMinX = std::min(mMinX, face.pts[id * 2]);
            mMaxX = std::max(mMaxX, face.pts[id * 2]);
            mMinY = std::min(mMinY, face.pts[id * 2 + 1]);
            mMaxY = std::max(mMaxY, face.pts[id * 2 + 1]);
        }
        const float mwNorm = mMaxX - mMinX, mhNorm = mMaxY - mMinY;
        if (mwNorm < 0.005f || mhNorm < 0.004f) return;

        // Generous Stage-1 search region around mouth so a palm below the mouth
        // whose fingers extend over the lips still triggers Stage-2 verification.
        const float searchX1 = mMinX - mwNorm * 1.40f;
        const float searchX2 = mMaxX + mwNorm * 1.40f;
        const float searchY1 = mMinY - mhNorm * 1.80f;
        const float searchY2 = mMaxY + mhNorm * 2.60f;

        constexpr int mw = 192, mh = 192;
        const float ratio = std::min((float)mw / iw, (float)mh / ih);
        int rw = std::min(mw, std::max(1, (int)(iw * ratio)));
        int rh = std::min(mh, std::max(1, (int)(ih * ratio)));
        const int padL = (mw - rw) / 2, padT = (mh - rh) / 2;
        palmBuf.assign((size_t)mw * mh * 3, 0.0f);

        auto sampleRgb = [&](float sx, float sy, float& r, float& g, float& b) {
            if (sx < 0.0f || sy < 0.0f || sx > (float)(iw - 1) || sy > (float)(ih - 1)) {
                r = g = b = 0.0f;
                return;
            }
            const int x0 = (int)std::floor(sx), y0 = (int)std::floor(sy);
            const int x1 = std::min(iw - 1, x0 + 1), y1 = std::min(ih - 1, y0 + 1);
            const float fx = sx - x0, fy = sy - y0;
            const uint8_t* r0 = bgra + (size_t)y0 * stride;
            const uint8_t* r1 = bgra + (size_t)y1 * stride;
            const uint8_t* p00 = r0 + (size_t)x0 * 4;
            const uint8_t* p01 = r0 + (size_t)x1 * 4;
            const uint8_t* p10 = r1 + (size_t)x0 * 4;
            const uint8_t* p11 = r1 + (size_t)x1 * 4;
            auto ch = [&](int c) {
                const float a = p00[c] + (p01[c] - p00[c]) * fx;
                const float d = p10[c] + (p11[c] - p10[c]) * fx;
                return (a + (d - a) * fy) * (1.0f / 255.0f);
            };
            r = ch(2); g = ch(1); b = ch(0);
        };

        for (int y = 0; y < rh; ++y) {
            const float sy = std::clamp((y + 0.5f) / ratio - 0.5f, 0.0f, (float)(ih - 1));
            for (int x = 0; x < rw; ++x) {
                const float sx = std::clamp((x + 0.5f) / ratio - 0.5f, 0.0f, (float)(iw - 1));
                float* dst = palmBuf.data() + ((size_t)(padT + y) * mw + (padL + x)) * 3;
                sampleRgb(sx, sy, dst[0], dst[1], dst[2]);
            }
        }

        try {
            const int64_t pDims[4] = {1, mh, mw, 3};
            Ort::MemoryInfo mi = Ort::MemoryInfo::CreateCpu(OrtArenaAllocator, OrtMemTypeDefault);
            Ort::Value pIn = Ort::Value::CreateTensor<float>(mi, palmBuf.data(), palmBuf.size(), pDims, 4);
            const char* pInName = palmInNames[0].c_str();
            std::vector<const char*> pOutNames;
            for (auto& s : palmOutNames) pOutNames.push_back(s.c_str());
            auto pOuts = palm->Run(Ort::RunOptions{nullptr}, &pInName, &pIn, 1,
                                   pOutNames.data(), pOutNames.size());
            const float* reg = nullptr;
            const float* logits = nullptr;
            for (auto& o : pOuts) {
                const auto info = o.GetTensorTypeAndShapeInfo();
                if (info.GetElementType() != ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT) continue;
                const size_t n = info.GetElementCount();
                const float* p = o.GetTensorData<float>();
                if (n == 2016u * 18u) reg = p;
                else if (n == 2016u) logits = p;
            }
            if (!reg || !logits) return;

            static std::array<float, 2016 * 2> anchors = [] {
                std::array<float, 2016 * 2> a{};
                int k = 0;
                for (int gy = 0; gy < 24; ++gy) for (int gx = 0; gx < 24; ++gx) {
                    const float cx = (gx + 0.5f) / 24.0f, cy = (gy + 0.5f) / 24.0f;
                    for (int t = 0; t < 2; ++t) { a[k++] = cx; a[k++] = cy; }
                }
                for (int gy = 0; gy < 12; ++gy) for (int gx = 0; gx < 12; ++gx) {
                    const float cx = (gx + 0.5f) / 12.0f, cy = (gy + 0.5f) / 12.0f;
                    for (int t = 0; t < 6; ++t) { a[k++] = cx; a[k++] = cy; }
                }
                return a;
            }();

            const float scale = (float)std::max(iw, ih);
            const float padBiasX = padL / ratio, padBiasY = padT / ratio;
            // Strict dual-stage hysteresis: real hands covering mouth consistently score
            // palm >= 0.60, pres >= 0.93; chin/face false positives sit at palm <= 0.55.
            const float minPalm = face.hasHandMask ? 0.46f : 0.56f;
            std::vector<PalmCand> cand;
            for (int i = 0; i < 2016; ++i) {
                const float score = 1.0f / (1.0f + std::exp(-std::clamp(logits[i], -30.0f, 30.0f)));
                if (score < minPalm) continue;
                const float* r = reg + i * 18;
                const float ax = anchors[i * 2], ay = anchors[i * 2 + 1];
                PalmCand c{};
                c.cx = (r[0] / mw + ax) * scale - padBiasX;
                c.cy = (r[1] / mh + ay) * scale - padBiasY;
                c.bw = (r[2] / mw) * scale;
                c.bh = (r[3] / mh) * scale;
                c.k0x = (r[4] / mw + ax) * scale - padBiasX;
                c.k0y = (r[5] / mh + ay) * scale - padBiasY;
                c.k2x = (r[8] / mw + ax) * scale - padBiasX;
                c.k2y = (r[9] / mh + ay) * scale - padBiasY;
                c.x1 = (c.cx - c.bw * 0.5f) / iw;
                c.y1 = (c.cy - c.bh * 0.5f) / ih;
                c.x2 = (c.cx + c.bw * 0.5f) / iw;
                c.y2 = (c.cy + c.bh * 0.5f) / ih;
                c.score = score;
                // Only keep candidates near the mouth so hands elsewhere cost 0 Stage-2 ms.
                if (c.x2 < searchX1 || c.x1 > searchX2 || c.y2 < searchY1 || c.y1 > searchY2) continue;
                cand.push_back(c);
            }
            if (cand.empty()) return;

            std::sort(cand.begin(), cand.end(),
                      [](const PalmCand& a, const PalmCand& b) { return a.score > b.score; });
            for (const auto& c : cand) {
                bool keep = true;
                for (const auto& k : palms) {
                    const float ix1 = std::max(c.x1, k.x1), iy1 = std::max(c.y1, k.y1);
                    const float ix2 = std::min(c.x2, k.x2), iy2 = std::min(c.y2, k.y2);
                    const float inter = std::max(0.0f, ix2 - ix1) * std::max(0.0f, iy2 - iy1);
                    const float uni = (c.x2 - c.x1) * (c.y2 - c.y1) +
                                      (k.x2 - k.x1) * (k.y2 - k.y1) - inter;
                    if (uni > 0.0f && inter / uni >= 0.30f) { keep = false; break; }
                }
                if (keep) {
                    palms.push_back(c);
                    if (palms.size() >= 2) break;
                }
            }

            // Stage 2: run 21-point HandPose on up to 2 mouth-proximate candidates.
            constexpr int hw = 224, hh = 224;
            handBuf.resize((size_t)hw * hh * 3);
            const int64_t hDims[4] = {1, hh, hw, 3};
            const char* hInName = handInNames[0].c_str();
            std::vector<const char*> hOutNames;
            for (auto& s : handOutNames) hOutNames.push_back(s.c_str());

            float bestPresence = 0.0f;
            for (const auto& c : palms) {
                const float rot = std::atan2(c.k0y - c.k2y, c.k0x - c.k2x) - 1.57079633f;
                const float side = std::max(16.0f, std::max(c.bw, c.bh) * 2.6f);
                const float cosR = std::cos(rot), sinR = std::sin(rot);
                const float scx = c.cx + (-sinR) * (-0.5f * c.bh);
                const float scy = c.cy + ( cosR) * (-0.5f * c.bh);
                const float invScale = side / (float)hw;

                for (int y = 0; y < hh; ++y) {
                    const float v = (float)y - 112.0f;
                    for (int x = 0; x < hw; ++x) {
                        const float u = (float)x - 112.0f;
                        const float sx = scx + invScale * (cosR * u - sinR * v);
                        const float sy = scy + invScale * (sinR * u + cosR * v);
                        float* dst = handBuf.data() + ((size_t)y * hw + x) * 3;
                        sampleRgb(sx, sy, dst[0], dst[1], dst[2]);
                    }
                }

                Ort::Value hIn = Ort::Value::CreateTensor<float>(mi, handBuf.data(), handBuf.size(), hDims, 4);
                auto hOuts = hand->Run(Ort::RunOptions{nullptr}, &hInName, &hIn, 1,
                                       hOutNames.data(), hOutNames.size());
                const float* lm21 = nullptr;
                float presence = 0.0f;
                for (size_t oi = 0; oi < hOuts.size(); ++oi) {
                    const auto info = hOuts[oi].GetTensorTypeAndShapeInfo();
                    if (info.GetElementType() != ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT) continue;
                    const size_t n = info.GetElementCount();
                    const float* p = hOuts[oi].GetTensorData<float>();
                    if (n == 63u && (!lm21 || handOutNames[oi] == "Identity")) {
                        // Prefer screen-space landmarks (values in 0..224, not world meters).
                        float maxAbs = 0.0f;
                        for (int k = 0; k < 63; ++k) maxAbs = std::max(maxAbs, std::fabs(p[k]));
                        if (maxAbs > 2.0f || !lm21) lm21 = p;
                    } else if (n == 1u && (handOutNames[oi] == "Identity_1" || presence == 0.0f)) {
                        if (handOutNames[oi] == "Identity_1") presence = p[0];
                    }
                }
                if (!lm21) continue;
                if (presence > outPresence) {
                    outPresence = presence;
                    outPalmScore = c.score;
                }
                const float minPresence = face.hasHandMask ? 0.65f : 0.90f;
                if (presence < minPresence) continue;

                // Map 21 hand landmarks back to normalised full-frame [0..1] coords.
                std::array<float, FaceLandmarks::kHandKeypoints * 2> pts{};
                float hMinX = 1e9f, hMinY = 1e9f, hMaxX = -1e9f, hMaxY = -1e9f;
                for (int k = 0; k < FaceLandmarks::kHandKeypoints; ++k) {
                    const float u = lm21[k * 3 + 0] - 112.0f;
                    const float v = lm21[k * 3 + 1] - 112.0f;
                    const float nx = (scx + invScale * (cosR * u - sinR * v)) / (float)iw;
                    const float ny = (scy + invScale * (sinR * u + cosR * v)) / (float)ih;
                    pts[k * 2 + 0] = nx;
                    pts[k * 2 + 1] = ny;
                    hMinX = std::min(hMinX, nx); hMaxX = std::max(hMaxX, nx);
                    hMinY = std::min(hMinY, ny); hMaxY = std::max(hMaxY, ny);
                }
                // Anatomical sanity gate: a real hand close enough to cover the mouth
                // has physical span >= 30% of face width (rejects tiny phantom chin blobs).
                const float handDiag = std::hypot(hMaxX - hMinX, hMaxY - hMinY);
                if (face.boxW > 0.05f && handDiag < face.boxW * 0.30f) continue;
                // Check if the verified hand (padded by finger thickness) actually
                // reaches the mouth zone.
                const float padX = std::max(0.015f, (hMaxX - hMinX) * 0.20f);
                const float padY = std::max(0.015f, (hMaxY - hMinY) * 0.20f);
                const bool nearMouth =
                    (hMaxX + padX >= mMinX - mwNorm * 0.25f) &&
                    (hMinX - padX <= mMaxX + mwNorm * 0.25f) &&
                    (hMaxY + padY >= mMinY - mhNorm * 0.35f) &&
                    (hMinY - padY <= mMaxY + mhNorm * 0.35f);
                if (nearMouth && presence > bestPresence) {
                    bestPresence = presence;
                    outHasHand = true;
                    outPalmScore = c.score;
                    outPresence = presence;
                    outPts = pts;
                }
            }
        } catch (const std::exception& e) {
            Logf("[HAND] two-stage inference failed: %s", e.what());
        }
    }

    std::vector<std::string> detInNames, detOutNames;
    std::vector<std::string> meshInNames, meshOutNames;
    std::vector<int64_t> detInShape, meshInShape;
    int meshW = 192;  // filled from the ONNX signature at init
    int meshH = 192;

    // worker
    std::thread worker;
    std::mutex mu;
    std::condition_variable cv;
    bool quit = false;
    bool pending = false;
    bool busy = false;
    InputFrame frame;
    int submittedW = 0, submittedH = 0;
    uint64_t submittedSeq = 0;
    uint64_t generation = 1;
    double completedSourceMs = 0;  // timestamp of the actual attempt, even on a miss
    Snapshot published;          // protected by mu; never touched during inference
    MeshCrop nextCrop{};         // only usable while the worker is idle
    uint64_t completedSeq = 0;   // may be newer than the held landmarks
    bool hasCompleted = false;

    // A 33 ms old mesh can already be a full eyelid away on a turn. Compare
    // small patches at *the same pixel locations* in successive source frames.
    // Only a matching, still predecessor can end the fluent wait early.
    struct Patch { int x, y, luma; };
    std::array<Patch, 12 * 25> patches{};
    uint64_t patchSeq = 0, reusableSeq = 0;

    void CheckMotion(const uint8_t* pixels, int w, int h, int stride, uint64_t seq) {
        reusableSeq = 0;
        const auto& face = published.face;
        if (!face.valid || face.held || w < 4 || h < 4) { patchSeq = 0; return; }
        auto sample = [&](int x, int y) {
            const auto* q = pixels + size_t(y)*stride + 4*x;
            return (q[0]+2*q[1]+q[2]+2)/4;
        };
        if (patchSeq && patchSeq == face.seq && seq == patchSeq+1) {
            int worst = 0;
            for (size_t i=0; i<patches.size(); i+=25) {
                int change = 0;
                for (size_t j=i; j<i+25; ++j) {
                    const auto& q = patches[j];
                    change += std::abs(sample(q.x,q.y)-q.luma);
                }
                worst = std::max(worst, change);
            }
            if (worst < 25*6) reusableSeq = patchSeq;
        }
        const int step = std::clamp(int(face.boxW*w/100), 1, 10);
        size_t i = 0;
        for (int id : {33, 133, 159, 145, 263, 362, 386, 374, 1, 61, 291, 10}) {
            const int cx = int(face.pts[2*id]*w), cy = int(face.pts[2*id+1]*h);
            for (int dy=-2; dy<=2; ++dy) for (int dx=-2; dx<=2; ++dx) {
                const int x = std::clamp(cx+dx*step, 0, w-1);
                const int y = std::clamp(cy+dy*step, 0, h-1);
                patches[i++] = {x, y, sample(x,y)};
            }
        }
        patchSeq = seq;
    }

    // Worker-private tracking state, including all writable ORT buffers.
    Snapshot track;
    std::vector<float> meshBuf;
    uint64_t meshRunCount = 0;
    float lmScaleX = 0.0f;
    OneEuro fx[FaceLandmarks::kCount];
    OneEuro fy[FaceLandmarks::kCount];
    std::array<float, FaceLandmarks::kCount * 2> prevRawPts{};
    float roiX = 0.0f, roiY = 0.0f, roiW = 0.0f, roiH = 0.0f;  // unclamped smoothed full-face ROI
    float lastMinX = 0.0f, lastMinY = 0.0f;  // previous raw mesh corner, for crop lead
    bool hasRoi = false;
    // Successful ROI-only updates between YuNet attempts. A missed detector
    // with a good mesh has its own short cadence, independent of stability.
    static constexpr int kNormalRoiFrames = 30;
    static constexpr int kStableRoiFrames = 90;
    static constexpr int kRetryRoiFrames = 5;
    static constexpr int kStableStreak = 12;
    int roiFrames = 0;
    int stableFrames = 0;
    bool retryDetection = false;
    float frameMaxScore = 0.0f;
    int frameBad = 0;
    bool diagDone = false;
    bool meshDiagDone = false;
    bool dumpDone = false;
    bool clsDumpDone = false;
    int roiLogs = 0, timingLogs = 0, scoreLogs = 0;

    // stats
    int statFrames = 0;
    int statHits = 0;
    int statBad = 0;
    float statMaxScore = 0.0f;
    double statSum = 0, statMax = 0;
    std::vector<double> statSamples;
    // jitter accumulation for a handful of stable points
    static constexpr int kSamplePts[5] = {1, 10, 152, 234, 454};
    double rawS[5] = {0}, rawQ[5] = {0}, smS[5] = {0}, smQ[5] = {0};
    int jitterN = 0;

    static bool MakeSession(Ort::Env& env, Ort::SessionOptions& opts, const std::wstring& path,
                            std::unique_ptr<Ort::Session>& out, std::string& err) {
        try {
            out = std::make_unique<Ort::Session>(env, path.c_str(), opts);
        } catch (const std::exception& e) {
            err = std::string("session failed: ") + e.what();
            return false;
        }
        return true;
    }

    static void Collect(const Ort::Session& s, std::vector<std::string>& ins,
                        std::vector<std::string>& outs, std::vector<int64_t>& firstShape) {
        Ort::AllocatorWithDefaultOptions alloc;
        const size_t ni = s.GetInputCount();
        for (size_t i = 0; i < ni; ++i) {
            ins.push_back(s.GetInputNameAllocated(i, alloc).get());
            if (i == 0) firstShape = s.GetInputTypeInfo(0).GetTensorTypeAndShapeInfo().GetShape();
        }
        const size_t no = s.GetOutputCount();
        for (size_t i = 0; i < no; ++i) outs.push_back(s.GetOutputNameAllocated(i, alloc).get());
    }

    void Start() {
        worker = std::thread([this] { Loop(); });
    }

    void Loop();

    void ResetLocked() {
        ++generation;
        pending = hasCompleted = false;
        published = {};
        nextCrop = {};
        submittedW = submittedH = 0;
        submittedSeq = completedSeq = 0;
        patchSeq = reusableSeq = 0;
        completedSourceMs = 0;
        cv.notify_all();
    }

    FaceLandmarks LatestLocked(uint64_t target, bool smooth = false) const {
        const double now = NowMs();
        const uint64_t newest = std::max(target, submittedSeq);
        if (quit || !published.Fresh(submittedW, submittedH, newest, now)) return {};
        const auto& face = published.face;
        if (smooth && now - face.sourceMs >= 80.0) {
            // Only a fresh, actual detection miss ON THIS FRAME can drive the
            // existing occlusion fade. A stalled worker must never extend it.
            if (!face.held || !hasCompleted || completedSeq != newest ||
                now < completedSourceMs || now - completedSourceMs >= 80.0) return {};
        }
        return face;
    }

    // Both nextCrop publication and RunOnce consult the same completed frame.
    // Never advance a counter here: a pending full frame can also reuse the ROI.
    bool CanReuseRoi() const {
        const int limit = retryDetection ? kRetryRoiFrames
                         : stableFrames >= kStableStreak ? kStableRoiFrames : kNormalRoiFrames;
        return track.face.valid && hasRoi && !track.face.held && roiFrames < limit &&
               roiW > 0.04f && roiH > 0.04f &&
               !getenv("YUNET_PROBE") && !getenv("DUMP_DET") && !getenv("DUMP_CLS") &&
               !getenv("YUNET_RAW");
    }

    void ResetDetectionCadence() {
        roiFrames = stableFrames = 0;
        retryDetection = false;
    }

    void ResetTrack() {
        track = {};
        palms.clear();
        handFrame = 0;
        handEnterStreak = 0;
        handMissStreak = 0;
        lastHandLogged = false;
        hasRoi = false;
        roiX = roiY = roiW = roiH = 0.0f;
        ResetDetectionCadence();
        for (auto& f : fx) f.Reset();
        for (auto& f : fy) f.Reset();
    }

    // Success advances the whole track. A miss never updates the source timestamp.
    bool RunOnce(const InputFrame& input);
};

// Letterbox a BGRA frame into a fixed NCHW float RGB tensor, centred, zero padded.
// Returns the scale and the padding so callers can map back to frame coordinates.
struct Letterbox {
    float scale = 1.0f;
    float padX = 0.0f;
    float padY = 0.0f;
};

Letterbox FillLetterbox(const uint8_t* bgra, int w, int h, int stride, int dstW, int dstH,
                        std::vector<float>& nchw) {
    Letterbox lb;
    // Stretch to the model resolution: this is what OpenCV feeds YuNet once the
    // caller has resized the frame to the network input. Letterboxing moved the
    // decoded box so far that the FaceMesh crop missed the face entirely.
    lb.scale = std::min((float)dstW / (float)w, (float)dstH / (float)h);
    lb.padX = 0.0f;
    lb.padY = 0.0f;
    const int rw = dstW;
    const int rh = dstH;
    const float sx = (float)w / (float)dstW;
    const float sy = (float)h / (float)dstH;
    nchw.assign((size_t)3 * dstW * dstH, 0.0f);
    const size_t plane = (size_t)dstW * dstH;
    for (int y = 0; y < rh; ++y) {
        const int srcY = std::min(h - 1, (int)((y + 0.5f) * sy));
        const uint8_t* row = bgra + (size_t)srcY * stride;
        for (int x = 0; x < rw; ++x) {
            const int srcX = std::min(w - 1, (int)((x + 0.5f) * sx));
            const uint8_t* px = row + (size_t)srcX * 4;
            const size_t di = (size_t)y * dstW + x;
            // OpenCV feeds this model BGR in 0..255; measured on the same frame:
            // 0..255 keeps obj at 0.998, 0..1 collapses it to 0.004.
            nchw[di] = (float)px[0];
            nchw[plane + di] = (float)px[1];
            nchw[2 * plane + di] = (float)px[2];
        }
    }
    return lb;
}

bool FaceTracker::Impl::RunOnce(const InputFrame& input) {
    const int w = input.w, h = input.h, stride = input.cols * 4;
    const uint8_t* bgra = input.pixels.data();
    const double timestamp = input.sourceMs;
    const bool runDetector = !CanReuseRoi();
    if (runDetector && !input.isFullFrame) return false;
    bool usedRoiTrack = !runDetector;
    // One-shot diagnostic (YUNET_PROBE=1): the export does not document its input
    // convention. OpenCV feeds BGR 0..255 after padding to a multiple of 32, so
    // measure all four conventions and report cls/obj maxima.
    if (getenv("YUNET_PROBE") && !diagDone) {
        diagDone = true;
        static const char* names[4] = {"RGB 0..255", "BGR 0..255", "RGB 0..1", "BGR 0..1"};
        for (int v = 0; v < 4; ++v) {
            std::vector<float> buf;
            FillLetterbox(bgra, input.cols, input.rows, stride, 640, 640, buf);
            const size_t plane = 640u * 640u;
            const float mul = (v >= 2) ? 1.0f : 255.0f;
            for (size_t p = 0; p < plane; ++p) { buf[p] *= mul; buf[plane + p] *= mul; buf[2 * plane + p] *= mul; }
            if (v == 1 || v == 3) {
                for (size_t p = 0; p < plane; ++p) std::swap(buf[p], buf[2 * plane + p]);
            }
            std::vector<int64_t> d = {1, 3, 640, 640};
            Ort::MemoryInfo mi = Ort::MemoryInfo::CreateCpu(OrtArenaAllocator, OrtMemTypeDefault);
            Ort::Value in = Ort::Value::CreateTensor<float>(mi, buf.data(), buf.size(), d.data(), d.size());
            std::vector<const char*> inN, outN;
            for (auto& s2 : detInNames) inN.push_back(s2.c_str());
            for (auto& s2 : detOutNames) outN.push_back(s2.c_str());
            auto outs = det->Run(Ort::RunOptions{nullptr}, inN.data(), &in, 1, outN.data(), outN.size());
            float mc = 0.0f, mo = 0.0f, ms = 0.0f;
            int hot = 0;
            for (size_t o = 0; o < detOutNames.size(); ++o) {
                const bool isCls = detOutNames[o].rfind("cls_", 0) == 0;
                const bool isObj = detOutNames[o].rfind("obj_", 0) == 0;
                if (!isCls && !isObj) continue;
                const auto shp = outs[o].GetTensorTypeAndShapeInfo().GetShape();
                const size_t n2 = (size_t)shp[1];
                const float* pd = outs[o].GetTensorMutableData<float>();
                if (isCls) { for (size_t k = 0; k < n2; ++k) if (pd[k] > mc) { mc = pd[k]; hot = (int)k; } }
                if (isObj) { for (size_t k = 0; k < n2; ++k) mo = std::max(mo, pd[k]); }
            }
            Logf("[yunet] %-10s cls %.4f obj %.4f  hot idx %d", names[v], mc, mo, hot);
        }
    }

    // ---------------- 1. YuNet detection OR fast previous-ROI tracking ----------------
    // Partial/edge faces retain the normal cadence. Only a sustained run of
    // stable, confident full-face meshes can extend it.
    FaceLandmarks& face = track.face;
    float fx0 = hasRoi ? roiX : face.boxX;
    float fy0 = hasRoi ? roiY : face.boxY;
    float fw = hasRoi ? roiW : face.boxW;
    float fh = hasRoi ? roiH : face.boxH;
    double tDetMs = 0.0;
    FaceBox best;

    if (runDetector) {
        const bool rawProbe = getenv("YUNET_RAW") != nullptr;
        float bestRank = 0.0f;
        // Release the 4.9 MB YuNet input buffer between detections.
        std::vector<float> detBuf;
        const Letterbox lb = FillLetterbox(bgra, input.cols, input.rows, stride, 640, 640, detBuf);
        (void)lb;
        if (getenv("DUMP_DET") && !dumpDone) {
            dumpDone = true;
            const size_t pl = 640u * 640u;
            std::vector<uint8_t> img(640 * 640 * 3);
            for (size_t p = 0; p < pl; ++p) {
                img[p * 3 + 0] = (uint8_t)std::min(255.0f, detBuf[p] * 255.0f);
                img[p * 3 + 1] = (uint8_t)std::min(255.0f, detBuf[pl + p] * 255.0f);
                img[p * 3 + 2] = (uint8_t)std::min(255.0f, detBuf[2 * pl + p] * 255.0f);
            }
            FILE* fp = nullptr;
            if (fopen_s(&fp, "det_input.bmp", "wb") == 0 && fp) {
                const int rowBytes = (640 * 3 + 3) & ~3;
                const uint32_t dataSize = (uint32_t)rowBytes * 640;
                uint8_t hdr[54] = {0};
                hdr[0] = (uint8_t)(0x42); hdr[1] = (uint8_t)0x4D;
                const uint32_t fileSize = 54 + dataSize;
                memcpy(hdr + 2, &fileSize, 4);
                const uint32_t off = 54;
                memcpy(hdr + 10, &off, 4);
                const uint32_t biSize = 40;
                memcpy(hdr + 14, &biSize, 4);
                const int32_t bw = 640, bh = 640;
                memcpy(hdr + 18, &bw, 4);
                memcpy(hdr + 22, &bh, 4);
                const uint16_t planes = 1, bpp = 24;
                memcpy(hdr + 26, &planes, 2);
                memcpy(hdr + 28, &bpp, 2);
                memcpy(hdr + 34, &dataSize, 4);
                fwrite(hdr, 1, 54, fp);
                std::vector<uint8_t> row(rowBytes, 0);
                for (int y = 639; y >= 0; --y) {
                    for (int x = 0; x < 640; ++x) {
                        row[x * 3 + 0] = img[((size_t)y * 640 + x) * 3 + 2];  // B
                        row[x * 3 + 1] = img[((size_t)y * 640 + x) * 3 + 1];  // G
                        row[x * 3 + 2] = img[((size_t)y * 640 + x) * 3 + 0];  // R
                    }
                    fwrite(row.data(), 1, rowBytes, fp);
                }
                fclose(fp);
            }
        }

        std::vector<int64_t> detDims = {1, 3, 640, 640};
        Ort::MemoryInfo memDet = Ort::MemoryInfo::CreateCpu(OrtArenaAllocator, OrtMemTypeDefault);
        Ort::Value detIn = Ort::Value::CreateTensor<float>(memDet, detBuf.data(), detBuf.size(),
                                                           detDims.data(), detDims.size());
        std::vector<const char*> inNames, outNames;
        for (auto& s : detInNames) inNames.push_back(s.c_str());
        for (auto& s : detOutNames) outNames.push_back(s.c_str());
        const double tDet0 = NowMs();
        auto detOuts = det->Run(Ort::RunOptions{nullptr}, inNames.data(), &detIn, 1, outNames.data(),
                                outNames.size());
        tDetMs = NowMs() - tDet0;

        auto find = [&](const char* want) -> int {
            for (size_t i = 0; i < detOutNames.size(); ++i)
                if (detOutNames[i] == want) return (int)i;
            return -1;
        };

        float top1Cls = 0.0f; int top1Stride = 0, top1R = 0, top1C = 0; float top1Box[4] = {0};
        if (getenv("DUMP_CLS") && !clsDumpDone) {
            clsDumpDone = true;
            const int ic8 = find("cls_8"), ik8 = find("kps_8");
            if (ic8 >= 0 && ik8 >= 0) {
                const float* c8 = detOuts[ic8].GetTensorMutableData<float>();
                const float* k8 = detOuts[ik8].GetTensorMutableData<float>();
                int bi = 0;
                for (int i = 1; i < 80 * 80; ++i) if (c8[i] > c8[bi]) bi = i;
                Logf("[cls] hot cell row=%d col=%d cls=%.3f kps=%.3f,%.3f %.3f,%.3f %.3f,%.3f",
                     bi / 80, bi % 80, c8[bi], k8[bi*10+0], k8[bi*10+1], k8[bi*10+2], k8[bi*10+3],
                     k8[bi*10+4], k8[bi*10+5]);
            }
        }

        for (int st : {8, 16, 32}) {
            char nmCls[16], nmObj[16], nmBox[16];
            std::snprintf(nmCls, sizeof(nmCls), "cls_%d", st);
            std::snprintf(nmObj, sizeof(nmObj), "obj_%d", st);
            std::snprintf(nmBox, sizeof(nmBox), "bbox_%d", st);
            const int ic = find(nmCls), io = find(nmObj), ib = find(nmBox);
            if (ic < 0 || io < 0 || ib < 0) continue;
            const float* cls = detOuts[ic].GetTensorMutableData<float>();
            const float* obj = detOuts[io].GetTensorMutableData<float>();
            const float* box = detOuts[ib].GetTensorMutableData<float>();
            const int cells = 640 / st;
            for (int r = 0; r < cells; ++r) {
                for (int c = 0; c < cells; ++c) {
                    const int i = r * cells + c;
                    const float cVal = std::max(0.0f, std::min(1.0f, cls[i]));
                    const float oVal = std::max(0.0f, std::min(1.0f, obj[i]));
                    const float score = std::sqrt(cVal * oVal);
                    if (rawProbe && score > top1Cls) {
                        top1Cls = score;
                        top1Stride = st;
                        top1R = r; top1C = c;
                        for (int q = 0; q < 4; ++q) top1Box[q] = box[i * 4 + q];
                    }
                    frameMaxScore = std::max(frameMaxScore, score);
                    if (score < kScoreThreshold) continue;
                    // Official OpenCV Zoo YuNet (2023mar) anchor-free decode:
                    //   cx = (col + dx) * stride, cy = (row + dy) * stride
                    //   bw = exp(dw) * stride,    bh = exp(dh) * stride
                    const float cx = ((float)c + box[i * 4 + 0]) * (float)st;
                    const float cy = ((float)r + box[i * 4 + 1]) * (float)st;
                    const float bw = std::exp(std::max(-4.0f, std::min(6.0f, box[i * 4 + 2]))) * (float)st;
                    const float bh = std::exp(std::max(-4.0f, std::min(6.0f, box[i * 4 + 3]))) * (float)st;
                    if (!std::isfinite(cx) || !std::isfinite(cy) || bw < 8.0f || bh < 8.0f) continue;
                    // Prefer the current face over a slightly higher scoring bystander.
                    float rank = score;
                    if (face.valid) {
                        const float dx = (cx / 640.0f - fx0 - fw * 0.5f) / fw;
                        const float dy = (cy / 640.0f - fy0 - fh * 0.5f) / fh;
                        rank += 0.15f * std::max(0.0f, 1.0f - 4.0f * (dx * dx + dy * dy));
                    }
                    if (rank <= bestRank) continue;
                    bestRank = rank;
                    best.x = cx - bw * 0.5f;
                    best.y = cy - bh * 0.5f;
                    best.w = bw;
                    best.h = bh;
                    best.score = score;
                }
            }
        }

        if (getenv("YUNET_RAW")) {
            Logf("[yunet-top] cls=%.3f stride=%d cell=%d,%d bbox=%.4f,%.4f,%.4f,%.4f", top1Cls,
                 top1Stride, top1R, top1C, top1Box[0], top1Box[1], top1Box[2], top1Box[3]);
        }
        if (best.score <= 0.0f) {
            // YuNet often misses half-faces that FaceMesh can still track cleanly.
            // Fall back to the existing unclamped ROI before giving up on the frame.
            if (!face.valid || !hasRoi) return false;
            usedRoiTrack = true;
        } else {
            const float detX = best.x / 640.0f;
            const float detY = best.y / 640.0f;
            const float detW = best.w / 640.0f;
            const float detH = best.h / 640.0f;
            if (face.valid && hasRoi) {
                const float dcx = detX + detW * 0.5f - (roiX + roiW * 0.5f);
                const float dcy = detY + detH * 0.5f - (roiY + roiH * 0.5f);
                const float refSide = std::max(0.05f, std::max(roiW, roiH));
                if (std::hypot(dcx, dcy) < 0.65f * refSide) {
                    // Gently pull ROI toward YuNet instead of snapping the crop window.
                    fx0 = roiX * 0.78f + detX * 0.22f;
                    fy0 = roiY * 0.78f + detY * 0.22f;
                    fw = roiW * 0.78f + detW * 0.22f;
                    fh = roiH * 0.78f + detH * 0.22f;
                } else {
                    fx0 = detX;
                    fy0 = detY;
                    fw = detW;
                    fh = detH;
                }
            } else {
                fx0 = detX;
                fy0 = detY;
                fw = detW;
                fh = detH;
            }
        }
    }

    Ort::MemoryInfo mem = Ort::MemoryInfo::CreateCpu(OrtArenaAllocator, OrtMemTypeDefault);
    // ---------------- 2. FaceMesh on a true SQUARE pixel ROI ----------------
    // MediaPipe FaceMesh expects an unstretched square crop (1.5x face box
    // side in pixels) centred on the face, independent of 16:9 vs 1:1 aspect.
    const MeshCrop crop = MakeCrop(fx0, fy0, fw, fh, w, h);
    const int rw = crop.side, rh = crop.side;
    const float rx = crop.x, ry = crop.y;
    const bool debug = getenv("FACE_DEBUG") != nullptr;
    if (debug && roiLogs < 6) {
        ++roiLogs;
        Logf("[roi] track=%d box=%.3f,%.3f %.3fx%.3f crop=%.0f,%.0f %dx%d",
             usedRoiTrack ? 1 : 0, fx0, fy0, fw, fh, rx, ry, rw, rh);
    }

    const int mw = meshW, mh = meshH;
    meshBuf.resize((size_t)mw * mh * 3);
    // True bilinear ROI sampling into 192x192 FaceMesh input with MediaPipe-style
    // black zero-padding outside frame edges (prevents edge-pixel streaks from
    // distorting landmarks when half the face is off-screen).
    const float stepY = (float)rh / (float)mh;
    const float stepX = (float)rw / (float)mw;
    // gx/gy are pixel indices; invert Copy's centre mapping only when
    // sampling a downscale. YuNet boxes and mesh outputs stay normalised.
    const float mapScaleX = input.downscaled ? ((float)input.cols / (float)w) : 1.0f;
    const float mapScaleY = input.downscaled ? ((float)input.rows / (float)h) : 1.0f;
    for (int y = 0; y < mh; ++y) {
        const float gy = ry + (y + 0.5f) * stepY - 0.5f;
        if (gy < 0.0f || gy > (float)(h - 1)) {
            std::memset(meshBuf.data() + (size_t)y * mw * 3, 0, (size_t)mw * 3 * sizeof(float));
            continue;
        }
        const float fy =
            std::clamp(input.downscaled ? (gy + 0.5f) * mapScaleY - 0.5f : gy - input.top,
                       0.0f, (float)(input.rows - 1));
        const int y0 = (int)fy;
        const int y1 = std::min(input.rows - 1, y0 + 1);
        const float wy = fy - (float)y0;
        const float iwy = 1.0f - wy;
        const uint8_t* row0 = bgra + (size_t)y0 * stride;
        const uint8_t* row1 = bgra + (size_t)y1 * stride;
        for (int x = 0; x < mw; ++x) {
            float* d = meshBuf.data() + ((size_t)y * mw + x) * 3;
            const float gx = rx + (x + 0.5f) * stepX - 0.5f;
            if (gx < 0.0f || gx > (float)(w - 1)) {
                d[0] = d[1] = d[2] = 0.0f;
                continue;
            }
            const float fx =
                std::clamp(input.downscaled ? (gx + 0.5f) * mapScaleX - 0.5f : gx - input.left,
                           0.0f, (float)(input.cols - 1));
            const int x0 = (int)fx;
            const int x1 = std::min(input.cols - 1, x0 + 1);
            const float wx = fx - (float)x0;
            const float iwx = 1.0f - wx;
            const uint8_t* p00 = row0 + (size_t)x0 * 4;
            const uint8_t* p01 = row0 + (size_t)x1 * 4;
            const uint8_t* p10 = row1 + (size_t)x0 * 4;
            const uint8_t* p11 = row1 + (size_t)x1 * 4;
            const float w00 = iwx * iwy, w01 = wx * iwy, w10 = iwx * wy, w11 = wx * wy;
            d[0] = (p00[2] * w00 + p01[2] * w01 + p10[2] * w10 + p11[2] * w11) * (1.0f / 255.0f);
            d[1] = (p00[1] * w00 + p01[1] * w01 + p10[1] * w10 + p11[1] * w11) * (1.0f / 255.0f);
            d[2] = (p00[0] * w00 + p01[0] * w01 + p10[0] * w10 + p11[0] * w11) * (1.0f / 255.0f);
        }
    }

    std::vector<int64_t> meshDims = {1, mh, mw, 3};
    Ort::Value meshIn = Ort::Value::CreateTensor<float>(mem, meshBuf.data(), meshBuf.size(),
                                                        meshDims.data(), meshDims.size());
    std::vector<const char*> mIn, mOut;
    for (auto& s : meshInNames) mIn.push_back(s.c_str());
    for (auto& s : meshOutNames) mOut.push_back(s.c_str());
    // The default 468 export has a 1404-float tensor and a scalar logit.
    // Identify them by size, not graph output order. Allow landmark-only exports.
    auto readMesh = [](std::vector<Ort::Value>& outputs, const float*& lm, const float*& score) {
        for (auto& output : outputs) {
            if (!output.IsTensor()) continue;
            const auto info = output.GetTensorTypeAndShapeInfo();
            if (info.GetElementType() != ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT) continue;
            if (info.GetElementCount() == FaceLandmarks::kCount * 3) lm = output.GetTensorMutableData<float>();
            if (info.GetElementCount() == 1) score = output.GetTensorMutableData<float>();
        }
        return lm && (score || outputs.size() == 1);
    };
    if (getenv("MESH_PROBE") && !meshDiagDone) {
        meshDiagDone = true;
        static const char* mn[5] = {"RGB 0..1", "BGR 0..1", "RGB 0..255", "BGR 0..255", "RGB -1..1"};
        for (int v = 0; v < 5; ++v) {
            std::vector<float> b2 = meshBuf;
            const size_t n3 = (size_t)mw * mh;
            if (v == 1 || v == 3) {
                for (size_t p3 = 0; p3 < n3; ++p3) std::swap(b2[p3 * 3 + 0], b2[p3 * 3 + 2]);
            }
            if (v == 2 || v == 3) {
                for (auto& c3 : b2) c3 *= 255.0f;
            }
            if (v == 4) {
                for (auto& c3 : b2) c3 = c3 * 2.0f - 1.0f;
            }
            Ort::Value mi2 = Ort::Value::CreateTensor<float>(mem, b2.data(), b2.size(), meshDims.data(), meshDims.size());
            auto r2 = mesh->Run(Ort::RunOptions{nullptr}, mIn.data(), &mi2, 1, mOut.data(), mOut.size());
            const float *sc = nullptr, *l0 = nullptr;
            if (!readMesh(r2, l0, sc) || !sc) continue;
            float lmn = 1e9f, lmx = -1e9f;
            for (int q = 0; q < 468; ++q) {
                lmn = std::min(lmn, std::min(l0[q*3], l0[q*3+1]));
                lmx = std::max(lmx, std::max(l0[q*3], l0[q*3+1]));
            }
            Logf("[mesh] %-11s logit %8.2f  lm0 %.3f,%.3f  xy %.2f..%.2f", mn[v], sc[0], l0[0], l0[1], lmn, lmx);
        }
    }
    const double tMesh0 = NowMs();
    Ort::RunOptions meshRunOpts{nullptr};
    if ((++meshRunCount % 120u) == 0u) {
        meshRunOpts = ort_shared::MakeShrinkRunOptions();
    }
    auto meshOuts = mesh->Run(meshRunOpts, mIn.data(), &meshIn, 1, mOut.data(),
                              mOut.size());
    if (debug && timingLogs < 4) {
        ++timingLogs;
        Logf("[timing] det %.1f ms  mesh %.1f ms", tDetMs, NowMs() - tMesh0);
    }
    const float *lm = nullptr, *score = nullptr;
    if (!readMesh(meshOuts, lm, score) || (score && !std::isfinite(*score))) return false;
    const float faceScore = score ? 1.0f / (1.0f + std::exp(-std::clamp(*score, -80.0f, 80.0f))) : 1.0f;

    if (debug && scoreLogs < 5) {
        ++scoreLogs;
        Logf("[face] box=%.3f,%.3f %.3fx%.3f (score %.2f) mesh=%.3f", fx0, fy0, fw, fh,
             best.score, faceScore);
    }
    // ROI-only tracking has no independent detector confirmation, but a half-face
    // near the frame edge legitimately scores around 0.45..0.65. Keep thresholds
    // permissive enough to stay locked on partial faces while rejecting noise.
    if (faceScore < (usedRoiTrack ? 0.42f : 0.38f)) return false;
    for (int i = 0; i < FaceLandmarks::kCount; ++i)
        if (!std::isfinite(lm[i * 3]) || !std::isfinite(lm[i * 3 + 1])) return false;

    // The official model returns crop pixels; some exports use [0,1].
    if (lmScaleX == 0.0f) {
        float mxv = -1e9f;
        for (int i = 0; i < 468; ++i) mxv = std::max(mxv, std::max(lm[i * 3], lm[i * 3 + 1]));
        lmScaleX = (mxv > 2.0f) ? 1.0f / (float)mw : 1.0f;
        Logf("[face] landmark scale %.5f (max %.2f, mesh %dx%d)", lmScaleX, mxv, mw, mh);
    }
    const float invW = lmScaleX, invH = lmScaleX;

    // Validity from geometry + mesh confidence: a partial/half face at the frame
    // edge has ~50-65% of landmarks inside the crop. Requiring 425/468 dropped
    // half-faces constantly and caused beauty strobe/flicker.
    int inside = 0;
    for (int i = 0; i < 468; ++i) {
        const float qx = lm[i * 3] * invW;
        const float qy = lm[i * 3 + 1] * invH;
        if (qx > -0.15f && qx < 1.15f && qy > -0.15f && qy < 1.15f) ++inside;
    }
    if (inside <= (usedRoiTrack ? 260 : 230)) return false;

    // Convert raw landmarks to full-frame normalised coordinates first so we can
    // check jump / occlusion / extreme yaw before touching One-Euro filters.
    std::array<float, FaceLandmarks::kCount * 2> cand{};
    float minX = 1.0f, minY = 1.0f, maxX = 0.0f, maxY = 0.0f;
    const bool swapXY = getenv("FACE_SWAP_XY") != nullptr;
    for (int i = 0; i < FaceLandmarks::kCount; ++i) {
        const float px = (swapXY ? lm[i * 3 + 1] : lm[i * 3 + 0]) * invW;
        const float py = (swapXY ? lm[i * 3 + 0] : lm[i * 3 + 1]) * invH;
        const float nx = (rx + px * rw) / w;
        const float ny = (ry + py * rh) / h;
        if (!std::isfinite(nx) || !std::isfinite(ny)) return false;
        cand[i * 2 + 0] = nx;
        cand[i * 2 + 1] = ny;
        minX = std::min(minX, nx);
        maxX = std::max(maxX, nx);
        minY = std::min(minY, ny);
        maxY = std::max(maxY, ny);
    }
    const float visibleW = std::min(1.0f, maxX) - std::max(0.0f, minX);
    const float visibleH = std::min(1.0f, maxY) - std::max(0.0f, minY);
    if (visibleW * w < 0.15f * rw || visibleH * h < 0.15f * rh) return false;

    // Pixel distances make horizontal and vertical motion comparable on 16:9.
    // Only use IN-FRAME anchors and median displacement so jittery occluded /
    // off-screen landmarks on a half-face never spike motionAlpha and blow past
    // One-Euro smoothing.
    float motionAlpha = 0.0f;
    bool resetFiltersForRelock = false;
    bool stableMotion = false;
    if (face.valid) {
        const float dxEye = (prevRawPts[263 * 2] - prevRawPts[33 * 2]) * w;
        const float dyEye = (prevRawPts[263 * 2 + 1] - prevRawPts[33 * 2 + 1]) * h;
        const float iod = std::max(4.0f, std::sqrt(dxEye * dxEye + dyEye * dyEye));
        static constexpr int kAnchors[8] = {1, 168, 33, 133, 362, 263, 61, 291};
        float anchorDisp[8];
        float sumX = 0.0f, sumY = 0.0f;
        int nVis = 0;
        for (int id : kAnchors) {
            const float cxA = cand[id * 2], cyA = cand[id * 2 + 1];
            const float pxA = prevRawPts[id * 2], pyA = prevRawPts[id * 2 + 1];
            if (cxA < 0.03f || cxA > 0.97f || cyA < 0.03f || cyA > 0.97f ||
                pxA < 0.03f || pxA > 0.97f || pyA < 0.03f || pyA > 0.97f) {
                continue;
            }
            const float dx = (cxA - pxA) * w;
            const float dy = (cyA - pyA) * h;
            anchorDisp[nVis++] = std::sqrt(dx * dx + dy * dy);
            sumX += dx;
            sumY += dy;
        }
        if (nVis > 0) {
            std::sort(anchorDisp, anchorDisp + nVis);
            const float medDisp = anchorDisp[nVis / 2];
            // Use the filter's quiet zone, but don't let opposing motions
            // cancel out or count a relock as a stable pair.
            stableMotion = !face.held && nVis >= 6 && medDisp <= 0.014f * iod;
            if (medDisp > 0.45f * iod) {
                if (!face.held || usedRoiTrack) return false;
                resetFiltersForRelock = true;
            } else {
                const float coherent = std::sqrt(sumX * sumX + sumY * sumY) / ((float)nVis * iod);
                const float motion = std::min(coherent, medDisp / iod);
                motionAlpha = 0.90f * std::clamp((motion - 0.014f) / 0.060f, 0.0f, 1.0f);
            }
        }
    }

    // Yaw symmetry guard: smoothed independently for makeup (NaturalMakeupFilter)
    // so extreme side-profile turns fade lipstick/blusher cleanly WITHOUT making
    // skin smoothing/whitening pulse whenever only half the face is visible.
    const float noseX = cand[1 * 2];
    const float dL = std::fabs(noseX - cand[234 * 2]);
    const float dR = std::fabs(cand[454 * 2] - noseX);
    const float dMax = std::max(dL, dR);
    const float sym = (dMax > 0.005f) ? (std::min(dL, dR) / dMax) : 0.0f;
    const float yawTarget = std::clamp((sym - 0.04f) / 0.14f, 0.0f, 1.0f);
    const double dtMs = face.valid ? std::clamp(timestamp - track.face.sourceMs, 1.0, 250.0) : 33.0;
    const float kYaw = face.valid ? (1.0f - std::exp(-(float)dtMs / 160.0f)) : 1.0f;
    face.yawFactor = face.valid ? (face.yawFactor + (yawTarget - face.yawFactor) * kYaw) : yawTarget;

    // Detect partial / edge-clipped / strong-profile faces so we apply extra
    // One-Euro damping on the extrapolated mesh (eliminating visible warp/skin wobble).
    const bool partialFace = (minX < 0.02f || maxX > 0.98f || minY < 0.02f || maxY > 0.98f ||
                              sym < 0.35f || faceScore < 0.72f);
    const float cutoffScale = partialFace ? 0.42f : 1.0f;
    const float betaScale = partialFace ? 0.25f : 1.0f;
    if (partialFace) motionAlpha = std::min(motionAlpha, 0.28f);

    // Master beauty weight: keep steady ~1.0 once a face is confirmed (including
    // half-faces whose logit score hovers around 0.45..0.80) so skin whitening &
    // smoothing never pump/fluctuate with noisy neural confidence.
    const float target = std::clamp((faceScore - 0.18f) / 0.30f, 0.85f, 1.0f);
    // After a miss, dtMs includes the entire time off camera. Do not apply
    // that elapsed time as a single jump in brightness on the re-lock frame.
    const float blendMs = face.held || !face.valid ? 16.0f : std::min(50.0f, (float)dtMs);
    const float kW = (input.seq <= 1 && !face.valid)
                         ? 1.0f
                         : (1.0f - std::exp(-blendMs / 150.0f));
    face.weight += (target - face.weight) * kW;
    face.valid = true;
    face.seq = input.seq;
    face.held = false;
    face.boxX = std::max(0.0f, minX);
    face.boxY = std::max(0.0f, minY);
    face.boxW = visibleW;
    face.boxH = visibleH;

    // Update unclamped full-face ROI smoothly so the next FaceMesh crop never
    // shrinks or jitters when half the face crosses a screen edge.
    const float rawRoiW = std::max(0.04f, maxX - minX);
    const float rawRoiH = std::max(0.04f, maxY - minY);
    if (!hasRoi || resetFiltersForRelock) {
        roiX = minX;
        roiY = minY;
        roiW = rawRoiW;
        roiH = rawRoiH;
        hasRoi = true;
    } else {
        // Size stays smooth. Position follows the face at once and leads by the
        // last frame's motion: FaceMesh pulls points toward the crop centre, so
        // a crop trailing behind the head would also drag the landmarks back.
        const float rAlpha = partialFace ? 0.22f : 0.40f;
        const float follow = partialFace ? 0.5f : 1.0f;
        // Below ~1 px of motion this is mesh noise, not movement: keep the old
        // gentle EMA so a still face gets a still crop.
        const float mdx = (minX - lastMinX) * w, mdy = (minY - lastMinY) * h;
        const float moving = std::clamp((std::sqrt(mdx * mdx + mdy * mdy) - 0.9f) / 1.6f, 0.0f, 1.0f);
        const float lead = (partialFace ? 0.0f : 0.85f) * moving;
        const float maxLead = 0.25f * rawRoiW;
        const float tx = minX + std::clamp(lead * (minX - lastMinX), -maxLead, maxLead);
        const float ty = minY + std::clamp(lead * (minY - lastMinY), -maxLead, maxLead);
        const float k = rAlpha + (follow - rAlpha) * moving;
        roiX += (tx - roiX) * k;
        roiY += (ty - roiY) * k;
        roiW += (rawRoiW - roiW) * rAlpha;
        roiH += (rawRoiH - roiH) * rAlpha;
    }
    lastMinX = minX;
    lastMinY = minY;

    track.w = w;
    track.h = h;
    track.face.sourceMs = timestamp;
    prevRawPts = cand;
    if (resetFiltersForRelock) {
        for (auto& f : fx) f.Reset();
        for (auto& f : fy) f.Reset();
    } else if (fx[1].primed) {
        // Rigid head motion is coherent across the whole mesh, so a robust
        // median of 468 displacements is far less noisy than any single point.
        // Move every filter state by it first: One-Euro then only smooths the
        // per-point residual, and makeup stays glued to the eyes during a turn
        // instead of trailing ~2 frames behind. A soft dead zone keeps the
        // correlated sub-pixel crop jitter out when sitting still.
        std::array<float, FaceLandmarks::kCount> ddx, ddy;
        int n = 0;
        for (int i = 0; i < FaceLandmarks::kCount; ++i) {
            const float cx = cand[i * 2], cy = cand[i * 2 + 1];
            if (cx < 0.0f || cx > 1.0f || cy < 0.0f || cy > 1.0f) continue;
            ddx[n] = (cx - fx[i].xPrev) * w;
            ddy[n] = (cy - fy[i].xPrev) * h;
            ++n;
        }
        if (n > 40) {
            std::nth_element(ddx.begin(), ddx.begin() + n / 2, ddx.begin() + n);
            std::nth_element(ddy.begin(), ddy.begin() + n / 2, ddy.begin() + n);
            const float mx = ddx[n / 2], my = ddy[n / 2];
            const float len = std::sqrt(mx * mx + my * my);
            const float t = std::clamp((len - 0.35f) / 1.15f, 0.0f, 1.0f);
            const float gain = (partialFace ? 0.6f : 1.0f) * t * t * (3.0f - 2.0f * t);
            for (int i = 0; i < FaceLandmarks::kCount; ++i) {
                fx[i].xPrev += gain * mx / w;
                fy[i].xPrev += gain * my / h;
            }
        }
    }
    for (int i = 0; i < FaceLandmarks::kCount; ++i) {
        const float nx = cand[i * 2], ny = cand[i * 2 + 1];
        if (nx < 0.0f || nx > 1.0f || ny < 0.0f || ny > 1.0f) ++frameBad;
        face.pts[i * 2] = fx[i].Filter(nx, timestamp, motionAlpha, cutoffScale, betaScale);
        face.pts[i * 2 + 1] = fy[i].Filter(ny, timestamp, motionAlpha, cutoffScale, betaScale);
    }
    // Commit once, only after mesh validation, before Loop publishes nextCrop.
    // A YuNet miss followed by a good old-ROI mesh starts a short retry window;
    // no later stable mesh can promote that window to the normal/long cadence.
    if (runDetector) {
        roiFrames = 0;
        retryDetection = usedRoiTrack;
    } else {
        ++roiFrames;
    }
    const bool stable = !retryDetection && stableMotion && !partialFace &&
                        score && faceScore >= 0.90f && face.weight > 0.90f;
    stableFrames = stable ? std::min(stableFrames + 1, kStableStreak) : 0;
    return true;
}

void FaceTracker::Impl::Loop() {
    InputFrame local;
    uint64_t historyGeneration = 0;
    for (;;) {
        uint64_t epoch;
        {
            std::unique_lock<std::mutex> lk(mu);
            cv.wait(lk, [this] { return quit || pending; });
            if (quit) return;
            std::swap(local, frame);
            epoch = generation;
            pending = false;
            busy = true;
        }
        const double t0 = NowMs();
        frameMaxScore = 0.0f;
        frameBad = 0;
        if (epoch != historyGeneration ||
            (track.face.valid && !track.Fresh(local.w, local.h, local.seq, local.sourceMs)))
            ResetTrack();
        historyGeneration = epoch;
        bool hit = false;
        bool attempted = false;
        try {
            if (t0 >= local.sourceMs && t0 - local.sourceMs <= 150.0) {
                hit = RunOnce(local);
                attempted = true;
            }
        } catch (const Ort::Exception& e) {
            Logf("[face] inference failed: %s", e.what());
        }
        if (!hit) {
            // Graceful hold + smooth fade-out: bridge brief half-face / occlusion
            // misses cleanly without 1-frame strobe drops. Never reuse ROI while holding
            // so every missed frame runs full-frame YuNet to re-lock immediately.
            const double missMs = local.sourceMs - track.face.sourceMs;
            if (attempted && track.face.valid && missMs <= 480.0 && track.face.weight > 0.03f) {
                ResetDetectionCadence();
                track.face.held = true;
                if (missMs <= 200.0) {
                    // Grace hold: practically steady across 1..6 frame detector flickers.
                    track.face.weight *= 0.985f;
                } else {
                    // Smooth fade-out if face truly left the frame.
                    track.face.weight *= 0.84f;
                }
            } else {
                ResetTrack();
            }
        }
        // Two-stage hand-over-mouth occlusion: runs ONLY when lipstick/teeth is
        // enabled. When no hand is active, Stage-1 runs every 2nd frame (~6.5ms avg)
        // and Stage-2 only runs if a palm candidate is near the mouth (0ms otherwise).
        // While a verified hand IS masking the mouth, track every frame at 30fps.
        const bool runHandNow = palm && hand && track.face.valid && local.palmCols > 0 &&
                                (track.face.hasHandMask || (handFrame % 2) == 0);
        ++handFrame;
        if (runHandNow) {
            bool hasHand = false;
            float palmScore = 0.0f, presence = 0.0f;
            std::array<float, FaceLandmarks::kHandKeypoints * 2> pts{};
            DetectAndVerifyHand(local.palmPixels.data(), local.palmCols, local.palmRows,
                                local.palmCols * 4, track.face, hasHand, palmScore, presence, pts);
            if (hasHand) {
                const bool instant = (palmScore >= 0.78f && presence >= 0.95f);
                if (track.face.hasHandMask) {
                    // Light temporal smoothing on 21 hand joints to kill 1px jitter
                    // while keeping fast finger movement responsive.
                    for (size_t i = 0; i < pts.size(); ++i)
                        track.face.handPts[i] = 0.72f * pts[i] + 0.28f * track.face.handPts[i];
                    track.face.handScore = palmScore;
                    track.face.handPresence = presence;
                    handMissStreak = 0;
                } else if (instant || ++handEnterStreak >= 2) {
                    track.face.handPts = pts;
                    track.face.hasHandMask = true;
                    track.face.mouthCovered = true;
                    track.face.handScore = palmScore;
                    track.face.handPresence = presence;
                    handEnterStreak = 0;
                    handMissStreak = 0;
                }
            } else {
                handEnterStreak = 0;
                // Bridge 1 brief frame miss during fast hand waving, then clear cleanly.
                if (track.face.hasHandMask && ++handMissStreak < 2) {
                    track.face.handScore = palmScore;
                    track.face.handPresence = presence;
                } else {
                    track.face.hasHandMask = false;
                    track.face.mouthCovered = false;
                    track.face.handScore = palmScore;
                    track.face.handPresence = presence;
                    handMissStreak = 0;
                }
            }
            if (track.face.hasHandMask != lastHandLogged) {
                lastHandLogged = track.face.hasHandMask;
                Logf("[HAND] mask=%d palm=%.2f pres=%.2f",
                     track.face.hasHandMask ? 1 : 0, palmScore, presence);
            }
        } else if (!handEnabled.load(std::memory_order_relaxed) || local.palmCols == 0) {
            track.face.hasHandMask = false;
            track.face.mouthCovered = false;
            track.face.handScore = 0.0f;
            track.face.handPresence = 0.0f;
            handEnterStreak = 0;
            handMissStreak = 0;
        }
        const double ms = NowMs() - t0;
        const auto& face = track.face;
        const MeshCrop crop = CanReuseRoi() ? MakeCrop(roiX, roiY, roiW, roiH,
                                                      local.w, local.h) : MeshCrop{};
        {
            std::lock_guard<std::mutex> lk(mu);
            if (epoch != generation || quit) {
                busy = false;
                cv.notify_all();
                continue;
            }
            published = track;
            nextCrop = crop;
            completedSourceMs = local.sourceMs;
            completedSeq = local.seq;
            hasCompleted = true;
            statFrames++;
            statMaxScore = std::max(statMaxScore, frameMaxScore);
            statBad += frameBad;
            statSum += ms;
            statMax = std::max(statMax, ms);
            if (statSamples.size() < 600) statSamples.push_back(ms);
            if (hit) {
                ++statHits;
                ++jitterN;
                for (int s = 0; s < 5; ++s) {
                    const int i = kSamplePts[s] * 2;
                    const double raw = prevRawPts[i], smooth = face.pts[i];
                    rawS[s] += raw;
                    rawQ[s] += raw * raw;
                    smS[s] += smooth;
                    smQ[s] += smooth * smooth;
                }
            }
            busy = false;
        }
        cv.notify_all();
    }
}

// ---------------------------------------------------------------- public

FaceTracker::FaceTracker() : impl_(std::make_unique<Impl>()) {}
FaceTracker::~FaceTracker() { Shutdown(); }

bool FaceTracker::Init(const std::string& modelDir, std::string& err) {
    // Delay-loaded onnxruntime.dll: probe it first so a missing DLL reports a
    // readable error instead of an access violation inside OrtGetApiBase().
    if (!LoadLibraryA("onnxruntime.dll")) {
        err = "onnxruntime.dll not found next to the executable";
        return false;
    }
    const std::wstring wideDir = NarrowPathToWide(modelDir);
    const std::wstring detPath = wideDir + L"\\face_detection_yunet_2023mar.onnx";
    const std::wstring meshPath = wideDir + L"\\face_landmark_468.onnx";
    if (GetFileAttributesW(detPath.c_str()) == INVALID_FILE_ATTRIBUTES) {
        err = "models\\face_detection_yunet_2023mar.onnx missing";
        return false;
    }
    if (GetFileAttributesW(meshPath.c_str()) == INVALID_FILE_ATTRIBUTES) {
        err = "models\\face_landmark_468.onnx missing";
        return false;
    }

    int fallbackThreads = 2;
    try {
        impl_->ortState = ort_shared::Acquire(err);
        if (!impl_->ortState || !impl_->ortState->env) return false;
        unsigned hw = std::thread::hardware_concurrency();
        if (hw == 0) hw = 4;
        fallbackThreads = (int)(hw >= 8 ? 4u : 2u);
        // YuNet runs intermittently on 640x640: disable CPU arena so its
        // ~25 MB activation peak returns immediately to Windows after detection.
        ort_shared::ConfigureSessionOptions(*impl_->ortState, impl_->detOpts,
                                            /*useSharedArena=*/false, fallbackThreads);
        // FaceMesh runs at 30 Hz on 192x192: share the process-wide kSameAsRequested arena.
        ort_shared::ConfigureSessionOptions(*impl_->ortState, impl_->meshOpts,
                                            /*useSharedArena=*/true, fallbackThreads);
    } catch (const std::exception& e) {
        err = std::string("ort env: ") + e.what();
        return false;
    }

    if (!Impl::MakeSession(*impl_->ortState->env, impl_->detOpts, detPath, impl_->det, err))
        return false;
    if (!Impl::MakeSession(*impl_->ortState->env, impl_->meshOpts, meshPath, impl_->mesh, err))
        return false;

    Impl::Collect(*impl_->det, impl_->detInNames, impl_->detOutNames, impl_->detInShape);
    Impl::Collect(*impl_->mesh, impl_->meshInNames, impl_->meshOutNames, impl_->meshInShape);
    // MediaPipe exports NHWC: [1, H, W, 3].
    if (impl_->meshInShape.size() == 4) {
        if (impl_->meshInShape[1] > 0) impl_->meshH = (int)impl_->meshInShape[1];
        if (impl_->meshInShape[2] > 0) impl_->meshW = (int)impl_->meshInShape[2];
    }
    // Optional two-stage hand detector (Stage-1 palm + Stage-2 21-pt hand pose)
    // for zero-false-positive pixel-level hand-over-mouth occlusion. Both models
    // must be present so Stage-1 never runs unverified.
    const std::wstring palmPath = wideDir + L"\\palm_detection_mediapipe_2023feb.onnx";
    const std::wstring handPath = wideDir + L"\\handpose_estimation_mediapipe_2023feb.onnx";
    if (GetFileAttributesW(palmPath.c_str()) != INVALID_FILE_ATTRIBUTES &&
        GetFileAttributesW(handPath.c_str()) != INVALID_FILE_ATTRIBUTES) {
        try {
            ort_shared::ConfigureSessionOptions(*impl_->ortState, impl_->palmOpts,
                                                /*useSharedArena=*/true, fallbackThreads);
            ort_shared::ConfigureSessionOptions(*impl_->ortState, impl_->handOpts,
                                                /*useSharedArena=*/true, fallbackThreads);
            std::string palmErr, handErr;
            if (Impl::MakeSession(*impl_->ortState->env, impl_->palmOpts, palmPath,
                                  impl_->palm, palmErr) &&
                Impl::MakeSession(*impl_->ortState->env, impl_->handOpts, handPath,
                                  impl_->hand, handErr)) {
                Impl::Collect(*impl_->palm, impl_->palmInNames, impl_->palmOutNames,
                              impl_->palmInShape);
                Impl::Collect(*impl_->hand, impl_->handInNames, impl_->handOutNames,
                              impl_->handInShape);
                Logf("[HAND] two-stage palm+handpose detector ready");
            } else {
                impl_->palm.reset();
                impl_->hand.reset();
                Logf("[HAND] two-stage detector unavailable: %s %s", palmErr.c_str(), handErr.c_str());
            }
        } catch (const std::exception& e) {
            impl_->palm.reset();
            impl_->hand.reset();
            Logf("[HAND] two-stage detector unavailable: %s", e.what());
        }
    } else {
        Logf("[HAND] hand occlusion models missing; hand occlusion disabled");
    }
    impl_->Start();
    return true;
}

void FaceTracker::Shutdown() {
    if (!impl_) return;
    if (impl_->worker.joinable()) {
        {
            std::lock_guard<std::mutex> lk(impl_->mu);
            impl_->quit = true;
            impl_->pending = false;
        }
        impl_->cv.notify_all();
        impl_->worker.join();
    }
    impl_->palm.reset();
    impl_->hand.reset();
    impl_->det.reset();
    impl_->mesh.reset();
    impl_->ortState.reset();
    std::vector<uint8_t>().swap(impl_->frame.pixels);
    std::vector<uint8_t>().swap(impl_->frame.palmPixels);
    std::vector<float>().swap(impl_->meshBuf);
    std::vector<float>().swap(impl_->palmBuf);
    std::vector<float>().swap(impl_->handBuf);
    ort_shared::TrimHeap();
}

void FaceTracker::SetHandOcclusionEnabled(bool enabled) {
    if (impl_) impl_->handEnabled.store(enabled, std::memory_order_relaxed);
}

void FaceTracker::ResetTemporal() {
    std::lock_guard<std::mutex> lk(impl_->mu);
    impl_->ResetLocked();
}

void FaceTracker::Submit(const uint8_t* bgra, int width, int height, int stride, uint64_t seq,
                         double sourceMs) {
    if (!impl_ || !bgra || width <= 0 || height <= 0 || stride / 4 < width) return;
    const double timestamp = sourceMs == 0 ? NowMs() : sourceMs;
    if (!std::isfinite(timestamp)) return;
    {
        std::lock_guard<std::mutex> lk(impl_->mu);
        if (impl_->quit || !impl_->worker.joinable()) return;
        if (impl_->submittedW && (width != impl_->submittedW || height != impl_->submittedH))
            impl_->ResetLocked();
        // While busy, the next crop is not yet known: keep the full source so
        // the worker can also re-detect. Always replace an older pending frame.
        MeshCrop crop{};
        if (!impl_->busy && impl_->published.Fresh(width, height, seq, timestamp))
            crop = impl_->nextCrop;
        impl_->CheckMotion(bgra, width, height, stride, seq);
        const bool needPalm = impl_->palm && impl_->hand &&
                              impl_->handEnabled.load(std::memory_order_relaxed);
        impl_->frame.Copy(bgra, width, height, stride, crop, needPalm);
        impl_->frame.sourceMs = timestamp;
        impl_->frame.seq = seq;
        impl_->submittedW = width;
        impl_->submittedH = height;
        impl_->submittedSeq = seq;
        impl_->pending = true;
    }
    impl_->cv.notify_all();
}

FaceLandmarks FaceTracker::Latest() const {
    std::lock_guard<std::mutex> lk(impl_->mu);
    return impl_->LatestLocked(impl_->submittedSeq);
}

FaceLandmarks FaceTracker::WaitLatest(uint64_t targetSeq, int maxWaitMs) const {
    std::unique_lock<std::mutex> lk(impl_->mu);
    if (maxWaitMs > 0) {
        const uint64_t epoch = impl_->generation;
        impl_->cv.wait_for(lk, std::chrono::milliseconds(maxWaitMs), [&] {
            return impl_->quit || epoch != impl_->generation ||
                   (impl_->hasCompleted && impl_->completedSeq >= targetSeq);
        });
        if (epoch != impl_->generation) return {};
    }
    return impl_->LatestLocked(targetSeq);
}

FaceLandmarks FaceTracker::WaitLatestSmooth(uint64_t targetSeq, int firstWaitMs,
                                           int totalWaitMs) const {
    using namespace std::chrono;
    const auto start = steady_clock::now();
    totalWaitMs = std::max(0, totalWaitMs);
    firstWaitMs = std::clamp(firstWaitMs, 0, totalWaitMs);
    std::unique_lock<std::mutex> lk(impl_->mu);
    const uint64_t epoch = impl_->generation;
    auto done = [&] {
        return impl_->quit || epoch != impl_->generation ||
               (impl_->hasCompleted && impl_->completedSeq >= targetSeq);
    };
    if (firstWaitMs > 0) impl_->cv.wait_until(lk, start + milliseconds(firstWaitMs), done);
    if (epoch != impl_->generation) return {};
    const auto candidate = impl_->LatestLocked(targetSeq, true);
    if (done() || firstWaitMs == totalWaitMs ||
        (candidate.valid && !candidate.held && candidate.seq == impl_->reusableSeq)) return candidate;

    // Motion or a skipped frame: spend the remaining budget on the target.
    impl_->cv.wait_until(lk, start + milliseconds(totalWaitMs), done);
    if (epoch != impl_->generation) return {};
    return impl_->LatestLocked(targetSeq, true);
}

void FaceTracker::WaitIdle() {
    if (!impl_) return;
    std::unique_lock<std::mutex> lk(impl_->mu);
    impl_->cv.wait(lk, [this] { return !impl_->busy && !impl_->pending; });
}

FaceTracker::Stats FaceTracker::TakeStats() {
    std::lock_guard<std::mutex> lk(impl_->mu);
    Stats s;
    s.frames = impl_->statFrames;
    s.hits = impl_->statHits;
    s.badCoords = impl_->statBad;
    s.maxScore = impl_->statMaxScore;
    s.maxMs = impl_->statMax;
    if (impl_->statFrames > 0) s.avgMs = impl_->statSum / impl_->statFrames;
    if (!impl_->statSamples.empty()) {
        std::vector<double> v = impl_->statSamples;
        std::sort(v.begin(), v.end());
        s.p95Ms = v[(size_t)((double)(v.size() - 1) * 0.95)];
    }
    if (impl_->jitterN > 2) {
        double jr = 0, js = 0;
        for (int s = 0; s < 5; ++s) {
            const double n = (double)impl_->jitterN;
            const double mr = impl_->rawS[s] / n, ms = impl_->smS[s] / n;
            jr += std::sqrt(std::max(0.0, impl_->rawQ[s] / n - mr * mr));
            js += std::sqrt(std::max(0.0, impl_->smQ[s] / n - ms * ms));
        }
        s.jitterRaw = jr / 5.0;
        s.jitterSmooth = js / 5.0;
    }
    impl_->jitterN = 0;
    for (int s = 0; s < 5; ++s) { impl_->rawS[s] = impl_->rawQ[s] = impl_->smS[s] = impl_->smQ[s] = 0; }
    impl_->statFrames = impl_->statHits = impl_->statBad = 0;
    impl_->statMaxScore = 0.0f;
    impl_->statSum = impl_->statMax = 0;
    impl_->statSamples.clear();
    return s;
}

namespace {
std::string toUtf8(const wchar_t* w) {
    char buf[512];
    WideCharToMultiByte(CP_UTF8, 0, w, -1, buf, sizeof(buf), nullptr, nullptr);
    return buf;
}
}  // namespace

bool FaceTracker::DescribeModels(const std::string& modelDir, std::string& out) {
    if (!LoadLibraryA("onnxruntime.dll")) {
        out = "onnxruntime.dll not found next to the executable\n";
        return false;
    }
    try {
        std::string acquireErr;
        auto state = ort_shared::Acquire(acquireErr);
        if (!state || !state->env) {
            out = acquireErr + "\n";
            return false;
        }
        Ort::SessionOptions opts;
        ort_shared::ConfigureSessionOptions(*state, opts, /*useSharedArena=*/false, 2);
        Ort::AllocatorWithDefaultOptions alloc;

        const std::wstring dir = NarrowPathToWide(modelDir);
        auto describe = [&](const wchar_t* file) {
            const std::wstring full = dir + L"\\" + file;
            Ort::Session s(*state->env, full.c_str(), opts);
            out += toUtf8(file) + ": 1 input, " + std::to_string(s.GetOutputCount()) + " outputs\n";
            auto elem = [](ONNXTensorElementDataType t) -> const char* {
                switch (t) {
                    case ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT: return "float32";
                    case ONNX_TENSOR_ELEMENT_DATA_TYPE_UINT8: return "uint8";
                    case ONNX_TENSOR_ELEMENT_DATA_TYPE_INT32: return "int32";
                    case ONNX_TENSOR_ELEMENT_DATA_TYPE_INT64: return "int64";
                    default: return "other";
                }
            };
            {
                auto ti = s.GetInputTypeInfo(0).GetTensorTypeAndShapeInfo();
                auto shape = ti.GetShape();
                out += "  in  " + std::string(s.GetInputNameAllocated(0, alloc).get()) + " [";
                for (auto v : shape) out += std::to_string((int)v) + ",";
                out += "] " + std::string(elem(ti.GetElementType())) + "\n";
            }
            for (size_t i = 0; i < s.GetOutputCount(); ++i) {
                auto ti = s.GetOutputTypeInfo(i).GetTensorTypeAndShapeInfo();
                auto shape = ti.GetShape();
                out += "  out " + std::string(s.GetOutputNameAllocated(i, alloc).get()) + " [";
                for (auto v : shape) out += std::to_string((int)v) + ",";
                out += "] " + std::string(elem(ti.GetElementType())) + "\n";
            }
        };
        describe(L"face_detection_yunet_2023mar.onnx");
        describe(L"face_landmark_468.onnx");
    } catch (const std::exception& e) {
        out += std::string("error: ") + e.what() + "\n";
        return false;
    }
    return true;
}
