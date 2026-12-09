// ------------------------------------------------------------------
// softcam_sink.cc
// ------------------------------------------------------------------
#include "sender/softcam_sink.h"

#include <softcam/softcam.h>

#include "log.h"
#include "precise_sleep.h"

#include <intrin.h>
#include <tmmintrin.h>

#include <algorithm>
#include <cmath>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace {

bool CpuHasSsse3() {
    static const bool supported = [] {
        int info[4] = {};
        __cpuid(info, 1);
        return (info[2] & (1 << 9)) != 0;  // ECX bit 9 = SSSE3
    }();
    return supported;
}

// RGBA (4 B/px) -> packed BGR (3 B/px).
// Uses SSSE3 `_mm_shuffle_epi8` (16 bytes -> 12 packed BGR bytes in one
// instruction) when available (~0.4 ms at 1080p), with a clean 32-bit fallback.
void RgbaToBgr(const uint8_t* __restrict src, uint8_t* __restrict dst, int width, int height) {
    const bool useSsse3 = CpuHasSsse3();
    // Shuffle mask: 4 RGBA pixels -> 12 packed BGR bytes in lanes 0..11.
    const __m128i kShuf =
        _mm_setr_epi8(2, 1, 0, 6, 5, 4, 10, 9, 8, 14, 13, 12, -1, -1, -1, -1);

    for (int y = 0; y < height; ++y) {
        const uint8_t* s = src + (size_t)y * width * 4;
        uint8_t* d = dst + (size_t)y * width * 3;
        int x = 0;
        if (useSsse3) {
            // Stop 4 pixels early so the 16-byte unaligned store never overruns row end.
            for (; x + 8 <= width; x += 4) {
                const __m128i rgba = _mm_loadu_si128(reinterpret_cast<const __m128i*>(s));
                const __m128i bgr = _mm_shuffle_epi8(rgba, kShuf);
                _mm_storeu_si128(reinterpret_cast<__m128i*>(d + (size_t)x * 3), bgr);
                s += 16;
            }
        }
        for (; x + 4 <= width; x += 4) {
            const uint32_t p0 = *reinterpret_cast<const uint32_t*>(s + 0);
            const uint32_t p1 = *reinterpret_cast<const uint32_t*>(s + 4);
            const uint32_t p2 = *reinterpret_cast<const uint32_t*>(s + 8);
            const uint32_t p3 = *reinterpret_cast<const uint32_t*>(s + 12);
            const uint32_t q0 = ((p0 & 0x00FF0000u) >> 16) | (p0 & 0x0000FF00u) |
                                ((p0 & 0x000000FFu) << 16);
            const uint32_t q1 = ((p1 & 0x00FF0000u) >> 16) | (p1 & 0x0000FF00u) |
                                ((p1 & 0x000000FFu) << 16);
            const uint32_t q2 = ((p2 & 0x00FF0000u) >> 16) | (p2 & 0x0000FF00u) |
                                ((p2 & 0x000000FFu) << 16);
            const uint32_t q3 = ((p3 & 0x00FF0000u) >> 16) | (p3 & 0x0000FF00u) |
                                ((p3 & 0x000000FFu) << 16);
            uint8_t* o = d + (size_t)x * 3;
            o[0] = (uint8_t)(q0 & 0xFF);
            o[1] = (uint8_t)((q0 >> 8) & 0xFF);
            o[2] = (uint8_t)((q0 >> 16) & 0xFF);
            o[3] = (uint8_t)(q1 & 0xFF);
            o[4] = (uint8_t)((q1 >> 8) & 0xFF);
            o[5] = (uint8_t)((q1 >> 16) & 0xFF);
            o[6] = (uint8_t)(q2 & 0xFF);
            o[7] = (uint8_t)((q2 >> 8) & 0xFF);
            o[8] = (uint8_t)((q2 >> 16) & 0xFF);
            o[9] = (uint8_t)(q3 & 0xFF);
            o[10] = (uint8_t)((q3 >> 8) & 0xFF);
            o[11] = (uint8_t)((q3 >> 16) & 0xFF);
            s += 16;
        }
        for (; x < width; ++x) {
            d[x * 3 + 0] = s[2];
            d[x * 3 + 1] = s[1];
            d[x * 3 + 2] = s[0];
            s += 4;
        }
    }
}

// Pixel-centred bilinear sampling. Rebuild these tables only when input geometry changes.
struct Tap { int lo, hi, frac; };
void BuildAxis(std::vector<Tap>& axis, int source, int dest) {
    axis.resize(dest);
    for (int i = 0; i < dest; ++i) {
        const double at = std::clamp((i + 0.5) * source / dest - 0.5, 0.0, double(source - 1));
        const int lo = int(at);
        axis[i] = {lo, std::min(lo + 1, source - 1), int((at - lo) * 256 + 0.5)};
    }
}

struct StreamFit {
    int srcW = 0, srcH = 0, left = 0, top = 0;
    std::vector<Tap> xs, ys;

    void Convert(const uint8_t* rgba, int w, int h, std::vector<uint8_t>& bgr, int dw, int dh) {
        if (w == dw && h == dh) {
            RgbaToBgr(rgba, bgr.data(), w, h);
            srcW = w; srcH = h;
            return;
        }
        if (srcW != w || srcH != h) {
            srcW = w; srcH = h;
            const double scale = std::min(double(dw) / w, double(dh) / h);
            const int fw = std::clamp(int(std::lround(w * scale)), 1, dw);
            const int fh = std::clamp(int(std::lround(h * scale)), 1, dh);
            left = (dw - fw) / 2;
            top = (dh - fh) / 2;
            BuildAxis(xs, w, fw);
            BuildAxis(ys, h, fh);
            std::fill(bgr.begin(), bgr.end(), 0);  // clear newly exposed bars once
        }
        for (size_t y = 0; y < ys.size(); ++y) {
            const Tap ty = ys[y];
            const uint8_t* a = rgba + size_t(ty.lo) * w * 4;
            const uint8_t* b = rgba + size_t(ty.hi) * w * 4;
            uint8_t* d = bgr.data() + ((top + y) * dw + left) * 3;
            for (const Tap& tx : xs) {
                for (int c = 2; c >= 0; --c) {
                    const int l = tx.lo * 4 + c, r = tx.hi * 4 + c;
                    const int ab = a[l] * (256 - tx.frac) + a[r] * tx.frac;
                    const int cd = b[l] * (256 - tx.frac) + b[r] * tx.frac;
                    *d++ = uint8_t((ab * (256 - ty.frac) + cd * ty.frac + 32768) >> 16);
                }
            }
        }
    }
};

bool TraceEnabled() {
    static const bool on = std::getenv("SOFTCAM_TRACE") != nullptr;
    return on;
}

}  // namespace

SoftcamSink::~SoftcamSink() {
    Stop();
}

bool SoftcamSink::Start(int width, int height, int targetFps, std::string& error) {
    if (running_.load()) return true;

    if ((width % 4) != 0 || (height % 4) != 0) {
        error = "softcam requires width/height to be multiples of 4";
        return false;
    }

    width_ = width;
    height_ = height;
    targetFps_ = (targetFps > 0) ? targetFps : 30;
    intervalMs_ = 1000 / targetFps_;

    // framerate 0 => softcam does no internal pacing; we throttle ourselves
    camera_ = scCreateCamera(width_, height_, 0.0f);
    if (!camera_) {
        error = "scCreateCamera failed (another Softcam sender may already be running)";
        return false;
    }

    // The producer slot holds RGBA (a plain memcpy from the engine output), the
    // channel swap happens on the sender thread so it never lands on the render
    // loop.
    slot_.assign((size_t)width_ * height_ * 4, 0);
    sendRgba_.assign((size_t)width_ * height_ * 4, 0);
    sendBuf_.assign((size_t)width_ * height_ * 3, 0);
    hasNew_ = false;
    running_.store(true);
    thread_ = std::thread(&SoftcamSink::ThreadMain, this);
    return true;
}

void SoftcamSink::Stop() {
    if (!running_.exchange(false)) return;
    cv_.notify_all();
    if (thread_.joinable()) thread_.join();
    if (camera_) {
        scDeleteCamera(camera_);
        camera_ = nullptr;
    }
}

void SoftcamSink::Push(const uint8_t* rgba, int width, int height) {
    if (!running_.load() || !rgba) return;
    if (width <= 0 || height <= 0) return;

    std::lock_guard<std::mutex> lock(mutex_);
    if (hasNew_) ++stats_.dropped;  // previous frame never got sent

    // Engine output is tightly packed RGBA, so this is one linear copy: the
    // per-pixel work moved to ThreadMain (see SoftcamSink::ThreadMain).
    slotW_ = width;
    slotH_ = height;
    slot_.resize((size_t)width * height * 4);
    std::memcpy(slot_.data(), rgba, slot_.size());
    hasNew_ = true;
    ++stats_.pushed;
    cv_.notify_one();
}

bool SoftcamSink::IsConnected() const {
    return camera_ ? scIsConnected(camera_) : false;
}

void SoftcamSink::ThreadMain() {
    // Timer driven on purpose: the camera can deliver frames in bursts (this
    // HP camera hands over ~15 frames every ~500 ms). Sending only when a new
    // frame arrives made the virtual camera freeze between bursts, and a
    // depth-1 slot then threw away 14 of every 15 frames. Sending the newest
    // buffer at a fixed cadence keeps the client smooth and keeps the freshest
    // content, at the cost of repeating a frame while the source is idle.
    auto next = std::chrono::steady_clock::now();
    double convMs = 0.0, sendMs = 0.0, maxGap = 0.0;
    int repeatCount = 0;
    auto lastSendAt = std::chrono::steady_clock::now();
    int traceFrames = 0;
    auto traceStart = std::chrono::steady_clock::now();

    StreamFit fit;
    int frameW = 0, frameH = 0;
    while (running_.load()) {
        bool fresh = false;
        {
            std::unique_lock<std::mutex> lock(mutex_);
            if (hasNew_) {
                sendRgba_.swap(slot_);
                frameW = slotW_;
                frameH = slotH_;
                hasNew_ = false;
                fresh = true;
            }
        }

        const auto now = std::chrono::steady_clock::now();
        if (now < next) {
            // std::this_thread::sleep_until rounds up to the system tick, which
            // spaced frames up to 46 ms apart; the consumer renders that as a
            // freeze. The high-resolution timer keeps the cadence at ~33 ms.
            precise::SleepUntil(next);
        }
        next += std::chrono::milliseconds(intervalMs_);
        if (next < std::chrono::steady_clock::now()) {
            next = std::chrono::steady_clock::now();  // fell behind, resync
        }

        const auto t0 = std::chrono::steady_clock::now();
        if (fresh) fit.Convert(sendRgba_.data(), frameW, frameH, sendBuf_, width_, height_);
        const auto t1 = std::chrono::steady_clock::now();
        scSendFrame(camera_, sendBuf_.data());
        const auto t2 = std::chrono::steady_clock::now();

        convMs += std::chrono::duration<double, std::milli>(t1 - t0).count();
        sendMs += std::chrono::duration<double, std::milli>(t2 - t1).count();
        ++stats_.sent;
        if (!fresh) ++repeatCount;  // same pixels as the previous send
        if (traceFrames > 0) {
            const double gap =
                std::chrono::duration<double, std::milli>(t1 - lastSendAt).count();
            if (gap > maxGap) maxGap = gap;
        }
        lastSendAt = t1;

        if (TraceEnabled() && ++traceFrames >= 30) {
            const double span =
                std::chrono::duration<double, std::milli>(
                    std::chrono::steady_clock::now() - traceStart).count();
            Logf("[PUSH] fps=%.1f conv=%.1fms send=%.1fms repeats=%d gapMax=%.0fms",
                 30000.0 / span, convMs / 30.0, sendMs / 30.0, repeatCount, maxGap);
            traceFrames = 0;
            repeatCount = 0;
            maxGap = 0.0;
            convMs = sendMs = 0.0;
            traceStart = std::chrono::steady_clock::now();
        }
    }
}