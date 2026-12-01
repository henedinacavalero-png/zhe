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

// One-Euro filter: smooth when slow, responsive when fast. Independent per
// axis, which is all a landmark coordinate needs.
struct OneEuro {
    float minCutoff = 1.2f;
    float beta = 0.010f;
    float dCutoff = 1.0f;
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

    // ---------------- 1. YuNet on a letterboxed 640x640 ----------------
    static std::vector<float> detBuf;
    const Letterbox lb = FillLetterbox(bgra, w, h, stride, 640, 640, detBuf);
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
    Ort::MemoryInfo mem = Ort::MemoryInfo::CreateCpu(OrtArenaAllocator, OrtMemTypeDefault);
    Ort::Value detIn = Ort::Value::CreateTensor<float>(mem, detBuf.data(), detBuf.size(),
                                                       detDims.data(), detDims.size());
    std::vector<const char*> inNames, outNames;
    for (auto& s : detInNames) inNames.push_back(s.c_str());
    for (auto& s : detOutNames) outNames.push_back(s.c_str());
    const double tDet0 = NowMs();
    auto detOuts = det->Run(Ort::RunOptions{nullptr}, inNames.data(), &detIn, 1, outNames.data(),
                            outNames.size());

    const double tDetMs = NowMs() - tDet0;
    // Index the 12 outputs by "<kind>_<stride>" once.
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
            Logf("[cls] hot cell row=%d col=%d cls=%.3f kps=%.3f,%.3f %.3f,%.3f %.3f,%.3f", bi / 80,
                 bi % 80, c8[bi], k8[bi*10+0], k8[bi*10+1], k8[bi*10+2], k8[bi*10+3], k8[bi*10+4],
                 k8[bi*10+5]);
            FILE* fp = nullptr;
            if (fopen_s(&fp, "cls8.bmp", "wb") == 0 && fp) {
                const int W8 = 80 * 6, rowBytes = (W8 * 3 + 3) & ~3;
                const uint32_t dataSize = (uint32_t)rowBytes * W8;
                uint8_t hdr[54] = {};
                hdr[0] = 0x42; hdr[1] = 0x4D;
                const uint32_t fileSize = 54 + dataSize;
                memcpy(hdr + 2, &fileSize, 4);
                const uint32_t off2 = 54;
                memcpy(hdr + 10, &off2, 4);
                const uint32_t bs = 40;
                memcpy(hdr + 14, &bs, 4);
                memcpy(hdr + 18, &W8, 4);
                memcpy(hdr + 22, &W8, 4);
                const uint16_t pl2 = 1, bp2 = 24;
                memcpy(hdr + 26, &pl2, 2);
                memcpy(hdr + 28, &bp2, 2);
                memcpy(hdr + 34, &dataSize, 4);
                fwrite(hdr, 1, 54, fp);
                std::vector<uint8_t> row2(rowBytes, 0);
                for (int y = W8 - 1; y >= 0; --y) {
                    for (int x = 0; x < W8; ++x) {
                        const float v = c8[(y / 6) * 80 + (x / 6)];
                        const uint8_t g = (uint8_t)std::min(255.0f, v * 255.0f);
                        row2[x * 3 + 0] = g; row2[x * 3 + 1] = g; row2[x * 3 + 2] = g;
                    }
                    fwrite(row2.data(), 1, rowBytes, fp);
                }
                fclose(fp);
            }
        }
    }

    FaceBox best;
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
                // This export's obj_* head stays at ~0 for every cell, so the score is the
                // classification head alone (measured: cls 0.91 on a real face, 0.02 elsewhere).
                const float score = cls[i];
                if (getenv("YUNET_RAW") && score > top1Cls) {
                    top1Cls = score;
                    top1Stride = st;
                    top1R = r; top1C = c;
                    for (int q = 0; q < 4; ++q) top1Box[q] = box[i * 4 + q];
                }
                statMaxScore = std::max(statMaxScore, score);
                if (score < kScoreThreshold || score <= best.score) continue;
                // OpenCV formula (col + dx) * stride put a 14x20 px box in the corner.
                const float cx = box[i * 4 + 0] * 640.0f;
                const float cy = box[i * 4 + 1] * 640.0f;
                const float bw = box[i * 4 + 2] * 640.0f;
                const float bh = box[i * 4 + 3] * 640.0f;
                best.x = cx - bw * 0.5f;
                best.y = cy - bh * 0.5f;
                best.w = bw;
                best.h = bh;
                best.score = score;
                {
                    char nmKps[16];
                    std::snprintf(nmKps, sizeof(nmKps), "kps_%d", st);
                    const int ik = find(nmKps);
                    if (ik >= 0) {
                        const float* kp = detOuts[ik].GetTensorMutableData<float>();
                        for (int q = 0; q < 10; ++q) best.kps[q] = kp[i * 10 + q];
                    }
                }
                if (getenv("YUNET_RAW")) {
                    static int raw = 0;
                    if (raw < 3) {
                        ++raw;
                        Logf("[yunet-raw] stride=%d cell=%d,%d cls=%.3f bbox=%.4f,%.4f,%.4f,%.4f", st, r, c,
                             cls[i], box[i*4+0], box[i*4+1], box[i*4+2], box[i*4+3]);
                    }
                }
            }
        }
    }

    if (getenv("YUNET_RAW")) {
        Logf("[yunet-top] cls=%.3f stride=%d cell=%d,%d bbox=%.4f,%.4f,%.4f,%.4f", top1Cls,
             top1Stride, top1R, top1C, top1Box[0], top1Box[1], top1Box[2], top1Box[3]);
    }
    if (best.score <= 0.0f || best.w < 8.0f || best.h < 8.0f) {
        published.valid = false;
        published.seq = seq;
        // fade out instead of snapping
        const float a = 1.0f - std::exp(-(float)16.0 / 1000.0f * 8.0f);
        published.weight += (0.0f - published.weight) * a;
        lastPublishedSeq = seq;
        return true;
    }

    // letterbox space -> frame normalised
    // Stretch: x and y have their own scale.
    const float fx0 = best.x / 640.0f;
    const float fy0 = best.y / 640.0f;
    const float fw = best.w / 640.0f;
    const float fh = best.h / 640.0f;
    // ---------------- 2. FaceMesh on the face ROI ----------------
    // ROI from the detector box. YuNet's 5 keypoints come back in a different
    // (undocumented) space on this export - eyes decode to y=-0.38 - so the crop
    // is built from the box: the face sits in the upper ~2/3 of a head-and-
    // shoulders box and is about 0.9x the box width. Verified by dumping the
    // 256x256 crop (DUMP_ROI=1) against lena.bmp.
    float sideNorm = std::max(fw, fh * 0.62f) * 0.95f;
    sideNorm = std::max(0.05f, std::min(sideNorm, 1.0f));
    const float centerXNorm = fx0 + fw * 0.5f;
    const float centerYNorm = fy0 + fh * 0.62f;
    const int rw = std::max(48, (int)std::lround(sideNorm * (float)w));
    const int rh = std::max(48, (int)std::lround(sideNorm * (float)h));
    const float rx = std::max(0.0f, std::min(centerXNorm * (float)w - rw * 0.5f, (float)(w - rw)));
    const float ry = std::max(0.0f, std::min(centerYNorm * (float)h - rh * 0.5f, (float)(h - rh)));
    if (getenv("FACE_DEBUG")) { static int kk = 0; if (kk < 3) { ++kk; Logf("[roi] side=%.2f center=%.2f,%.2f crop=%.0f,%.0f %dx%d", sideNorm, centerXNorm, centerYNorm, rx, ry, rw, rh); } }

    static std::vector<float> meshBuf;
    const int mw = meshW, mh = meshH;
    meshBuf.assign((size_t)mw * mh * 3, 0.0f);
    for (int y = 0; y < mh; ++y) {
        const int sy = (int)ry + std::min(rh - 1, (int)((y + 0.5f) * rh / (float)mh));
        const uint8_t* row = bgra + (size_t)sy * stride;
        for (int x = 0; x < mw; ++x) {
            const int sx = (int)rx + std::min(rw - 1, (int)((x + 0.5f) * rw / (float)mw));
            const uint8_t* px = row + (size_t)sx * 4;
            float* d = meshBuf.data() + ((size_t)y * mw + x) * 3;
            d[0] = (float)px[2] / 255.0f;  // MediaPipe: RGB 0..1
            d[1] = (float)px[1] / 255.0f;
            d[2] = (float)px[0] / 255.0f;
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

    // Validity from geometry: a real mesh puts nearly all 468 points inside the crop.
    int inside = 0;
    for (int i = 0; i < 468; ++i) {
        const float qx = lm[i * 3] * invW;
        const float qy = lm[i * 3 + 1] * invH;
        if (qx > -0.15f && qx < 1.15f && qy > -0.15f && qy < 1.15f) ++inside;
    }
    published.valid = inside > 400;
    published.seq = seq;

    const float target = published.valid ? 1.0f : 0.0f;
    // 120 ms time constant: no visible pop when detection drops for a frame
    const float k = 1.0f - std::exp(-(float)(timestamp - lastFadeMs) / 120.0f);
    published.weight += (target - published.weight) * std::max(0.0f, std::min(1.0f, k));
    lastFadeMs = timestamp;

    if (published.valid) {
        // Identity_1 reads like a logit that stays negative even on a good mesh, so
        // validity is decided by the geometry instead: a real mesh puts nearly all
        // 468 points inside the crop.
        int inside = 0;
        for (int i = 0; i < 468; ++i) {
            const float qx = lm[i * 3] * invW;
            const float qy = lm[i * 3 + 1] * invH;
            if (qx > -0.15f && qx < 1.15f && qy > -0.15f && qy < 1.15f) ++inside;
        }
        published.valid = inside > 400;
        static std::vector<float> rawX(FaceLandmarks::kCount, 0.0f);
        for (int i = 0; i < FaceLandmarks::kCount; ++i) {
            // Diagnostic: this export may emit (y, x, z). FACE_SWAP_XY flips it.
            const bool swapXY = getenv("FACE_SWAP_XY") != nullptr;
            const float px = (swapXY ? lm[i * 3 + 1] : lm[i * 3 + 0]) * invW;
            const float py = (swapXY ? lm[i * 3 + 0] : lm[i * 3 + 1]) * invH;
            const float nx = ((float)rx + px * (float)rw) / (float)w;
            const float ny = ((float)ry + py * (float)rh) / (float)h;
            if (nx < 0.0f || nx > 1.0f || ny < 0.0f || ny > 1.0f) ++statBad;
            rawX[i] = nx;
            published.pts[i * 2 + 0] = fx[i].Filter(nx, timestamp);
            published.pts[i * 2 + 1] = fy[i].Filter(ny, timestamp);
        }
        // jitter probe: x of a few stable points, raw vs filtered
        for (int s = 0; s < 5; ++s) {
            const int pi = kSamplePts[s];
            rawS[s] += rawX[pi];
            rawQ[s] += (double)rawX[pi] * rawX[pi];
            smS[s] += published.pts[pi * 2 + 0];
            smQ[s] += (double)published.pts[pi * 2 + 0] * published.pts[pi * 2 + 0];
        }
        ++jitterN;
        published.boxX = fx0;
        published.boxY = fy0;
        published.boxW = fw;
        published.boxH = fh;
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
    // The detector is ~20 ms at 640x640 on CPU, so run inference every other
    // submitted frame. The worker is async, so the render thread keeps 30 fps and
    // landmarks simply refresh at ~15 Hz, which is plenty for beauty warps.
    static std::atomic<uint64_t> submitted{0};
    if ((submitted.fetch_add(1) % 2) != 0) return;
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
