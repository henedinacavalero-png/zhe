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

// One 8-byte load per output pixel gathers its two adjacent RGBA samples.
// Keep all eight fractional bits until the final vertical rounding. Biasing
// horizontal Q8 by -32768 lets signed PMADDWD do the vertical blend exactly.
struct PairTap {
    int offset[2];
    int16_t frac[8];
};

void Horizontal(const uint8_t* src, const std::vector<PairTap>& taps, __m128i* row) {
    const __m128i left = _mm_setr_epi8(0,-1,1,-1,2,-1,3,-1, 8,-1,9,-1,10,-1,11,-1);
    const __m128i right = _mm_setr_epi8(4,-1,5,-1,6,-1,7,-1, 12,-1,13,-1,14,-1,15,-1);
    for (const PairTap& t : taps) {
        const __m128i a = _mm_loadl_epi64(reinterpret_cast<const __m128i*>(src + t.offset[0]));
        const __m128i b = _mm_loadl_epi64(reinterpret_cast<const __m128i*>(src + t.offset[1]));
        const __m128i pixels = _mm_unpacklo_epi64(a, b);
        const __m128i l = _mm_shuffle_epi8(pixels, left);
        const __m128i r = _mm_shuffle_epi8(pixels, right);
        const __m128i f = _mm_loadu_si128(reinterpret_cast<const __m128i*>(t.frac));
        // Modular 16-bit arithmetic is exact here: the final signed result
        // 256*(l-128) + (r-l)*f is always in [-32768, 32512].
        const __m128i base = _mm_slli_epi16(_mm_sub_epi16(l, _mm_set1_epi16(128)), 8);
        *row++ = _mm_add_epi16(base, _mm_mullo_epi16(_mm_sub_epi16(r, l), f));
    }
}

inline __m128i BlendPair(__m128i a, __m128i b, __m128i weights) {
    const __m128i bias = _mm_set1_epi32((128 << 16) + 32768);
    const __m128i p = _mm_madd_epi16(_mm_unpacklo_epi16(a, b), weights);
    const __m128i q = _mm_madd_epi16(_mm_unpackhi_epi16(a, b), weights);
    return _mm_packs_epi32(_mm_srli_epi32(_mm_add_epi32(p, bias), 16),
                           _mm_srli_epi32(_mm_add_epi32(q, bias), 16));
}

void Vertical(const __m128i* a, const __m128i* b, int frac, uint8_t* dst, int width) {
    const __m128i weights = _mm_set1_epi32((frac << 16) | (256 - frac));
    const __m128i pack = _mm_setr_epi8(2,1,0, 6,5,4, 10,9,8, 14,13,12, -1,-1,-1,-1);
    for (int x = 0; x < width; x += 4, a += 2, b += 2) {
        const __m128i rgba = _mm_packus_epi16(BlendPair(a[0], b[0], weights),
                                             BlendPair(a[1], b[1], weights));
        const __m128i bgr = _mm_shuffle_epi8(rgba, pack);
        // Overlap stores only inside the active rectangle, never into bars.
        if (width - x >= 6) _mm_storeu_si128(reinterpret_cast<__m128i*>(dst + x * 3), bgr);
        else std::memcpy(dst + x * 3, &bgr, std::min(4, width - x) * 3);
    }
}

struct StreamFit {
    int srcW = 0, srcH = 0, left = 0, top = 0;
    std::vector<Tap> xs, ys;
    std::vector<PairTap> pairs;
    std::vector<__m128i> rows[2];

    void PreparePairs() {
        // Pad only the scratch rows to four pixels. For the clamped last
        // source pixel use the *preceding* pair at weight 256 (no overread).
        pairs.resize(((xs.size() + 3) / 4) * 2);
        for (size_t i = 0; i < pairs.size(); ++i) {
            for (int j = 0; j < 2; ++j) {
                const Tap t = xs[std::min(i * 2 + j, xs.size() - 1)];
                pairs[i].offset[j] = (t.hi - 1) * 4;
                std::fill_n(pairs[i].frac + j * 4, 4, int16_t(t.lo == t.hi ? 256 : t.frac));
            }
        }
        for (auto& row : rows) row.resize(pairs.size());
    }

    void Convert(const uint8_t* rgba, int w, int h, std::vector<uint8_t>& bgr, int dw, int dh,
                 bool reference) {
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
        const bool simd = !reference && w >= 2 && CpuHasSsse3();
        if (srcW != w || srcH != h) {
            srcW = w; srcH = h;
            const double scale = std::min(double(dw) / w, double(dh) / h);
            const int fw = std::clamp(int(std::lround(w * scale)), 1, dw);
            const int fh = std::clamp(int(std::lround(h * scale)), 1, dh);
            left = (dw - fw) / 2;
            top = (dh - fh) / 2;
            BuildAxis(xs, w, fw);
            BuildAxis(ys, h, fh);
            if (simd) PreparePairs();
            if (fw != dw || fh != dh) std::fill(bgr.begin(), bgr.end(), uint8_t(0));
        }
        if (simd) {
            // Adjacent source rows always have opposite parity. Reuse horizontal
            // results across destination lines, never across source frames.
            int cached[2] = {-1, -1};
            const auto getRow = [&](int index) {
                const int slot = index & 1;
                if (cached[slot] != index) {
                    Horizontal(rgba + size_t(index) * w * 4, pairs, rows[slot].data());
                    cached[slot] = index;
                }
                return rows[slot].data();
            };
            for (size_t y = 0; y < ys.size(); ++y) {
                const Tap t = ys[y];
                const auto* a = getRow(t.frac == 256 ? t.hi : t.lo);
                const auto* b = t.frac ? getRow(t.hi) : a;
                Vertical(a, b, t.frac, bgr.data() + ((top + y) * dw + left) * 3, int(xs.size()));
            }
            return;
        }
        // Original scalar reference, also handles one-column sources and non-SSSE3 CPUs.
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
        lastFresh_ = lastPicture_ = Clock::now();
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
        stoppedAt_ = Clock::now();
        if (hasNew_) ++stats_.cancelled;
        hasNew_ = false;
        SetEvent(wake_);
    }
    thread_.join();
    CloseHandles();
}

void SoftcamSink::Push(const uint8_t* rgba, int width, int height, int64_t captureTickMs,
                       uint64_t frameSeq, bool backgroundOnly) {
    if (!rgba || width < 1 || height < 1 || width > 16384 || height > 16384) return;
    std::lock_guard<std::mutex> lock(mutex_);
    if (!running_) return;
    Clock::duration packed{};
    if (width == width_ && height == height_) {
        const size_t bgrBytes = size_t(width) * height * 3;
        if (slot_.size() != bgrBytes) {
            if (slot_.capacity() > bgrBytes + 1024u * 1024u) std::vector<uint8_t>().swap(slot_);
            slot_.resize(bgrBytes);
        }
        const auto begin = Clock::now();
        RgbaToBgr(rgba, slot_.data(), width, height, width_);
        packed = Clock::now() - begin;
        slotIsBgr_ = true;
    } else {
        slot_.resize(size_t(width) * height * 4);
        std::memcpy(slot_.data(), rgba, slot_.size());
        slotIsBgr_ = false;
    }
    if (hasNew_) ++stats_.dropped;
    ++stats_.pushed;
    slotInfo_ = {width, height, captureTickMs, frameSeq ? frameSeq : stats_.pushed,
                 Clock::now(), packed, backgroundOnly};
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
        // A frame already dequeued at Stop may still enter scSendFrame afterwards.
        const auto now = running_ ? Clock::now() : std::max(stoppedAt_, lastFresh_);
        using Millis = std::chrono::duration<double, std::milli>;
        snapshot.freshAgeMs = Millis(now - lastFresh_).count();
        snapshot.pictureAgeMs = Millis(now - lastPicture_).count();
        if (snapshot.fresh)
            snapshot.maxFreshGapMs = std::max(snapshot.maxFreshGapMs, snapshot.freshAgeMs);
        if (!percentiles || history_.empty()) return snapshot;
        samples = history_;
    }
    std::vector<double> values;
    values.reserve(samples.size());
    auto ranks = [&](double Timing::*field, size_t low, size_t high, double& a, double& b) {
        values.clear();
        for (const Timing& item : samples) if (item.*field >= 0) values.push_back(item.*field);
        if (values.empty()) return;
        std::sort(values.begin(), values.end());
        a = values[(values.size() * low - 1) / 100];
        b = values[(values.size() * high - 1) / 100];
    };
    ranks(&Timing::queue, 50, 95, snapshot.queueP50Ms, snapshot.queueP95Ms);
    ranks(&Timing::convert, 50, 95, snapshot.convertP50Ms, snapshot.convertP95Ms);
    ranks(&Timing::capture, 50, 95, snapshot.captureP50Ms, snapshot.captureP95Ms);
    ranks(&Timing::send, 50, 95, snapshot.sendP50Ms, snapshot.sendP95Ms);
    ranks(&Timing::freshGap, 95, 99, snapshot.freshGapP95Ms, snapshot.freshGapP99Ms);
    return snapshot;
}

void SoftcamSink::ThreadMain() {
    using namespace std::chrono;
    const auto ms = [](Clock::duration d) { return duration<double, std::milli>(d).count(); };
    const auto period = duration_cast<Clock::duration>(duration<double>(1.0 / targetFps_));
    const double longGapMs = 2000.0 / targetFps_;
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

        if (freshIsBgr) {
            // The direct swap replaced the entire output, including any former
            // black bars. A -> full-frame -> A must recreate those bars.
            fit.srcW = 0;
        } else if (fresh) {
            const auto begin = Clock::now();
            fit.Convert(sendRgba_.data(), frame.width, frame.height, sendBuf_, width, height,
                        referenceScale_);
            frame.packed = Clock::now() - begin;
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
                stats_.convertMs = ms(frame.packed);
                stats_.captureToSendMs = (frame.captureTickMs > 0 && tick >= frame.captureTickMs)
                    ? double(tick - frame.captureTickMs) : -1;
                const double freshGap = stats_.fresh ? ms(sending - lastFresh_) : -1;
                stats_.maxFreshGapMs = std::max(stats_.maxFreshGapMs, freshGap);
                if (freshGap > longGapMs) ++stats_.longFreshGaps;
                lastFresh_ = sending;
                if (frame.backgroundOnly) ++stats_.backgroundFresh;
                else lastPicture_ = sending;
                stats_.repeatStreak = 0;
                const Timing timing{stats_.queueMs, stats_.convertMs, stats_.captureToSendMs,
                                    stats_.sendMs, freshGap};
                if (history_.size() < kHistory) history_.push_back(timing);
                else history_[stats_.fresh % kHistory] = timing;
                ++stats_.fresh;
            } else {
                ++stats_.repeated;
                ++stats_.repeatStreak;
                stats_.maxRepeatStreak = std::max(stats_.maxRepeatStreak, stats_.repeatStreak);
            }
            trace = TraceEnabled() && stats_.sent % 30 == 0;
        }
        if (trace) {
            const auto s = Stats(true);
            Logf("[PUSH] fresh=%llu repeat=%llu overwritten=%llu seq=%llu queue=%.2f/%.2fms "
                 "capture=%.1f/%.1fms convert=%.2f/%.2fms send=%.2f/%.2fms maxGap=%.2fms "
                 "freshGapP95/P99/max=%.1f/%.1f/%.1fms long=%llu streak=%llu/%llu "
                 "bgFresh=%llu freshAge=%.1fms pictureAge=%.1fms",
                 s.fresh, s.repeated, s.dropped, s.lastSeq, s.queueP50Ms, s.queueP95Ms,
                 s.captureP50Ms, s.captureP95Ms, s.convertP50Ms, s.convertP95Ms,
                 s.sendP50Ms, s.sendP95Ms, s.maxGapMs, s.freshGapP95Ms, s.freshGapP99Ms,
                 s.maxFreshGapMs, s.longFreshGaps, s.repeatStreak, s.maxRepeatStreak,
                 s.backgroundFresh, s.freshAgeMs, s.pictureAgeMs);
        }
    }
}
