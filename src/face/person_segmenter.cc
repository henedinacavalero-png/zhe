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
#include <mutex>
#include <thread>
#include <vector>

#include "onnxruntime_cxx_api.h"

#include "log.h"

namespace {

constexpr int kRvmWidth = 448;
constexpr int kRvmHeight = 252;
constexpr float kRvmDownsampleRatio = 0.5f;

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

// Exact CPU counterpart of TransformFilter's inverse UV mapping so both 256x144
// (MediaPipe) and 512x288 (RVM HD) align pixel-for-pixel with ChromaKeyFilter slot 0.
void SampleTransformedPlanarRgb(const uint8_t* bgra, int w, int h, int stride,
                                const TransformParams& xf, int dstW, int dstH,
                                std::vector<float>& outNchw) {
    const size_t plane = (size_t)dstW * dstH;
    outNchw.resize(plane * 3);
    float* rPlane = outNchw.data();
    float* gPlane = outNchw.data() + plane;
    float* bPlane = outNchw.data() + plane * 2;

    const float aspect = (float)w / (float)std::max(1, h);
    const float z = std::max(xf.zoom, 1.0f);
    const bool hasZoom = z > 1.001f;
    const float invZ = 1.0f / z;
    const float maxShift = 0.5f * (1.0f - invZ);
    const float cx = 0.5f + xf.panX * maxShift;
    const float cy = 0.5f + xf.panY * maxShift;
    const bool identity = !hasZoom && !xf.mirror && !xf.flipV && xf.rotation == 0;

    for (int y = 0; y < dstH; ++y) {
        const float outV = ((float)y + 0.5f) / (float)dstH;
        const size_t rowOff = (size_t)y * dstW;
        for (int x = 0; x < dstW; ++x) {
            const float outU = ((float)x + 0.5f) / (float)dstW;
            if ((xf.portrait916 && (outU < 0.3418f || outU > 0.6582f)) ||
                (!xf.portrait916 && xf.crop43 && (outU < 0.125f || outU > 0.875f))) {
                rPlane[rowOff + x] = 0.067f;
                gPlane[rowOff + x] = 0.075f;
                bPlane[rowOff + x] = 0.094f;
                continue;
            }

            float u = outU;
            float v = outV;
            if (!identity) {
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
                    if (u < 0.0f || u > 1.0f || v < 0.0f || v > 1.0f) {
                        rPlane[rowOff + x] = 0.067f;
                        gPlane[rowOff + x] = 0.075f;
                        bPlane[rowOff + x] = 0.094f;
                        continue;
                    }
                }
                u = std::max(0.0f, std::min(1.0f, u));
                v = std::max(0.0f, std::min(1.0f, v));
            }

            const float fx = std::max(0.0f, std::min((float)(w - 1), u * (float)w - 0.5f));
            const float fy = std::max(0.0f, std::min((float)(h - 1), v * (float)h - 0.5f));
            const int x0 = (int)fx;
            const int y0 = (int)fy;
            const int x1 = std::min(w - 1, x0 + 1);
            const int y1 = std::min(h - 1, y0 + 1);
            const float wx = fx - (float)x0;
            const float wy = fy - (float)y0;
            const float w00 = (1.0f - wx) * (1.0f - wy);
            const float w10 = wx * (1.0f - wy);
            const float w01 = (1.0f - wx) * wy;
            const float w11 = wx * wy;

            const uint8_t* p00 = bgra + (size_t)y0 * stride + (size_t)x0 * 4;
            const uint8_t* p10 = bgra + (size_t)y0 * stride + (size_t)x1 * 4;
            const uint8_t* p01 = bgra + (size_t)y1 * stride + (size_t)x0 * 4;
            const uint8_t* p11 = bgra + (size_t)y1 * stride + (size_t)x1 * 4;

            const float b = p00[0] * w00 + p10[0] * w10 + p01[0] * w01 + p11[0] * w11;
            const float g = p00[1] * w00 + p10[1] * w10 + p01[1] * w01 + p11[1] * w11;
            const float r = p00[2] * w00 + p10[2] * w10 + p01[2] * w01 + p11[2] * w11;

            constexpr float kInv255 = 1.0f / 255.0f;
            rPlane[rowOff + x] = r * kInv255;
            gPlane[rowOff + x] = g * kInv255;
            bPlane[rowOff + x] = b * kInv255;
        }
    }
}

}  // namespace

struct PersonSegmenter::Impl {
    std::string modelDir;
    std::unique_ptr<Ort::Env> env;

    // Fast MediaPipe session (256x144)
    std::unique_ptr<Ort::Session> fastSess;
    std::string fastInName;
    std::string fastOutName;
    bool fastInputNchw = true;
    int fastW = PortraitMask::kDefaultWidth;
    int fastH = PortraitMask::kDefaultHeight;

    // RVM HD Hair session (512x288, lazy-loaded when selected)
    std::unique_ptr<Ort::Session> rvmSess;
    bool rvmAvailableOnDisk = false;
    bool rvmLoadAttempted = false;
    std::vector<float> rvmRec[4];
    std::vector<int64_t> rvmRecShape[4];

    std::atomic<int> requestedEngine{0};  // 0 = FastMediaPipe, 1 = RvmHairHd
    std::atomic<float> recentMs{0.0f};

    // Pending single-slot submission
    mutable std::mutex inMu;
    std::condition_variable inCv;
    std::vector<float> pendingInput;
    int pendingW = 0;
    int pendingH = 0;
    int pendingEngine = 0;
    uint64_t pendingSeq = 0;
    bool hasPending = false;
    bool busy = false;
    bool stop = false;
    bool resetTemporalReq = false;

    // Latest published output
    mutable std::mutex outMu;
    mutable std::condition_variable outCv;
    PortraitMask latest;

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

    void ResetRvmRecurrent() {
        for (int i = 0; i < 4; ++i) {
            rvmRec[i].assign(1, 0.0f);
            rvmRecShape[i] = {1, 1, 1, 1};
        }
    }

    bool EnsureRvmLoaded() {
        if (rvmSess) return true;
        if (rvmLoadAttempted || !rvmAvailableOnDisk) return false;
        rvmLoadAttempted = true;
        const std::string path = modelDir + "\\rvm_mobilenetv3_fp32.onnx";
        const std::wstring wpath = NarrowPathToWide(path);
        try {
            Ort::SessionOptions opt;
            opt.SetIntraOpNumThreads(6);
            opt.SetInterOpNumThreads(1);
            opt.SetGraphOptimizationLevel(GraphOptimizationLevel::ORT_ENABLE_ALL);
            opt.AddConfigEntry("session.intra_op.allow_spinning", "0");
            rvmSess = std::make_unique<Ort::Session>(*env, wpath.c_str(), opt);
            ResetRvmRecurrent();
            Logf("[SEG] RVM HD Hair model ready (%dx%d, downsample=%.2f)", kRvmWidth, kRvmHeight,
                 kRvmDownsampleRatio);
            return true;
        } catch (const std::exception& e) {
            Logf("[SEG] failed to load RVM HD model: %s", e.what());
            rvmSess.reset();
            return false;
        }
    }

    void RunLoop() {
        auto mem = Ort::MemoryInfo::CreateCpu(OrtArenaAllocator, OrtMemTypeDefault);
        std::vector<float> localIn;
        std::vector<float> nhwcScratch;
        std::vector<uint8_t> rgbaOut;
        int lastEngineUsed = -1;

        const char* fastInNames[1] = {fastInName.c_str()};
        const char* fastOutNames[1] = {fastOutName.c_str()};
        const std::vector<int64_t> fastNchwDims = {1, 3, fastH, fastW};
        const std::vector<int64_t> fastNhwcDims = {1, fastH, fastW, 3};

        const char* rvmInNames[6] = {"src", "r1i", "r2i", "r3i", "r4i", "downsample_ratio"};
        const char* rvmOutNames[6] = {"fgr", "pha", "r1o", "r2o", "r3o", "r4o"};
        float dsVal = kRvmDownsampleRatio;
        const int64_t dsDims[1] = {1};

        for (;;) {
            uint64_t seq = 0;
            int w = 0, h = 0, eng = 0;
            bool doReset = false;
            {
                std::unique_lock<std::mutex> lk(inMu);
                inCv.wait(lk, [&] { return stop || hasPending; });
                if (stop) break;
                localIn.swap(pendingInput);
                w = pendingW;
                h = pendingH;
                eng = pendingEngine;
                seq = pendingSeq;
                hasPending = false;
                doReset = resetTemporalReq;
                resetTemporalReq = false;
                busy = true;
            }

            if (doReset || eng != lastEngineUsed) {
                emaPrimed = false;
                ResetRvmRecurrent();
            }
            lastEngineUsed = eng;

            const bool useRvm = (eng == (int)MatteEngine::RvmHairHd && w == kRvmWidth &&
                                 h == kRvmHeight && EnsureRvmLoaded());

            const double t0 = NowMs();
            bool ok = false;
            double fgRatio = 0.0;
            int outW = w;
            int outH = h;

            try {
                if (useRvm) {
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

                    auto outs = rvmSess->Run(Ort::RunOptions{nullptr}, rvmInNames, ins.data(), 6,
                                             rvmOutNames, 6);

                    // Save recurrent states r1o..r4o -> r1..r4 for the next frame.
                    for (int r = 0; r < 4; ++r) {
                        const auto& rInfo = outs[2 + r].GetTensorTypeAndShapeInfo();
                        rvmRecShape[r] = rInfo.GetShape();
                        const size_t cnt = rInfo.GetElementCount();
                        const float* rPtr = outs[2 + r].GetTensorData<float>();
                        if (rPtr && cnt > 0) {
                            rvmRec[r].assign(rPtr, rPtr + cnt);
                        }
                    }

                    const auto& phaInfo = outs[1].GetTensorTypeAndShapeInfo();
                    const size_t pixCount = (size_t)w * h;
                    const float* pha = outs[1].GetTensorData<float>();
                    if (pha && phaInfo.GetElementCount() == pixCount) {
                        rgbaOut.resize(pixCount * 4);
                        double fgAccum = 0.0;
                        for (size_t i = 0; i < pixCount; ++i) {
                            float a = pha[i];
                            if (a < 0.0f) a = 0.0f;
                            if (a > 1.0f) a = 1.0f;
                            fgAccum += a;
                            const uint8_t q =
                                (uint8_t)std::max(0, std::min(255, (int)(a * 255.0f + 0.5f)));
                            rgbaOut[i * 4 + 0] = q;
                            rgbaOut[i * 4 + 1] = q;
                            rgbaOut[i * 4 + 2] = q;
                            rgbaOut[i * 4 + 3] = 255;
                        }
                        fgRatio = fgAccum / (double)pixCount;
                        outW = w;
                        outH = h;
                        ok = true;
                    }
                } else if (fastSess && w == fastW && h == fastH) {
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
                    auto outs = fastSess->Run(Ort::RunOptions{nullptr}, fastInNames, &inTensor, 1,
                                              fastOutNames, 1);

                    const auto& info = outs[0].GetTensorTypeAndShapeInfo();
                    const size_t total = info.GetElementCount();
                    const float* raw = outs[0].GetTensorData<float>();
                    const size_t pixCount = (size_t)fastW * fastH;

                    if (raw && (total == pixCount || total == pixCount * 2)) {
                        const bool twoCh = (total == pixCount * 2);
                        if (emaAlpha.size() != pixCount) {
                            emaAlpha.assign(pixCount, 0.0f);
                            emaPrimed = false;
                        }
                        rgbaOut.resize(pixCount * 4);
                        double fgAccum = 0.0;
                        for (size_t i = 0; i < pixCount; ++i) {
                            float a = twoCh ? raw[i * 2 + 1] : raw[i];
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

                            const uint8_t q =
                                (uint8_t)std::max(0, std::min(255, (int)(sm * 255.0f + 0.5f)));
                            rgbaOut[i * 4 + 0] = q;
                            rgbaOut[i * 4 + 1] = q;
                            rgbaOut[i * 4 + 2] = q;
                            rgbaOut[i * 4 + 3] = 255;
                        }
                        emaPrimed = true;
                        fgRatio = fgAccum / (double)pixCount;
                        outW = fastW;
                        outH = fastH;
                        ok = true;
                    }
                }
            } catch (const std::exception& e) {
                static bool loggedErr = false;
                if (!loggedErr) {
                    loggedErr = true;
                    Logf("[SEG] inference error: %s", e.what());
                }
            }

            const double dt = NowMs() - t0;
            const float prevMs = recentMs.load();
            recentMs.store(prevMs <= 0.01f ? (float)dt : (prevMs * 0.8f + (float)dt * 0.2f));

            if (ok) {
                {
                    std::lock_guard<std::mutex> lk(outMu);
                    latest.width = outW;
                    latest.height = outH;
                    latest.rgba = rgbaOut;
                    latest.valid = true;
                    latest.seq = seq;
                }
                outCv.notify_all();

                std::lock_guard<std::mutex> lk(statsMu);
                ++frames;
                fgSum += fgRatio;
                if (timesMs.size() < 4096) timesMs.push_back(dt);
            }

            {
                std::lock_guard<std::mutex> lk(inMu);
                busy = false;
            }
            inCv.notify_all();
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
    impl->ResetRvmRecurrent();

    try {
        impl->env = std::make_unique<Ort::Env>(ORT_LOGGING_LEVEL_WARNING, "beauty_vcam_seg");
        Ort::SessionOptions opt;
        opt.SetIntraOpNumThreads(4);
        opt.SetInterOpNumThreads(1);
        opt.SetGraphOptimizationLevel(GraphOptimizationLevel::ORT_ENABLE_ALL);
        opt.AddConfigEntry("session.intra_op.allow_spinning", "0");

        impl->fastSess = std::make_unique<Ort::Session>(*impl->env, wFastPath.c_str(), opt);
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

    impl->ready.store(true);
    impl->worker = std::thread([p = impl.get()] { p->RunLoop(); });
    impl_ = std::move(impl);
    Logf("[SEG] ready (%s %dx%d %s, rvm_hd=%s)", impl_->fastInName.c_str(), impl_->fastW,
         impl_->fastH, impl_->fastInputNchw ? "NCHW" : "NHWC",
         impl_->rvmAvailableOnDisk ? "available" : "missing");
    return true;
}

void PersonSegmenter::Shutdown() {
    if (!impl_) return;
    impl_->ready.store(false);
    {
        std::lock_guard<std::mutex> lk(impl_->inMu);
        impl_->stop = true;
    }
    impl_->inCv.notify_all();
    if (impl_->worker.joinable()) impl_->worker.join();
    impl_.reset();
}

bool PersonSegmenter::Ready() const {
    return impl_ && impl_->ready.load();
}

bool PersonSegmenter::HasRvmModel() const {
    return impl_ && impl_->rvmAvailableOnDisk;
}

void PersonSegmenter::SetEngine(MatteEngine engine) {
    if (!impl_) return;
    const int target = (engine == MatteEngine::RvmHairHd && impl_->rvmAvailableOnDisk)
                           ? (int)MatteEngine::RvmHairHd
                           : (int)MatteEngine::FastMediaPipe;
    if (impl_->requestedEngine.exchange(target) != target) {
        impl_->recentMs.store(0.0f);
        ResetTemporal();
    }
}

MatteEngine PersonSegmenter::Engine() const {
    if (!impl_) return MatteEngine::FastMediaPipe;
    return (MatteEngine)impl_->requestedEngine.load();
}

float PersonSegmenter::RecentMs() const {
    return impl_ ? impl_->recentMs.load() : 0.0f;
}

void PersonSegmenter::ResetTemporal() {
    if (!impl_) return;
    std::lock_guard<std::mutex> lk(impl_->inMu);
    impl_->resetTemporalReq = true;
}

void PersonSegmenter::Submit(const uint8_t* bgra, int width, int height, int stride, uint64_t seq,
                             const TransformParams& xf) {
    if (!impl_ || !bgra || width <= 0 || height <= 0 || stride <= 0) return;

    const int eng = impl_->requestedEngine.load();
    const int dstW = (eng == (int)MatteEngine::RvmHairHd && impl_->rvmAvailableOnDisk)
                         ? kRvmWidth
                         : impl_->fastW;
    const int dstH = (eng == (int)MatteEngine::RvmHairHd && impl_->rvmAvailableOnDisk)
                         ? kRvmHeight
                         : impl_->fastH;

    std::vector<float> buf;
    SampleTransformedPlanarRgb(bgra, width, height, stride, xf, dstW, dstH, buf);

    {
        std::lock_guard<std::mutex> lk(impl_->inMu);
        impl_->pendingInput.swap(buf);
        impl_->pendingW = dstW;
        impl_->pendingH = dstH;
        impl_->pendingEngine = eng;
        impl_->pendingSeq = seq;
        impl_->hasPending = true;
    }
    impl_->inCv.notify_one();
}

PortraitMask PersonSegmenter::Latest() const {
    if (!impl_) return {};
    std::lock_guard<std::mutex> lk(impl_->outMu);
    return impl_->latest;
}

PortraitMask PersonSegmenter::WaitLatest(uint64_t targetSeq, int maxWaitMs) const {
    if (!impl_) return {};
    std::unique_lock<std::mutex> lk(impl_->outMu);
    if (impl_->latest.seq < targetSeq && maxWaitMs > 0) {
        impl_->outCv.wait_for(lk, std::chrono::milliseconds(maxWaitMs),
                              [&] { return impl_->latest.seq >= targetSeq; });
    }
    return impl_->latest;
}

void PersonSegmenter::WaitIdle() {
    if (!impl_) return;
    std::unique_lock<std::mutex> lk(impl_->inMu);
    impl_->inCv.wait(lk, [&] { return !impl_->hasPending && !impl_->busy; });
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
