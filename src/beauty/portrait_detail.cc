#include "beauty/portrait_detail.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <onnxruntime_cxx_api.h>
#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdlib>
#include <mutex>
#include <stdexcept>
#include <system_error>
#include <thread>
#include "face/ort_shared_env.h"
#include "log.h"

namespace {
constexpr int kNet = 160;
constexpr int kPixels = kNet * kNet;
constexpr int kMap = PortraitMap::kSize;
constexpr int kTriangles[][3] = {
#include "beauty/face_triangles.inc"
};

struct Point { float x, y; };
using Points = std::array<Point, FaceLandmarks::kCount>;
struct Correction {
    Points uv{};
    std::vector<float> channels;
    float centerX, centerY, width, yaw;
    double time;
};

double ClockMs() {
    return std::chrono::duration<double, std::milli>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}

float Unit(float x) { return std::clamp(x, 0.0f, 1.0f); }

// Protect features in mesh space, so turning, cropping and reshaping cannot
// leave a stationary eye or mouth cutout in the middle of a cheek.
const std::array<float, 468>& SkinWeights() {
    static const auto weights = [] {
        std::array<float, 468> w;
        w.fill(1.0f);
        for (int id : {10,338,297,332,284,251,389,356,454,323,361,288,397,365,379,378,
                       400,377,152,148,176,149,150,136,172,58,132,93,234,127,162,21,54,103,67,109})
            w[id] = 0.0f;
        for (int id : {1,2,4,5,6,19,94,168,195,197}) w[id] = 0.52f;
        // Dark nostril rims and lash roots get an extra feathered ring so
        // interpolation at small face sizes cannot wash the outline away.
        for (int id : {98,327,49,279,102,331,48,278,44,274,79,309,125,354,141,370,
                       130,359,247,467,30,260,29,259,27,257,28,258,56,286,190,414,
                       243,463,25,255,110,339,24,254,23,253,22,252,26,256,112,341}) w[id] = 0.20f;
        for (int id : {20,250,60,290,75,305,97,326,99,328,238,458,240,460,241,461,242,462})
            w[id] = 0.0f;
        for (int id : {33,246,161,160,159,158,157,173,133,155,154,153,145,144,163,7,
                       263,466,388,387,386,385,384,398,362,382,381,380,374,373,390,249,
                       70,63,105,66,107,55,65,52,53,46,300,293,334,296,336,285,295,282,283,276,
                       61,185,40,39,37,0,267,269,270,409,291,375,321,405,314,17,84,181,91,146,
                       78,191,80,81,82,13,312,311,310,415,308,324,318,402,317,14,87,178,88,95,
                       76,77,90,89,180,179,85,86,16,15,315,316,404,403,320,319,307,306,408,407,
                       304,303,272,271,273,268,12,11,38,41,42,74,73,184,183,72}) w[id] = 0;
        return w;
    }();
    return weights;
}

float Sample(const float* data, float x, float y) {
    x = std::clamp(x, 0.0f, float(kNet - 1));
    y = std::clamp(y, 0.0f, float(kNet - 1));
    const int ix = int(x), iy = int(y);
    const int jx = std::min(ix+1, kNet-1), jy = std::min(iy+1, kNet-1);
    const float ax = x - ix, ay = y - iy;
    return ((1-ax)*data[iy*kNet+ix] + ax*data[iy*kNet+jx]) * (1-ay) +
           ((1-ax)*data[jy*kNet+ix] + ax*data[jy*kNet+jx]) * ay;
}

// A previously computed correction follows each current triangle rather than
// sliding over moving features. Only the small correction map is resampled.
void Raster(PortraitMap& dst, const FaceLandmarks& face, const Correction* source, float gain) {
    Points points;
    for (int i = 0; i < 468; ++i) {
        points[i] = {(face.pts[2*i] - dst.x) * kMap / dst.w - 0.5f,
                     (face.pts[2*i+1] - dst.y) * kMap / dst.h - 0.5f};
    }
    const auto& weights = SkinWeights();
    dst.rgba.assign(kMap*kMap*4, 0);
    for (const auto& ids : kTriangles) {
        const int i = ids[0], j = ids[1], k = ids[2];
        const Point a = points[i], b = points[j], c = points[k];
        const float bx = b.x-a.x, by = b.y-a.y, cx = c.x-a.x, cy = c.y-a.y;
        const float det = bx*cy - by*cx;
        if (std::abs(det) < 0.001f) continue;
        const float inv = 1.0f/det;
        const int x0 = std::max(0, int(std::ceil(std::min({a.x,b.x,c.x}))));
        const int x1 = std::min(kMap-1, int(std::max({a.x,b.x,c.x})));
        const int y0 = std::max(0, int(std::ceil(std::min({a.y,b.y,c.y}))));
        const int y1 = std::min(kMap-1, int(std::max({a.y,b.y,c.y})));
        for (int y = y0; y <= y1; ++y) {
            for (int x = x0; x <= x1; ++x) {
                const float v = ((x-a.x)*cy - (y-a.y)*cx)*inv;
                const float w = ((y-a.y)*bx - (x-a.x)*by)*inv;
                const float u = 1-v-w;
                if (std::min({u,v,w}) < -0.0001f) continue;
                auto* px = &dst.rgba[4*(y*kMap+x)];
                px[3] = uint8_t(255*Unit(weights[i]*u + weights[j]*v + weights[k]*w) + 0.5f);
                px[0] = px[1] = px[2] = 128;
                if (!source || !px[3]) continue;
                const auto& uv = source->uv;
                const float sx = uv[i].x*u + uv[j].x*v + uv[k].x*w;
                const float sy = uv[i].y*u + uv[j].y*v + uv[k].y*w;
                for (int ch = 0; ch < 3; ++ch) {
                    const float m = Sample(source->channels.data() + ch*kPixels, sx, sy);
                    px[ch] = uint8_t(128.5f + 255*gain*std::clamp(m-0.5f, -0.26f, 0.26f));
                }
            }
        }
    }
    // Keep even transparent texels neutral when bilinear filtering crosses an edge.
    for (size_t q = 0; q < dst.rgba.size(); q += 4)
        if (!dst.rgba[q+3]) dst.rgba[q] = dst.rgba[q+1] = dst.rgba[q+2] = 128;
}

std::wstring RetouchPath() {
    wchar_t exe[32768];
    DWORD n = GetModuleFileNameW(nullptr, exe, 32768);
    if (n == 0 || n >= 32768) return {};
    std::wstring path(exe, n);
    return path.substr(0, path.find_last_of(L"\\/") + 1) + L"models\\skin_retouch_160.onnx";
}
}  // namespace

struct PortraitDetail::Worker {
    std::mutex mu;
    std::condition_variable wake;
    std::thread thread;
    bool stop = false, busy = false, failed = false;
    using Clock = std::chrono::steady_clock;
    Clock::time_point unloadAt{};
    uint64_t generation = 0, jobGeneration = 0;
    double next = 0;
    std::vector<float> input;
    Correction job{};
    std::shared_ptr<const Correction> latest;

    ~Worker() {
        {
            std::lock_guard<std::mutex> lock(mu);
            stop = true;
        }
        wake.notify_one();
        if (thread.joinable()) thread.join();
    }

    void Run() try {
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
        std::shared_ptr<OrtSharedState> ortState;
        Ort::SessionOptions opts;
        std::unique_ptr<Ort::Session> session;
        const std::vector<int64_t> dims = {1,3,kNet,kNet};
        auto mem = Ort::MemoryInfo::CreateCpu(OrtArenaAllocator, OrtMemTypeDefault);
        const char* names[] = {"image", "blend"};
        bool first = true;
        for (;;) {
            std::unique_lock<std::mutex> lock(mu);
            while (!busy && !stop) {
                if (!session) {
                    wake.wait(lock);
                    continue;
                }
                // No more Update calls: retain the original 3s idle timeout. A
                // disable can shorten it, and a new job cancels it under mu.
                if (unloadAt == Clock::time_point{}) unloadAt = Clock::now() + std::chrono::seconds(3);
                if (Clock::now() >= unloadAt) break;
                const auto deadline = unloadAt;
                wake.wait_until(lock, deadline);
            }
            if (stop) {
                lock.unlock();
                session.reset();
                ortState.reset();
                ort_shared::TrimHeap();
                return;
            }
            if (!busy) {
                unloadAt = {};
                latest.reset();
                next = 0;
                std::vector<float>().swap(input);
                lock.unlock();
                session.reset();  // Never wait for ORT teardown on the UI thread.
                ortState.reset();
                ort_shared::TrimHeap();
                Logf("[SKIN] local blend model unloaded to reclaim RAM");
                first = true;
                continue;
            }
            if (jobGeneration != generation) {
                if (!session) std::vector<float>().swap(input);
                busy = false;
                wake.notify_all();
                continue;
            }
            auto result = std::make_shared<Correction>(job);
            lock.unlock();
            if (!session) {
                std::string ortErr;
                ortState = ort_shared::Acquire(ortErr);
                if (!ortState || !ortState->env) throw std::runtime_error(ortErr);
                opts = Ort::SessionOptions{};
                // Runs at <=5 Hz with 53.5 MB weights: disable CPU arena & mem pattern so
                // peak activation buffers return immediately to Windows after every run.
                // Do not queue long blend convolutions ahead of face tracking and
                // matting. Two intra-op threads include this low-priority caller.
                ort_shared::ConfigureSessionOptions(*ortState, opts, /*useSharedArena=*/false,
                                                    2, /*useGlobalPool=*/false);
                session = std::make_unique<Ort::Session>(*ortState->env, RetouchPath().c_str(), opts);
                if (session->GetInputTypeInfo(0).GetTensorTypeAndShapeInfo().GetShape() != dims ||
                    session->GetOutputTypeInfo(0).GetTensorTypeAndShapeInfo().GetShape() != dims)
                    throw std::runtime_error("unexpected retouch model geometry");
                // A reset during cold start invalidates the crop, not the session.
                lock.lock();
                if (stop || jobGeneration != generation) {
                    busy = false;
                    wake.notify_all();
                    continue;
                }
                lock.unlock();
            }
            const double start = ClockMs();
            auto image = Ort::Value::CreateTensor<float>(mem, input.data(), input.size(), dims.data(), dims.size());
            auto outputs = session->Run(Ort::RunOptions{nullptr}, names, &image, 1, names+1, 1);
            const auto shape = outputs[0].GetTensorTypeAndShapeInfo();
            if (shape.GetElementType() != ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT || shape.GetShape()!=dims)
                throw std::runtime_error("invalid retouch output");
            const float* data = outputs[0].GetTensorData<float>();
            result->channels.assign(data, data + 3*kPixels);
            for (float v : result->channels) if (!std::isfinite(v)) throw std::runtime_error("nonfinite retouch map");
            const double elapsed = ClockMs()-start;
            if (first) Logf("[SKIN] local blend model ready (%dpx, %.1f ms, async)", kNet, elapsed);
            first = false;
            lock.lock();
            if (jobGeneration == generation) {
                latest = std::move(result);
                // Leave CPU time for face tracking and RVM even on slow machines.
                next = std::max(job.time + 180.0, ClockMs() + elapsed*0.45);
            }
            busy = false;
            lock.unlock();
            wake.notify_all();
        }
    } catch (const std::exception& e) {
        Logf("[SKIN] GPU-only fallback: %s", e.what());
        std::lock_guard<std::mutex> lock(mu);
        failed = true;
        latest.reset();
        busy = false;
        wake.notify_all();
    }

    std::shared_ptr<const Correction> Analyze(const Frame& f, const FaceLandmarks& lm,
                                               const Correction& geometry, bool offline) {
        std::unique_lock<std::mutex> lock(mu);
        if (failed) return {};
        // Re-enabling while an obsolete job is running keeps its session warm.
        if (busy) unloadAt = {};
        if (offline) wake.wait(lock, [&] { return !busy; });
        if (busy || failed || (!offline && geometry.time < next)) return latest;
        if (!thread.joinable()) {
            const bool missing = GetFileAttributesW(RetouchPath().c_str()) == INVALID_FILE_ATTRIBUTES;
            if (missing || GetEnvironmentVariableW(L"QY_GPU_SKIN_ONLY", nullptr, 0)) {
                Logf("[SKIN] GPU-only fallback: model %s", missing ? "missing" : "disabled");
                failed = true;
                return {};
            }
            try { thread = std::thread(&Worker::Run, this); }
            catch (const std::system_error& e) {
                failed = true;
                Logf("[SKIN] GPU-only fallback: %s", e.what());
                return {};
            }
        }
        // Reset may run while the worker is still loading the model.
        jobGeneration = generation;
        job = geometry;
        const float side = geometry.width;
        for (int i = 0; i < 468; ++i) {
            job.uv[i].x = ((lm.pts[2*i]*f.width - geometry.centerX)/side + 0.5f)*kNet - 0.5f;
            job.uv[i].y = ((lm.pts[2*i+1]*f.height - geometry.centerY)/side + 0.5f)*kNet - 0.5f;
        }
        input.resize(kPixels*3);
        for (int y = 0; y < kNet; ++y) {
            const float sy = std::clamp(geometry.centerY + ((y+0.5f)/kNet-0.5f)*side - 0.5f, 0.f, float(f.height-1));
            const auto* a = f.data.data() + size_t(int(sy))*f.stride;
            const auto* b = a + (int(sy)+1 < f.height ? f.stride : 0);
            const float ay = sy - int(sy);
            for (int x = 0; x < kNet; ++x) {
                const float sx = std::clamp(geometry.centerX + ((x+0.5f)/kNet-0.5f)*side - 0.5f, 0.f, float(f.width-1));
                const int l = int(sx)*4, r = std::min(int(sx)+1,f.width-1)*4;
                const float ax = sx - int(sx);
                for (int ch = 0; ch < 3; ++ch) {
                    const int c = 2-ch;
                    const float value = ((1-ax)*a[l+c] + ax*a[r+c])*(1-ay) + ((1-ax)*b[l+c]+ax*b[r+c])*ay;
                    input[ch*kPixels+y*kNet+x] = value/127.5f-1;
                }
            }
        }
        unloadAt = {};
        busy = true;
        wake.notify_one();
        if (offline) wake.wait(lock, [&] { return !busy; });
        return latest;
    }
};

PortraitDetail::PortraitDetail() = default;
PortraitDetail::~PortraitDetail() = default;
void PortraitDetail::InvalidateRetouch() {
    // Only the active -> idle edge arms the grace period. Repeated Reset calls
    // while disabled must not keep pushing the deadline back.
    if (retouching_ && worker_) {
        std::lock_guard<std::mutex> lock(worker_->mu);
        ++worker_->generation;
        worker_->latest.reset();
        worker_->next = 0;
        worker_->unloadAt = Worker::Clock::now() + std::chrono::milliseconds(1500);
        worker_->wake.notify_all();
    }
    retouching_ = false;
    smoothGain_ = 0;
    correction_.clear();
}

void PortraitDetail::SetFluentMode(bool enabled) {
    if (fluent_ == enabled) return;
    fluent_ = enabled;
    InvalidateRetouch();
}

void PortraitDetail::Shutdown() { worker_.reset(); Reset(); map_ = {}; }
void PortraitDetail::Reset() {
    InvalidateRetouch();
    map_.confidence = 0;
    map_.rgba.clear();
    lastTime_ = 0;
}

const PortraitMap& PortraitDetail::Update(const Frame& f, const FaceLandmarks& raw,
                                          const FaceLandmarks& screen, float smooth) {
    if (!raw.valid || !screen.valid || raw.weight < 0.02f) {
        if (lastTime_ != 0) Reset();
        return map_;
    }
    const double now = ClockMs();
    float x0 = 1, x1 = 0, y0 = 1, y1 = 0;
    for (int i = 0; i < 468; ++i) {
        const float x = screen.pts[2*i], y = screen.pts[2*i+1];
        if (!std::isfinite(x) || !std::isfinite(y)) { Reset(); return map_; }
        x0 = std::min(x0,x); x1 = std::max(x1,x);
        y0 = std::min(y0,y); y1 = std::max(y1,y);
    }
    if ((x1-x0)*f.width < 24 || (y1-y0)*f.height < 24 || x0>=1 || y0>=1 || x1<=0 || y1<=0) {
        Reset(); return map_;
    }
    map_.x = x0 - 0.03f*(x1-x0); map_.w = 1.06f*(x1-x0);
    map_.y = y0 - 0.03f*(y1-y0); map_.h = 1.06f*(y1-y0);
    map_.confidence = Unit(raw.weight);
    // Protect the vermilion separately from the skin mesh. Tone correction
    // extends outside the mesh (neck, ears), so mesh holes alone are insufficient.
    auto local = [&](int id) -> Point {
        return {(screen.pts[2*id] - map_.x) / map_.w, (screen.pts[2*id+1] - map_.y) / map_.h};
    };
    const auto left = local(61), right = local(291), upper = local(0), lower = local(17);
    const float ux = right.x-left.x, uy = right.y-left.y;
    const float width = std::max(0.04f, std::hypot(ux,uy));
    const float height = std::max(0.055f, std::fabs(ux*(lower.y-upper.y)-uy*(lower.x-upper.x))/width);
    map_.lipX = 0.5f*(upper.x+lower.x);
    map_.lipY = 0.5f*(upper.y+lower.y);
    map_.lipUx = ux / (width*width*0.55f);
    map_.lipUy = uy / (width*width*0.55f);
    map_.lipVx = -uy / (width*height*0.65f);
    map_.lipVy = ux / (width*height*0.65f);
    const auto chin = local(152);
    map_.jawX = chin.x;
    map_.jawY = chin.y;

    // The lower cheek samples reduce sensitivity to spectacle highlights,
    // green reflections near the temples and bangs covering the forehead.
    static constexpr int anchors[] = {50,280,151,205,425,206,426};
    constexpr size_t samples = 49 * (sizeof(anchors) / sizeof(anchors[0]));
    float luma[samples], yellow[samples], red[samples];
    int count = 0;
    const int radius = std::max(2, int(raw.boxW*f.width*0.035f));
    for (int id : anchors) {
        for (int j = -3; j <= 3; ++j) for (int i = -3; i <= 3; ++i) {
            int x = int(raw.pts[id*2]*f.width) + radius*i/3;
            int y = int(raw.pts[id*2+1]*f.height) + radius*j/3;
            if (x<0 || x>=f.width || y<0 || y>=f.height) continue;
            const auto* p = f.data.data() + size_t(y)*f.stride + size_t(x)*4;
            const float r = p[2]/255.f, g = p[1]/255.f, b = p[0]/255.f;
            float l = 0.299f*r + 0.587f*g + 0.114f*b;
            if (l < 0.09f || l > 0.93f || r+0.07f < g || b-r > 0.10f) continue;
            luma[count] = l; yellow[count] = g-b; red[count++] = r-g;
        }
    }
    auto median = [&](float* a, float fallback) {
        if (count < 12) return fallback;
        std::nth_element(a,a+count/2,a+count);
        return a[count/2];
    };
    const float fbLight = lastTime_ ? map_.light : 0.55f;
    const float fbYellow = lastTime_ ? map_.yellow : 0.06f;
    const float fbRed = lastTime_ ? map_.redness : 0.10f;
    float k = (!lastTime_ || offline_) ? 1.0f : float(1-std::exp(-(now-lastTime_)/500.0));
    map_.light += k*(median(luma, fbLight)-map_.light);
    map_.yellow += k*(median(yellow, fbYellow)-map_.yellow);
    map_.redness += k*(median(red, fbRed)-map_.redness);
    lastTime_ = now;

    std::shared_ptr<const Correction> result;
    float targetGain = 0.0f;
    // Weak smoothing is GPU-only. Don't run a clamped network crop on half a face.
    const float modelMix = fluent_ ? 0.0f : Unit((smooth - 0.30f) / 0.20f);
    const bool retouch = modelMix > 0 && raw.boxW*f.width >= 90 && raw.boxH*f.height >= 90 &&
                         raw.boxX > 0 && raw.boxY > 0 && raw.boxX + raw.boxW < 1 && raw.boxY + raw.boxH < 1;
    if (!retouch && retouching_) InvalidateRetouch();
    retouching_ = retouch;
    if (retouch) {
        if (!worker_) worker_ = std::make_unique<Worker>();
        Correction face{};
        face.centerX = (raw.boxX+0.5f*raw.boxW)*f.width;
        face.centerY = (raw.boxY+0.5f*raw.boxH)*f.height;
        face.width = 1.22f * std::max(raw.boxW*f.width,raw.boxH*f.height);
        face.yaw = (raw.pts[2]*f.width-face.centerX)/face.width;
        face.time = now;
        result = worker_->Analyze(f, raw, face, offline_);
        if (result) {
            const double age = now - result->time;
            const float shift = std::hypot(face.centerX-result->centerX,face.centerY-result->centerY)/face.width;
            const float margin = std::min({raw.boxX, raw.boxY, 1-raw.boxX-raw.boxW, 1-raw.boxY-raw.boxH});
            targetGain = modelMix * Unit(margin / 0.04f) * Unit(float((620-age)/260)) * Unit(1.6f-4.0f*shift) *
                         Unit(1.5f-3.0f*std::fabs(result->width/face.width-1)) *
                         Unit(1.30f-3.5f*std::fabs(face.yaw-result->yaw));
        }
    }
    if (offline_) {
        smoothGain_ = targetGain;
    } else {
        const float kG = std::clamp(k * 2.5f, 0.08f, 0.35f);
        smoothGain_ += (targetGain - smoothGain_) * kG;
    }
    const float gain = (result && smoothGain_ > 0.01f) ? smoothGain_ : 0.0f;
    Raster(map_,screen,gain > 0 ? result.get() : nullptr,gain);
    // The correction texture is already face-local. Ease new low-rate estimates
    // across display frames, never the face contour or current video pixels.
    if (!offline_ && gain > 0) {
        if (correction_.empty()) correction_.assign(map_.rgba.size(), 128.0f);
        const float blend = std::clamp(k * 3.5f,0.14f,0.85f);
        for (size_t p = 0; p < map_.rgba.size(); p += 4) {
            for (int ch = 0; ch < 3; ++ch) {
                float& old = correction_[p+ch];
                old += (map_.rgba[p+ch] - old)*blend;
                map_.rgba[p+ch] = uint8_t(old+0.5f);
            }
        }
    } else if (smoothGain_ < 0.01f) {
        correction_.clear();
    }
    return map_;
}
