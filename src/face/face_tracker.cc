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
#include <cstring>
#include <mutex>
#include <thread>
#include <vector>

#include "onnxruntime_cxx_api.h"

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

constexpr int kDetectShortSide = 320;  // YuNet input short side
constexpr int kMeshSize = 192;         // FaceMesh input
constexpr float kScoreThreshold = 0.60f;

double NowMs() {
    return (double)GetTickCount64();
}

// Bilinear resize of an 8-bit BGRA image into a planar float RGB buffer,
// optionally carrying a scale/offset so callers can map coordinates back.
void ResizeToPlanarRgb(const uint8_t* bgra, int w, int h, int stride, int dstW, int dstH,
                       std::vector<float>& out) {
    out.resize((size_t)dstW * dstH * 3);
    const float sx = (float)w / (float)dstW;
    const float sy = (float)h / (float)dstH;
    for (int y = 0; y < dstH; ++y) {
        const float fy = std::min((float)h - 1.0f, (y + 0.5f) * sy - 0.5f);
        const int y0 = (int)fy;
        const int y1 = std::min(h - 1, y0 + 1);
        const float wy = fy - (float)y0;
        float* r0 = out.data() + (size_t)y * dstW;
        float* g0 = out.data() + (size_t)dstW * dstH + (size_t)y * dstW;
        float* b0 = out.data() + (size_t)dstW * dstH * 2 + (size_t)y * dstW;
        for (int x = 0; x < dstW; ++x) {
            const float fx = std::min((float)w - 1.0f, (x + 0.5f) * sx - 0.5f);
            const int x0 = (int)fx;
            const int x1 = std::min(w - 1, x0 + 1);
            const float wx = fx - (float)x0;
            const uint8_t* p00 = bgra + (size_t)y0 * stride + (size_t)x0 * 4;
            const uint8_t* p01 = bgra + (size_t)y0 * stride + (size_t)x1 * 4;
            const uint8_t* p10 = bgra + (size_t)y1 * stride + (size_t)x0 * 4;
            const uint8_t* p11 = bgra + (size_t)y1 * stride + (size_t)x1 * 4;
            const float w00 = (1 - wx) * (1 - wy), w01 = wx * (1 - wy);
            const float w10 = (1 - wx) * wy, w11 = wx * wy;
            // BGR in memory -> RGB planes
            const float b = p00[0] * w00 + p01[0] * w01 + p10[0] * w10 + p11[0] * w11;
            const float g = p00[1] * w00 + p01[1] * w01 + p10[1] * w10 + p11[1] * w11;
            const float r = p00[2] * w00 + p01[2] * w01 + p10[2] * w10 + p11[2] * w11;
            r0[x] = r;
            g0[x] = g;
            b0[x] = b;
        }
    }
}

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

    float Filter(float x, double t) {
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
        const float cutoff = minCutoff + beta * std::fabs(dxHat);
        const float a = Alpha(cutoff, dt);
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
    Ort::Env env;
    Ort::SessionOptions opts;
    std::unique_ptr<Ort::Session> det;
    std::unique_ptr<Ort::Session> mesh;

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
    std::vector<uint8_t> frame;
    int fw = 0, fh = 0, fstride = 0;
    uint64_t fseq = 0;

    FaceLandmarks published;
    OneEuro fx[FaceLandmarks::kCount];
    OneEuro fy[FaceLandmarks::kCount];
    std::array<float, FaceLandmarks::kCount * 2> prevRawPts{};
    bool hasPrevTrack = false;
    int framesSinceDetect = 99;
    int badJumpStreak = 0;
    float prevBoxX = 0.0f, prevBoxY = 0.0f, prevBoxW = 0.0f, prevBoxH = 0.0f;
    uint64_t lastPublishedSeq = 0;
    double lastFadeMs = 0.0;
    bool diagDone = false;
    bool meshDiagDone = false;
    bool dumpDone = false;
    bool clsDumpDone = false;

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

    // Runs both models on the frame currently in `frame` and updates `published`.
    bool RunOnce(const uint8_t* bgra, int w, int h, int stride, uint64_t seq, double timestamp);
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

bool FaceTracker::Impl::RunOnce(const uint8_t* bgra, int w, int h, int stride, uint64_t seq,
                                double timestamp) {
    // One-shot diagnostic (YUNET_PROBE=1): the export does not document its input
    // convention. OpenCV feeds BGR 0..255 after padding to a multiple of 32, so
    // measure all four conventions and report cls/obj maxima.
    if (getenv("YUNET_PROBE") && !diagDone) {
        diagDone = true;
        static const char* names[4] = {"RGB 0..255", "BGR 0..255", "RGB 0..1", "BGR 0..1"};
        for (int v = 0; v < 4; ++v) {
            std::vector<float> buf;
            FillLetterbox(bgra, w, h, stride, 640, 640, buf);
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
    // YuNet costs ~20 ms while FaceMesh costs ~14 ms. Once we have a clean lock,
    // reuse the previous landmark bounding box as ROI for 4 frames and only
    // re-run YuNet every 5th frame (or immediately upon loss/jump), cutting
    // steady-state inference roughly in half.
    float fx0 = 0.0f, fy0 = 0.0f, fw = 0.0f, fh = 0.0f;
    bool usedRoiTrack = false;
    double tDetMs = 0.0;
    FaceBox best;

    const bool canReuseRoi =
        hasPrevTrack && framesSinceDetect < 10 && !getenv("YUNET_PROBE") && !getenv("DUMP_DET") &&
        !getenv("DUMP_CLS") && !getenv("YUNET_RAW") && prevBoxW > 0.04f && prevBoxH > 0.04f;

    if (canReuseRoi) {
        fx0 = prevBoxX;
        fy0 = prevBoxY;
        fw = prevBoxW;
        fh = prevBoxH;
        usedRoiTrack = true;
        ++framesSinceDetect;
    } else {
        static std::vector<float> detBuf;
        const Letterbox lb = FillLetterbox(bgra, w, h, stride, 640, 640, detBuf);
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
                    if (getenv("YUNET_RAW") && score > top1Cls) {
                        top1Cls = score;
                        top1Stride = st;
                        top1R = r; top1C = c;
                        for (int q = 0; q < 4; ++q) top1Box[q] = box[i * 4 + q];
                    }
                    statMaxScore = std::max(statMaxScore, score);
                    if (score < kScoreThreshold || score <= best.score) continue;
                    // Official OpenCV Zoo YuNet (2023mar) anchor-free decode:
                    //   cx = (col + dx) * stride, cy = (row + dy) * stride
                    //   bw = exp(dw) * stride,    bh = exp(dh) * stride
                    const float cx = ((float)c + box[i * 4 + 0]) * (float)st;
                    const float cy = ((float)r + box[i * 4 + 1]) * (float)st;
                    const float bw = std::exp(std::max(-4.0f, std::min(6.0f, box[i * 4 + 2]))) * (float)st;
                    const float bh = std::exp(std::max(-4.0f, std::min(6.0f, box[i * 4 + 3]))) * (float)st;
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
        if (best.score <= 0.0f || best.w < 8.0f || best.h < 8.0f) {
            hasPrevTrack = false;
            framesSinceDetect = 99;
            published.valid = false;
            published.seq = seq;
            const float a = 1.0f - std::exp(-(float)16.0 / 1000.0f * 8.0f);
            published.weight += (0.0f - published.weight) * a;
            lastPublishedSeq = seq;
            return true;
        }
        fx0 = best.x / 640.0f;
        fy0 = best.y / 640.0f;
        fw = best.w / 640.0f;
        fh = best.h / 640.0f;
        framesSinceDetect = 0;
    }

    Ort::MemoryInfo mem = Ort::MemoryInfo::CreateCpu(OrtArenaAllocator, OrtMemTypeDefault);
    // ---------------- 2. FaceMesh on a true SQUARE pixel ROI ----------------
    // MediaPipe FaceMesh expects an unstretched square crop (1.5x face box
    // side in pixels) centred on the face, independent of 16:9 vs 1:1 aspect.
    const float boxWpx = fw * (float)w;
    const float boxHpx = fh * (float)h;
    const float sideF = std::max(48.0f, std::min((float)std::max(w, h),
                                                 std::max(boxWpx, boxHpx) * 1.50f));
    const int rw = (int)std::lround(sideF);
    const int rh = rw;
    const float centerXpx = (fx0 + fw * 0.5f) * (float)w;
    const float centerYpx = (fy0 + fh * 0.5f) * (float)h;
    const float rx = centerXpx - (float)rw * 0.5f;
    const float ry = centerYpx - (float)rh * 0.5f;
    if (getenv("FACE_DEBUG")) {
        static int kk = 0;
        if (kk < 6) {
            ++kk;
            Logf("[roi] track=%d box=%.3f,%.3f %.3fx%.3f crop=%.0f,%.0f %dx%d",
                 usedRoiTrack ? 1 : 0, fx0, fy0, fw, fh, rx, ry, rw, rh);
        }
    }

    static std::vector<float> meshBuf;
    const int mw = meshW, mh = meshH;
    meshBuf.assign((size_t)mw * mh * 3, 0.0f);
    // True bilinear ROI sampling into 192x192 FaceMesh input: eliminates
    // nearest-neighbor sub-pixel spatial aliasing and reduces landmark jitter.
    const float stepY = (float)rh / (float)mh;
    const float stepX = (float)rw / (float)mw;
    for (int y = 0; y < mh; ++y) {
        const float fy = std::max(0.0f, std::min((float)(h - 1), ry + (y + 0.5f) * stepY - 0.5f));
        const int y0 = (int)fy;
        const int y1 = std::min(h - 1, y0 + 1);
        const float wy = fy - (float)y0;
        const float iwy = 1.0f - wy;
        const uint8_t* row0 = bgra + (size_t)y0 * stride;
        const uint8_t* row1 = bgra + (size_t)y1 * stride;
        for (int x = 0; x < mw; ++x) {
            const float fx =
                std::max(0.0f, std::min((float)(w - 1), rx + (x + 0.5f) * stepX - 0.5f));
            const int x0 = (int)fx;
            const int x1 = std::min(w - 1, x0 + 1);
            const float wx = fx - (float)x0;
            const float iwx = 1.0f - wx;
            const uint8_t* p00 = row0 + (size_t)x0 * 4;
            const uint8_t* p01 = row0 + (size_t)x1 * 4;
            const uint8_t* p10 = row1 + (size_t)x0 * 4;
            const uint8_t* p11 = row1 + (size_t)x1 * 4;
            const float w00 = iwx * iwy, w01 = wx * iwy, w10 = iwx * wy, w11 = wx * wy;
            float* d = meshBuf.data() + ((size_t)y * mw + x) * 3;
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
    if (getenv("MESH_PROBE") && !meshDiagDone) {
        meshDiagDone = true;
        static const char* mn[5] = {"RGB 0..1", "BGR 0..1", "RGB 0..255", "BGR 0..255", "RGB -1..1"};
        for (int v = 0; v < 5; ++v) {
            std::vector<float> b2 = meshBuf;
            const size_t n3 = (size_t)256 * 256;
            if (v == 1 || v == 3) {
                for (size_t p3 = 0; p3 < n3; ++p3) std::swap(b2[p3 * 3 + 0], b2[p3 * 3 + 2]);
            }
            if (v == 2 || v == 3) {
                for (auto& c3 : b2) c3 *= 255.0f;
            }
            if (v == 4) {
                for (auto& c3 : b2) c3 = c3 * 2.0f - 1.0f;
            }
            std::vector<int64_t> md = {1, 256, 256, 3};
            Ort::Value mi2 = Ort::Value::CreateTensor<float>(mem, b2.data(), b2.size(), md.data(), md.size());
            std::vector<const char*> i2, o2;
            for (auto& s3 : meshInNames) i2.push_back(s3.c_str());
            for (auto& s3 : meshOutNames) o2.push_back(s3.c_str());
            auto r2 = mesh->Run(Ort::RunOptions{nullptr}, i2.data(), &mi2, 1, o2.data(), o2.size());
            const float* sc = r2[1].GetTensorMutableData<float>();
            const float* l0 = r2[0].GetTensorMutableData<float>();
            float lmn = 1e9f, lmx = -1e9f;
            for (int q = 0; q < 468; ++q) {
                lmn = std::min(lmn, std::min(l0[q*3], l0[q*3+1]));
                lmx = std::max(lmx, std::max(l0[q*3], l0[q*3+1]));
            }
            Logf("[mesh] %-11s logit %8.2f  lm0 %.3f,%.3f  xy %.2f..%.2f", mn[v], sc[0], l0[0], l0[1], lmn, lmx);
        }
    }
    const double tMesh0 = NowMs();
    auto meshOuts = mesh->Run(Ort::RunOptions{nullptr}, mIn.data(), &meshIn, 1, mOut.data(),
                              mOut.size());


    const double tMeshMs = NowMs() - tMesh0;
    if (getenv("FACE_DEBUG")) { static int tt = 0; if (tt < 4) { ++tt; Logf("[timing] det %.1f ms  mesh %.1f ms", tDetMs, tMeshMs); } }
    const float* lm = meshOuts[0].GetTensorMutableData<float>();
    const float* score = meshOuts.size() > 1 ? meshOuts[1].GetTensorMutableData<float>() : nullptr;
    // Identity_1 is a raw logit (measured -16 on a bad crop), so squash it.
    const float faceScore = score ? 1.0f / (1.0f + std::exp(-score[0])) : 1.0f;

    if (getenv("FACE_DEBUG")) {
        static int dbg = 0;
        if (dbg < 5) {
            ++dbg;
            Logf("[face] box=%.3f,%.3f %.3fx%.3f (score %.2f) mesh=%.3f", fx0, fy0, fw, fh,
                 best.score, faceScore);
        }
    }
    // MediaPipe tflite returns normalised [0,1]; exports that return crop pixels
    // are detected once by looking at the value range.
    static float lmScaleX = 0.0f;
    if (lmScaleX == 0.0f) {
        float mxv = -1e9f;
        for (int i = 0; i < 468; ++i) mxv = std::max(mxv, std::max(lm[i * 3], lm[i * 3 + 1]));
        lmScaleX = (mxv > 2.0f) ? 1.0f / (float)mw : 1.0f;
        Logf("[face] landmark scale %.5f (max %.2f, mesh %dx%d)", lmScaleX, mxv, mw, mh);
    }
    const float invW = lmScaleX, invH = lmScaleX;

    // Validity from geometry + mesh confidence: a real mesh puts nearly all 468
    // points inside the crop. When tracking from previous ROI, require a strict
    // in-crop ratio so drift forces an immediate YuNet re-detect next frame.
    int inside = 0;
    for (int i = 0; i < 468; ++i) {
        const float qx = lm[i * 3] * invW;
        const float qy = lm[i * 3 + 1] * invH;
        if (qx > -0.15f && qx < 1.15f && qy > -0.15f && qy < 1.15f) ++inside;
    }
    const bool geomOk = (inside > (usedRoiTrack ? 425 : 400));

    // Convert raw landmarks to full-frame normalised coordinates first so we can
    // check jump / occlusion / extreme yaw before touching One-Euro filters.
    std::array<float, FaceLandmarks::kCount * 2> cand{};
    float minX = 1.0f, minY = 1.0f, maxX = 0.0f, maxY = 0.0f;
    const bool swapXY = getenv("FACE_SWAP_XY") != nullptr;
    if (geomOk) {
        for (int i = 0; i < FaceLandmarks::kCount; ++i) {
            const float px = (swapXY ? lm[i * 3 + 1] : lm[i * 3 + 0]) * invW;
            const float py = (swapXY ? lm[i * 3 + 0] : lm[i * 3 + 1]) * invH;
            const float nx = ((float)rx + px * (float)rw) / (float)w;
            const float ny = ((float)ry + py * (float)rh) / (float)h;
            cand[i * 2 + 0] = nx;
            cand[i * 2 + 1] = ny;
            if (nx < minX) minX = nx;
            if (nx > maxX) maxX = nx;
            if (ny < minY) minY = ny;
            if (ny > maxY) maxY = ny;
        }
    }

    // Jump / occlusion rejection: compare 8 stable facial anchors against last
    // accepted frame normalised by inter-ocular distance. Rejects sudden
    // teleports caused by hands/glasses covering the face.
    bool accepted = geomOk;
    if (accepted && hasPrevTrack) {
        const float dxEye = prevRawPts[263 * 2 + 0] - prevRawPts[33 * 2 + 0];
        const float dyEye = prevRawPts[263 * 2 + 1] - prevRawPts[33 * 2 + 1];
        const float iod = std::sqrt(dxEye * dxEye + dyEye * dyEye);
        static const int kAnchors[8] = {1, 168, 33, 133, 362, 263, 61, 291};
        float dispSum = 0.0f;
        for (int id : kAnchors) {
            const float dx = cand[id * 2 + 0] - prevRawPts[id * 2 + 0];
            const float dy = cand[id * 2 + 1] - prevRawPts[id * 2 + 1];
            dispSum += std::sqrt(dx * dx + dy * dy);
        }
        const float meanDisp = dispSum / 8.0f;
        if (iod > 0.02f && meanDisp > 0.45f * iod) {
            // Sudden jump (hand occlusion / spurious box): hold previous smooth
            // landmarks for 1 frame and trigger YuNet re-detect next frame.
            ++badJumpStreak;
            framesSinceDetect = 99;
            if (badJumpStreak >= 2) {
                hasPrevTrack = false;
                accepted = false;
            } else {
                // Softly fade while holding last known position.
                published.seq = seq;
                published.weight *= 0.7f;
                lastPublishedSeq = seq;
                return true;
            }
        } else {
            badJumpStreak = 0;
        }
    } else if (!accepted) {
        hasPrevTrack = false;
        framesSinceDetect = 99;
        badJumpStreak = 0;
    }

    // Yaw symmetry guard: fade makeup smoothly on extreme side-profile turns so
    // lipstick/blusher never floats into the background.
    float yawFactor = 1.0f;
    if (accepted) {
        const float noseX = cand[1 * 2 + 0];
        const float dL = std::fabs(noseX - cand[234 * 2 + 0]);
        const float dR = std::fabs(cand[454 * 2 + 0] - noseX);
        const float dMax = std::max(dL, dR);
        const float sym = (dMax > 0.005f) ? (std::min(dL, dR) / dMax) : 0.0f;
        // Keep full strength up to ~35-40 deg three-quarter turns (normal
        // classroom glance at whiteboard); fade smoothly on extreme profiles.
        yawFactor = std::max(0.0f, std::min(1.0f, (sym - 0.04f) / 0.14f));
    }

    published.valid = accepted;
    published.yawFactor = yawFactor;
    published.seq = seq;

    const float target = accepted ? yawFactor : 0.0f;
    // 120 ms time constant: no visible pop when detection drops or head turns.
    const float k = 1.0f - std::exp(-(float)(timestamp - lastFadeMs) / 120.0f);
    published.weight += (target - published.weight) * std::max(0.0f, std::min(1.0f, k));
    lastFadeMs = timestamp;

    if (accepted) {
        prevRawPts = cand;
        hasPrevTrack = true;
        prevBoxX = std::max(0.0f, minX);
        prevBoxY = std::max(0.0f, minY);
        prevBoxW = std::max(0.01f, std::min(1.0f, maxX) - prevBoxX);
        prevBoxH = std::max(0.01f, std::min(1.0f, maxY) - prevBoxY);

        for (int i = 0; i < FaceLandmarks::kCount; ++i) {
            const float nx = cand[i * 2 + 0];
            const float ny = cand[i * 2 + 1];
            if (nx < 0.0f || nx > 1.0f || ny < 0.0f || ny > 1.0f) ++statBad;
            published.pts[i * 2 + 0] = fx[i].Filter(nx, timestamp);
            published.pts[i * 2 + 1] = fy[i].Filter(ny, timestamp);
        }
        // jitter probe: x of a few stable points, raw vs filtered
        for (int s = 0; s < 5; ++s) {
            const int pi = kSamplePts[s];
            rawS[s] += cand[pi * 2 + 0];
            rawQ[s] += (double)cand[pi * 2 + 0] * cand[pi * 2 + 0];
            smS[s] += published.pts[pi * 2 + 0];
            smQ[s] += (double)published.pts[pi * 2 + 0] * published.pts[pi * 2 + 0];
        }
        ++jitterN;
        published.boxX = prevBoxX;
        published.boxY = prevBoxY;
        published.boxW = prevBoxW;
        published.boxH = prevBoxH;
        ++statHits;
    } else {
        for (int i = 0; i < FaceLandmarks::kCount; ++i) {
            fx[i].Reset();
            fy[i].Reset();
        }
    }
    lastPublishedSeq = seq;
    return true;
}

void FaceTracker::Impl::Loop() {
    std::vector<uint8_t> local;
    for (;;) {
        uint64_t seq = 0;
        int w = 0, h = 0, stride = 0;
        {
            std::unique_lock<std::mutex> lk(mu);
            cv.wait(lk, [this] { return quit || pending; });
            if (quit) return;
            local.swap(frame);
            w = fw;
            h = fh;
            stride = fstride;
            seq = fseq;
            pending = false;
            busy = true;
        }
        const double t0 = NowMs();
        RunOnce(local.data(), w, h, stride, seq, t0);
        const double ms = NowMs() - t0;

        std::lock_guard<std::mutex> lk(mu);
        statFrames++;
        statSum += ms;
        statMax = std::max(statMax, ms);
        if (statSamples.size() < 600) statSamples.push_back(ms);
        busy = false;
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

    try {
        impl_->env = Ort::Env(ORT_LOGGING_LEVEL_WARNING, "beauty_vcam");
        // 36 ms/frame with 2 threads was the bottleneck on the 8 s live probe;
        // the machine has plenty of cores and inference runs off the render thread.
        // 8 spinning intra-op workers starved the render thread: measured
        // 7 ms -> 25 ms per frame in BeautyEngine::Process once tracking kicked
        // in, which made both the preview and the virtual camera stutter.
        // Four workers with spinning disabled keeps latency but stops the
        // busy-wait from eating the whole CPU.
        unsigned hw = std::thread::hardware_concurrency();
        if (hw == 0) hw = 4;
        impl_->opts.SetIntraOpNumThreads((int)(hw >= 8 ? 4u : 2u));
        impl_->opts.AddConfigEntry("session.intra_op.allow_spinning", "0");
        impl_->opts.AddConfigEntry("session.inter_op.allow_spinning", "0");
        impl_->opts.SetGraphOptimizationLevel(GraphOptimizationLevel::ORT_ENABLE_ALL);
    } catch (const std::exception& e) {
        err = std::string("ort env: ") + e.what();
        return false;
    }

    if (!Impl::MakeSession(impl_->env, impl_->opts, detPath, impl_->det, err)) return false;
    if (!Impl::MakeSession(impl_->env, impl_->opts, meshPath, impl_->mesh, err)) return false;

    Impl::Collect(*impl_->det, impl_->detInNames, impl_->detOutNames, impl_->detInShape);
    Impl::Collect(*impl_->mesh, impl_->meshInNames, impl_->meshOutNames, impl_->meshInShape);
    // MediaPipe exports NHWC: [1, H, W, 3].
    if (impl_->meshInShape.size() == 4) {
        if (impl_->meshInShape[1] > 0) impl_->meshH = (int)impl_->meshInShape[1];
        if (impl_->meshInShape[2] > 0) impl_->meshW = (int)impl_->meshInShape[2];
    }
    impl_->Start();
    return true;
}

void FaceTracker::Shutdown() {
    if (!impl_ || !impl_->worker.joinable()) return;
    {
        std::lock_guard<std::mutex> lk(impl_->mu);
        impl_->quit = true;
    }
    impl_->cv.notify_all();
    impl_->worker.join();
}

void FaceTracker::Submit(const uint8_t* bgra, int width, int height, int stride, uint64_t seq) {
    if (!impl_ || !impl_->worker.joinable() || !bgra || width <= 0 || height <= 0) return;
    const size_t bytes = (size_t)stride * height;
    // ROI tracking runs FaceMesh alone in ~5-8 ms on CPU, so submit every frame
    // (full 30 Hz) to eliminate makeup/reshape trailing lag on head motion.
    {
        std::lock_guard<std::mutex> lk(impl_->mu);
        if (impl_->pending) return;  // worker is behind; drop this one
        // Both networks work on <=640 px input, so copying the full 1080p frame
        // (8 MB per submit) was pure memory traffic on the render thread.
        // Nearest-neighbour downscale to 640 wide during the copy instead.
        const int dw = (width > 640) ? 640 : width;
        const int dh = (int)((long long)height * dw / width);
        if (dw == width) {
            impl_->frame.assign(bgra, bgra + bytes);
            impl_->fstride = stride;
        } else {
            impl_->frame.resize((size_t)dw * dh * 4);
            uint8_t* dst = impl_->frame.data();
            for (int y = 0; y < dh; ++y) {
                const uint8_t* srcRow = bgra + (size_t)((long long)y * height / dh) * stride;
                uint8_t* dstRow = dst + (size_t)y * dw * 4;
                for (int x = 0; x < dw; ++x) {
                    const uint8_t* px = srcRow + (size_t)((long long)x * width / dw) * 4;
                    std::memcpy(dstRow + (size_t)x * 4, px, 4);
                }
            }
            impl_->fstride = dw * 4;
        }
        impl_->fw = dw;
        impl_->fh = dh;
        impl_->fseq = seq;
        impl_->pending = true;
    }
    impl_->cv.notify_one();
}

FaceLandmarks FaceTracker::Latest() const {
    std::lock_guard<std::mutex> lk(impl_->mu);
    return impl_->published;
}

FaceLandmarks FaceTracker::WaitLatest(uint64_t targetSeq, int maxWaitMs) const {
    std::unique_lock<std::mutex> lk(impl_->mu);
    if (maxWaitMs > 0) {
        impl_->cv.wait_for(lk, std::chrono::milliseconds(maxWaitMs), [this, targetSeq] {
            return impl_->quit ||
                   (!impl_->busy && !impl_->pending && impl_->lastPublishedSeq >= targetSeq);
        });
    }
    return impl_->published;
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
        Ort::Env env(ORT_LOGGING_LEVEL_WARNING, "describe");
        Ort::SessionOptions opts;
        Ort::AllocatorWithDefaultOptions alloc;

        const std::wstring dir = NarrowPathToWide(modelDir);
        auto describe = [&](const wchar_t* file) {
            const std::wstring full = dir + L"\\" + file;
            Ort::Session s(env, full.c_str(), opts);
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
