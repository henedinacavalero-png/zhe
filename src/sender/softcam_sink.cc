// ------------------------------------------------------------------
// softcam_sink.cc
// ------------------------------------------------------------------
#include "sender/softcam_sink.h"

#include <softcam/softcam.h>

#include "log.h"
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <intrin.h>
#include <tmmintrin.h>

#include <algorithm>
#include <cmath>
#include <chrono>
#include <exception>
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
void RgbaToBgr(const uint8_t* __restrict src, uint8_t* __restrict dst, int width, int height,
               int dstWidth) {
    const bool useSsse3 = CpuHasSsse3();
    // Shuffle mask: 4 RGBA pixels -> 12 packed BGR bytes in lanes 0..11.
    const __m128i kShuf =
        _mm_setr_epi8(2, 1, 0, 6, 5, 4, 10, 9, 8, 14, 13, 12, -1, -1, -1, -1);

    for (int y = 0; y < height; ++y) {
        const uint8_t* s = src + (size_t)y * width * 4;
        uint8_t* d = dst + (size_t)y * dstWidth * 3;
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
        // A 4:3 scene in a 16:9 stream often only needs padding (e.g.
        // 1440x1080 in 1920x1080). Avoid identity bilinear interpolation.
        if ((w == dw && h <= dh) || (h == dh && w <= dw)) {
            if ((w != dw || h != dh) && (w != srcW || h != srcH))
                std::fill(bgr.begin(), bgr.end(), uint8_t(0));
            const size_t offset = size_t((dh - h) / 2) * dw + (dw - w) / 2;
            RgbaToBgr(rgba, bgr.data() + offset * 3, w, h, dw);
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
            std::fill(bgr.begin(), bgr.end(), uint8_t(0));  // clear newly exposed bars once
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
    static const bool on = GetEnvironmentVariableW(L"SOFTCAM_TRACE", nullptr, 0) != 0;
    return on;
}

}  // namespace

SoftcamSink::~SoftcamSink() {
    Stop();
}

bool SoftcamSink::Start(int width, int height, int targetFps, std::string& error) {
    std::lock_guard<std::mutex> lifetime(lifecycle_);
    if (running_) return true;
    if (width < 1 || height < 1 || width > 16384 || height > 16384 ||
        width % 4 || height % 4) {
        error = "softcam requires dimensions 4..16384, multiples of 4";
        return false;
    }
    wake_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!wake_) {
        error = "cannot create softcam wake event";
        return false;
    }
    timer_ = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
                                   TIMER_ALL_ACCESS);
    if (!timer_) timer_ = CreateWaitableTimerW(nullptr, FALSE, nullptr);
    // Zero disables library pacing. The worker imposes a deadline ONLY on repeats.
    if (!probeSend_) {
        camera_ = scCreateCamera(width, height, 0.0f);
        if (!camera_) {
            CloseHandles();
            error = "scCreateCamera failed (another Softcam sender may already be running)";
            return false;
        }
    }
    try {
        std::lock_guard<std::mutex> lock(mutex_);
        const size_t pixels = size_t(width) * height;
        // Fast matching-size path stores packed BGR24 directly (5.9 MB instead of two
        // 8.3 MB RGBA buffers -> saves ~10.4 MB RAM at 1080p!). sendRgba_ allocates
        // lazily only if scaling/letterboxing is requested.
        slot_.resize(pixels * 3);
        slotIsBgr_ = true;
        std::vector<uint8_t>().swap(sendRgba_);
        sendBuf_.resize(pixels * 3);
        history_.reserve(kHistory);
        width_ = width;
        height_ = height;
        targetFps_ = targetFps > 0 ? targetFps : 30;
        hasNew_ = false;
        // Worker must acquire mutex_ before checking running_. Publish only after
        // successful thread creation; concurrent Push cannot see partial setup.
        thread_ = std::thread(&SoftcamSink::ThreadMain, this);
        stats_ = {};
        history_.clear();
        running_ = true;
    } catch (const std::exception& e) {
        CloseHandles();
        error = e.what();
        return false;
    }
    return true;
}

void SoftcamSink::CloseHandles() {
    if (camera_) scDeleteCamera(camera_);
    if (timer_) CloseHandle(timer_);
    if (wake_) CloseHandle(wake_);
    camera_ = timer_ = wake_ = nullptr;
}

void SoftcamSink::Stop() {
    std::lock_guard<std::mutex> lifetime(lifecycle_);
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!running_.exchange(false)) return;
        if (hasNew_) ++stats_.cancelled;
        hasNew_ = false;
        SetEvent(wake_);
    }
    thread_.join();
    CloseHandles();
}

void SoftcamSink::Push(const uint8_t* rgba, int width, int height, int64_t captureTickMs,
                       uint64_t frameSeq) {
    if (!rgba || width < 1 || height < 1 || width > 16384 || height > 16384) return;
    std::lock_guard<std::mutex> lock(mutex_);
    if (!running_) return;
    if (width == width_ && height == height_) {
        const size_t bgrBytes = size_t(width) * height * 3;
        if (slot_.size() != bgrBytes) {
            if (slot_.capacity() > bgrBytes + 1024u * 1024u) std::vector<uint8_t>().swap(slot_);
            slot_.resize(bgrBytes);
        }
        RgbaToBgr(rgba, slot_.data(), width, height, width_);
        slotIsBgr_ = true;
    } else {
        slot_.resize(size_t(width) * height * 4);
        std::memcpy(slot_.data(), rgba, slot_.size());
        slotIsBgr_ = false;
    }
    if (hasNew_) ++stats_.dropped;
    ++stats_.pushed;
    slotInfo_ = {width, height, captureTickMs, frameSeq ? frameSeq : stats_.pushed, Clock::now()};
    // SetEvent is sticky across the unlock -> wait transition, and coalesces
    // bursts. Keep the handle protected until the signal has been delivered.
    if (!hasNew_) SetEvent(wake_);
    hasNew_ = true;
}

bool SoftcamSink::IsConnected() const {
    std::lock_guard<std::mutex> lifetime(lifecycle_);
    return camera_ && scIsConnected(camera_);
}

SoftcamStats SoftcamSink::Stats(bool percentiles) const {
    SoftcamStats snapshot;
    std::vector<Timing> samples;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        snapshot = stats_;
        if (!percentiles || history_.empty()) return snapshot;
        samples = history_;
    }
    std::vector<double> values;
    values.reserve(samples.size());
    auto ranks = [&](double Timing::*field, double& p50, double& p95) {
        values.clear();
        for (const Timing& item : samples) if (item.*field >= 0) values.push_back(item.*field);
        if (values.empty()) return;
        std::sort(values.begin(), values.end());
        p50 = values[(values.size() - 1) / 2];
        p95 = values[(values.size() * 95 - 1) / 100];
    };
    ranks(&Timing::queue, snapshot.queueP50Ms, snapshot.queueP95Ms);
    ranks(&Timing::convert, snapshot.convertP50Ms, snapshot.convertP95Ms);
    ranks(&Timing::capture, snapshot.captureP50Ms, snapshot.captureP95Ms);
    ranks(&Timing::send, snapshot.sendP50Ms, snapshot.sendP95Ms);
    return snapshot;
}

void SoftcamSink::ThreadMain() {
    using namespace std::chrono;
    const auto ms = [](Clock::duration d) { return duration<double, std::milli>(d).count(); };
    const auto period = duration_cast<Clock::duration>(duration<double>(1.0 / targetFps_));
    // One grace per fresh frame; no grace accumulation while idle. Keep the
    // exact fractional period (e.g. 33.333ms) instead of flooring to 33ms.
    // Many 30 Hz UVC cameras exhibit occasional 16/54-56 ms USB transfer jitter;
    // allowing ~26.7 ms grace (60 ms total before repeating) prevents false
    // repeat frames during live 30 fps streaming without delaying fresh frames.
    const auto grace = std::min(period * 4 / 5, duration_cast<Clock::duration>(milliseconds(28)));
    const int width = width_, height = height_;
    HANDLE handles[] = {wake_, timer_};
    StreamFit fit;
    FrameInfo frame{};
    Clock::time_point nextRepeat{}, previous{};
    bool primed = false;
    for (;;) {
        bool fresh = false;
        bool freshIsBgr = false;
        bool wait = false;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (!running_) break;
            if (hasNew_) {
                if (slotIsBgr_) {
                    sendBuf_.swap(slot_);
                    freshIsBgr = true;
                } else {
                    sendRgba_.swap(slot_);
                    freshIsBgr = false;
                }
                frame = slotInfo_;
                hasNew_ = false;
                fresh = true;
            } else {
                // Decide whether a repeat is due in the same critical section
                // as the empty-slot check, even if preempted before waiting.
                wait = !primed || Clock::now() < nextRepeat;
            }
        }
        if (wait) {
            if (!primed) {
                WaitForSingleObject(wake_, INFINITE);  // never publish uninitialized pixels
                continue;
            }
            const auto left = nextRepeat - Clock::now();
            if (left > Clock::duration::zero()) {
                LARGE_INTEGER due;
                due.QuadPart = -std::max<LONGLONG>(1, duration_cast<nanoseconds>(left).count() / 100);
                if (timer_ && SetWaitableTimer(timer_, &due, 0, nullptr, nullptr, FALSE)) {
                    WaitForMultipleObjects(2, handles, FALSE, INFINITE);
                } else {
                    WaitForSingleObject(wake_, DWORD(std::ceil(ms(left))));
                }
            }
            continue;  // both wakes recheck Stop and take the newest slot first
        }

        const auto begin = Clock::now();
        if (fresh && !freshIsBgr) {
            fit.Convert(sendRgba_.data(), frame.width, frame.height, sendBuf_, width, height);
        }
        const int64_t tick = int64_t(GetTickCount64());
        const auto sending = Clock::now();
        if (probeSend_) probeSend_(context_, sendBuf_.data());
        else scSendFrame(camera_, sendBuf_.data());
        const auto done = Clock::now();
        const double gap = primed ? ms(sending - previous) : 0;
        previous = sending;
        primed = true;
        nextRepeat = fresh ? sending + period + grace : nextRepeat + period;
        if (nextRepeat <= done) nextRepeat = done + period;  // don't catch up in a burst

        bool trace = false;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            ++stats_.sent;
            stats_.gapMs = gap;
            stats_.maxGapMs = std::max(stats_.maxGapMs, gap);
            stats_.sendMs = ms(done - sending);
            if (fresh) {
                stats_.lastSeq = frame.seq;
                stats_.queueMs = ms(sending - frame.queued);
                stats_.convertMs = ms(sending - begin);
                stats_.captureToSendMs = (frame.captureTickMs > 0 && tick >= frame.captureTickMs)
                    ? double(tick - frame.captureTickMs) : -1;
                const Timing timing{stats_.queueMs, stats_.convertMs, stats_.captureToSendMs, stats_.sendMs};
                if (history_.size() < kHistory) history_.push_back(timing);
                else history_[stats_.fresh % kHistory] = timing;
                ++stats_.fresh;
            } else {
                ++stats_.repeated;
            }
            trace = TraceEnabled() && stats_.sent % 30 == 0;
        }
        if (trace) {
            const auto s = Stats(true);
            Logf("[PUSH] fresh=%llu repeat=%llu overwritten=%llu seq=%llu queue=%.2f/%.2fms "
                 "capture=%.1f/%.1fms convert=%.2f/%.2fms send=%.2f/%.2fms maxGap=%.2fms",
                 s.fresh, s.repeated, s.dropped, s.lastSeq, s.queueP50Ms, s.queueP95Ms,
                 s.captureP50Ms, s.captureP95Ms, s.convertP50Ms, s.convertP95Ms,
                 s.sendP50Ms, s.sendP95Ms, s.maxGapMs);
        }
    }
}
