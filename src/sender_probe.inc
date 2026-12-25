#ifdef SENDER_PROBE_LOOPBACK
#include "sender/softcam_loopback.h"
#else
// --sender-probe exercises the real worker, but never opens Softcam or a camera.
// SOFTCAM_PROBE_SECONDS=60 SOFTCAM_PROBE_RUNS=3 for the longer acceptance run.
#include "sender/softcam_sink.h"
#include "precise_sleep.h"
#include <algorithm>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <initializer_list>

namespace sender_probe {
using Clock = std::chrono::steady_clock;

static int Setting(const char* name, int fallback, int limit) {
    char text[16]{};
    const DWORD n = GetEnvironmentVariableA(name, text, sizeof(text));
    if (!n) return fallback;
    if (n >= sizeof(text)) return 0;
    char* end = nullptr;
    const long value = std::strtol(text, &end, 10);
    return !*end && value > 0 && value <= limit ? int(value) : 0;
}

// Only the sender thread inspects pixels. The gate lets Push overwrite a full
// slot deterministically while the first delivery is still in progress.
struct Receiver {
    int w, h;
    std::mutex mutex;
    std::condition_variable cv;
    bool block = false, entered = false, timedOut = false;
    uint64_t calls = 0;
    uint8_t corner = 0, b = 0, g = 0, r = 0;

    Receiver(int width, int height) : w(width), h(height) {}
    static void Send(void* ctx, const uint8_t* bgr) {
        auto& self = *static_cast<Receiver*>(ctx);
        ++self.calls;
        self.corner = bgr[0];
        const auto* p = bgr + ((self.h / 2) * self.w + self.w / 2) * 3;
        self.b = p[0]; self.g = p[1]; self.r = p[2];
        std::unique_lock<std::mutex> guard(self.mutex);
        if (self.block) {
            self.entered = true;
            self.cv.notify_one();
            self.timedOut = !self.cv.wait_for(guard, std::chrono::seconds(2), [&]{ return !self.block; });
        }
    }
};

static bool Wait(SoftcamSink& sink, uint64_t seq, uint64_t repeats = 0, uint64_t fresh = 0) {
    const auto end = Clock::now() + std::chrono::seconds(1);
    do {
        const auto s = sink.Stats();
        if (s.lastSeq == seq && s.repeated >= repeats && s.fresh >= fresh) return true;
        precise::SleepMs(1);
    } while (Clock::now() < end);
    return false;
}

// Independent integer pixel-centre mapping and four-tap sum. No shared
// geometry, SIMD, row-cache or RGBA packing code with the sender.
struct Sample { int first, last, weight; };
static Sample SampleAt(int i, int src, int dst) {
    const int denom = 2 * dst;
    const int pos = std::clamp((2 * i + 1) * src - dst, 0, (src - 1) * denom);
    const int first = pos / denom;
    return {first, std::min(first + 1, src - 1), ((pos % denom) * 256 + dst) / denom};
}

static bool CheckPixels(const std::vector<uint8_t>& rgba, int w, int h,
                        const std::vector<uint8_t>& bgr, int dw, int dh) {
    const int fw = std::clamp((w * dh + h / 2) / h, 1, dw);
    const int fh = std::clamp((h * dw + w / 2) / w, 1, dh);
    const int left = (dw - fw) / 2, top = (dh - fh) / 2;
    for (int y = 0; y < dh; ++y) {
        const Sample v = SampleAt(y - top, h, fh);
        for (int x = 0; x < dw; ++x) {
            const bool inside = x >= left && x < left + fw && y >= top && y < top + fh;
            const Sample u = SampleAt(x - left, w, fw);
            for (int c = 0; c < 3; ++c) {
                const auto channel = [&](int i, int j) { return rgba[(j * w + i) * 4 + 2 - c]; };
                const int expected = !inside ? 0 : (32768 +
                    channel(u.first, v.first) * (256 - u.weight) * (256 - v.weight) +
                    channel(u.last, v.first) * u.weight * (256 - v.weight) +
                    channel(u.first, v.last) * (256 - u.weight) * v.weight +
                    channel(u.last, v.last) * u.weight * v.weight) / 65536;
                const int actual = bgr[(y * dw + x) * 3 + c];
                if (actual != expected) {
                    printf("[sender] FAIL %dx%d->%dx%d x=%d y=%d BGR[%d]=%d expected=%d\n",
                           w, h, dw, dh, x, y, c, actual, expected);
                    return false;
                }
            }
        }
    }
    return true;
}

struct Geometry { int w, h; };
struct Snapshot {
    std::mutex mutex;
    std::vector<uint8_t> bgr;
    static void Send(void* ctx, const uint8_t* data) {
        auto& self = *static_cast<Snapshot*>(ctx);
        std::lock_guard<std::mutex> guard(self.mutex);
        std::memcpy(self.bgr.data(), data, self.bgr.size());
    }
};

static bool SwitchSizes(int dw, int dh, std::initializer_list<Geometry> inputs, bool reference) {
    Snapshot output;
    output.bgr.resize(size_t(dw) * dh * 3);
    SoftcamSink sink(Snapshot::Send, &output, reference);
    std::string error;
    if (!sink.Start(dw, dh, 30, error)) return false;
    uint64_t seq = 0;
    uint32_t seed = 1;
    for (auto [w, h] : inputs) {
        std::vector<uint8_t> rgba(size_t(w) * h * 4);
        for (auto& value : rgba) {
            seed = 1664525u * seed + 1013904223u;
            value = uint8_t(seed >> 24);  // nonuniform colours and independent alpha
        }
        sink.Push(rgba.data(), w, h, 0, ++seq);
        if (!Wait(sink, seq)) return false;
        std::lock_guard<std::mutex> guard(output.mutex);
        if (!CheckPixels(rgba, w, h, output.bgr, dw, dh)) return false;
    }
    sink.Stop();
    const auto s = sink.Stats();
    const bool ok = s.fresh == seq && !s.dropped && !s.cancelled && s.lastSeq == seq;
    printf("[sender] %s exact pixels + resize x%llu ->%dx%d (%s)\n", ok ? "PASS" : "FAIL",
           seq, dw, dh, reference ? "reference" : "auto");
    return ok;
}

static bool Pixels() {
    // Small/tail/odd/degenerate extents, clamped ends, repeated dimensions,
    // and A -> full -> A for scaled bars and both padding-only orientations.
    bool ok = true;
    for (bool reference : {false, true}) {
        ok &= SwitchSizes(32, 24, {{1,1}, {2,1}, {1,3}, {2,51}, {3,25}, {5,24}, {7,13},
            {7,13}, {32,24}, {7,13}, {35,19}, {32,24}, {35,19}, {13,24}, {32,24},
            {13,24}, {32,15}, {32,24}, {32,15}, {67,49}, {93,256}}, reference);
    }
    ok &= SwitchSizes(1920, 1080, {{1280,720}, {1280,720}, {1440,1080}, {1920,1080},
        {1440,1080}, {640,480}, {1920,1080}, {640,480}, {720,1280}, {1280,720}}, false);
    ok &= SwitchSizes(1280, 720, {{1920,1080}, {1280,720}, {854,480}, {1920,1080}}, false);
    return ok;
}

// Serialize deliveries so even a slow scalar baseline measures every conversion,
// without including pacing, producer copies, receiver work or polling in convertMs.
static bool Benchmark(int w, int h, int dw, int dh) {
    double median[2] = {}, p95[2] = {};
    std::vector<uint8_t> rgba(size_t(w) * h * 4, 91);
    for (int ref = 0; ref < 2; ++ref) {
        Receiver receiver(dw, dh);
        SoftcamSink sink(Receiver::Send, &receiver, ref != 0);
        std::string error;
        if (!sink.Start(dw, dh, 1, error)) return false;
        std::vector<double> times;
        for (int i = 1; i <= 23; ++i) {
            rgba[0] = uint8_t(i);
            sink.Push(rgba.data(), w, h, 0, i);
            if (!Wait(sink, i)) return false;
            if (i > 2) times.push_back(sink.Stats().convertMs);
        }
        sink.Stop();
        if (sink.Stats().fresh != 23 || sink.Stats().dropped) return false;
        std::sort(times.begin(), times.end());
        median[ref] = times[times.size() / 2];
        p95[ref] = times[(times.size() * 95 - 1) / 100];
    }
    printf("[sender] CPU convert %dx%d->%dx%d n=21 p50/p95(ms) auto=%.3f/%.3f "
           "reference=%.3f/%.3f speedup=%.2fx\n", w, h, dw, dh, median[0], p95[0],
           median[1], p95[1], median[0] > 0 ? median[1] / median[0] : 0);
    return median[0] > 0 && median[1] > 0;
}

static bool Stable(int fps, int seconds, int w, int h, int dw, int dh, bool bars) {
    Receiver receiver(dw, dh);
    SoftcamSink sink(Receiver::Send, &receiver);
    std::string error;
    if (!sink.Start(receiver.w, receiver.h, fps, error)) {
        printf("[sender] FAIL Start: %s\n", error.c_str());
        return false;
    }
    std::vector<uint8_t> rgba(size_t(w) * h * 4, 77);
    const auto start = Clock::now();
    const int count = seconds * fps + 1;
    bool consistent = true;
    for (int i = 0; i < count; ++i) {
        precise::SleepUntil(start + std::chrono::nanoseconds(i * 1000000000LL / fps));
        const auto tick = GetTickCount64();
        rgba[((h / 2) * w + w / 2) * 4] = uint8_t(i);
        sink.Push(rgba.data(), w, h, tick, 1000 + i);
        const auto s = sink.Stats();
        consistent &= s.fresh + s.repeated == s.sent && s.pushed == uint64_t(i + 1) &&
                      s.fresh + s.dropped <= s.pushed && s.pushed - s.fresh - s.dropped <= 2;
    }
    const bool delivered = Wait(sink, 1000 + count - 1);
    sink.Stop();
    const double span = std::chrono::duration<double>(Clock::now() - start).count();
    const auto s = sink.Stats(true);
    const double freshFps = s.fresh ? (s.fresh - 1) / span : 0;
    const double repeats = s.sent ? 100.0 * s.repeated / s.sent : 0;
    const bool queueGoal = s.queueP95Ms >= 0 && s.queueP95Ms <= 250.0 / fps;
    const bool ok = consistent && delivered && s.sent == receiver.calls && !s.cancelled &&
        s.sent == s.fresh + s.repeated && s.fresh + s.dropped == s.pushed &&
        !s.backgroundFresh && s.freshGapP95Ms > 0 && s.freshGapP95Ms <= s.freshGapP99Ms &&
        s.freshGapP99Ms <= s.maxFreshGapMs && s.maxRepeatStreak <= s.repeated &&
        s.queueP50Ms >= 0 && s.queueP50Ms <= s.queueP95Ms && s.captureP50Ms >= 0 &&
        s.sendP50Ms >= 0 && s.convertP50Ms >= 0 && freshFps >= fps * 0.9 && repeats <= 10 &&
        (fps != 30 || queueGoal) && receiver.corner == (bars ? 0 : 77) &&
        s.maxGapMs <= 3000.0 / fps;
    printf("[sender] %s mock %dx%d->%dx%d %dfps span=%.2fs pushed=%llu fresh=%llu "
           "fps=%.2f repeat=%llu(%.2f%%) overwritten=%llu maxGap=%.2fms "
           "freshGapP95/P99/max=%.2f/%.2f/%.2fms long=%llu maxRepeatStreak=%llu "
           "p50/p95(ms) queue=%.3f/%.3f convert=%.3f/%.3f send=%.3f/%.3f "
           "capture=%.1f/%.1f quarterFrame=%s\n", ok ? "PASS" : "FAIL", w, h, dw, dh, fps, span,
           s.pushed, s.fresh, freshFps, s.repeated, repeats, s.dropped, s.maxGapMs,
           s.freshGapP95Ms, s.freshGapP99Ms, s.maxFreshGapMs, s.longFreshGaps, s.maxRepeatStreak,
           s.queueP50Ms, s.queueP95Ms, s.convertP50Ms, s.convertP95Ms,
           s.sendP50Ms, s.sendP95Ms, s.captureP50Ms, s.captureP95Ms, queueGoal ? "yes" : "no");
    fflush(stdout);
    return ok;
}

static bool UnevenCadence() {
    Receiver receiver(320, 240);
    SoftcamSink sink(Receiver::Send, &receiver);
    std::string error;
    if (!sink.Start(320, 240, 30, error)) return false;
    std::vector<uint8_t> rgba(320 * 240 * 4, 120);
    const auto start = Clock::now();
    for (int i = 0; i < 30; ++i) {
        precise::SleepUntil(start + std::chrono::milliseconds(66 * (i/2) + 17 * (i%2)));
        sink.Push(rgba.data(), 320, 240, 0, i+1);
    }
    const bool delivered = Wait(sink, 30);
    sink.Stop();
    const auto stats = sink.Stats(true);
    const bool ok = delivered && stats.fresh == 30 && !stats.repeated && stats.queueP95Ms < 8.34;
    printf("[sender] %s 17/49ms cadence fresh=%llu repeats=%llu\n",
           ok ? "PASS" : "FAIL", stats.fresh, stats.repeated);
    return ok;
}

// Identical pixels and sequence throughout: only the worker's fresh vs repeat
// decision matters. A single stall should land in P99 but not P95 at 20 gaps.
static bool FreshCadence() {
    Receiver receiver(8, 8);
    SoftcamSink sink(Receiver::Send, &receiver);
    std::string error;
    if (!sink.Start(8, 8, 30, error)) return false;
    const uint8_t rgba[8 * 8 * 4] = {};
    sink.Push(rgba, 8, 8, 0, 42);
    if (!Wait(sink, 42, 3)) return false;
    const auto idle = sink.Stats(true);
    bool ok = idle.fresh == 1 && !idle.longFreshGaps && idle.freshGapP95Ms < 0 &&
        idle.freshGapP99Ms < 0 && idle.freshAgeMs > 100 && idle.maxFreshGapMs == idle.freshAgeMs &&
        idle.repeatStreak == idle.repeated && idle.maxRepeatStreak == idle.repeatStreak;

    sink.Push(rgba, 8, 8, 0, 42, true);
    if (!Wait(sink, 42, 0, 2)) return false;
    const auto bg = sink.Stats(true);
    ok &= bg.backgroundFresh == 1 && bg.longFreshGaps == 1 && bg.freshGapP95Ms >= idle.freshAgeMs &&
          bg.freshGapP99Ms == bg.freshGapP95Ms && bg.pictureAgeMs >= idle.pictureAgeMs &&
          bg.pictureAgeMs > bg.freshAgeMs && !bg.repeatStreak && bg.maxRepeatStreak >= idle.repeated;
    for (uint64_t n = 3; n <= 21; ++n) {
        sink.Push(rgba, 8, 8, 0, 42);
        if (!Wait(sink, 42, 0, n)) return false;
    }
    sink.Stop();
    const auto s = sink.Stats(true);
    ok &= s.fresh == 21 && s.backgroundFresh == 1 && s.longFreshGaps == 1 &&
          s.pictureAgeMs == s.freshAgeMs && s.freshAgeMs == sink.Stats().freshAgeMs &&
          s.freshGapP95Ms >= 0 && s.freshGapP95Ms < s.freshGapP99Ms &&
          s.freshGapP99Ms == bg.freshGapP99Ms && s.maxFreshGapMs == s.freshGapP99Ms;
    if (!sink.Start(8, 8, 30, error)) return false;
    const auto reset = sink.Stats(true);
    sink.Stop();
    ok &= !reset.fresh && !reset.backgroundFresh && !reset.longFreshGaps && !reset.maxFreshGapMs &&
          !reset.maxRepeatStreak && !reset.repeatStreak && reset.freshGapP95Ms < 0 && reset.freshGapP99Ms < 0;
    printf("[sender] %s fresh cadence idle=%.1fms streak=%llu background=%llu "
           "p95/p99=%.2f/%.2fms long=%llu\n", ok ? "PASS" : "FAIL", idle.freshAgeMs,
           s.maxRepeatStreak, s.backgroundFresh, s.freshGapP95Ms, s.freshGapP99Ms, s.longFreshGaps);
    return ok;
}

static bool Burst() {
    Receiver receiver(320, 240);
    receiver.block = true;
    SoftcamSink sink(Receiver::Send, &receiver);
    std::string error;
    if (!sink.Start(320, 240, 30, error)) return false;
    precise::SleepMs(50);
    const auto startup = sink.Stats(true);
    bool ok = !startup.sent && startup.freshAgeMs >= 40 && startup.freshAgeMs == startup.pictureAgeMs &&
              !startup.maxFreshGapMs && startup.freshGapP95Ms < 0 && startup.freshGapP99Ms < 0;
    std::vector<uint8_t> rgba(320 * 240 * 4, 11);
    sink.Push(rgba.data(), 320, 240, 0, 101);
    {
        std::unique_lock<std::mutex> guard(receiver.mutex);
        ok &= receiver.cv.wait_for(guard, std::chrono::seconds(1), [&]{ return receiver.entered; });
    }
    for (int i = 1; i <= 15; ++i) {
        std::fill(rgba.begin(), rgba.end(), uint8_t(i));
        sink.Push(rgba.data(), 320, 240, 0, 101 + i, true);
    }
    const auto blocked = sink.Stats();
    ok &= blocked.dropped == 14 && !blocked.backgroundFresh && !blocked.fresh &&
          blocked.freshAgeMs >= startup.freshAgeMs;
    {
        std::lock_guard<std::mutex> guard(receiver.mutex);
        receiver.block = false;
        receiver.cv.notify_one();
    }
    ok &= Wait(sink, 116, 3);
    const auto idle = sink.Stats(true);
    ok &= idle.fresh == 2 && idle.backgroundFresh == 1 && idle.repeated >= 3 && idle.dropped == 14 &&
          idle.captureP50Ms < 0 && idle.queueP95Ms >= 0 && idle.maxGapMs >= 38 &&
          idle.maxGapMs < 250;
    // Change geometry during the same stream; check BGR packing and letterbox.
    const uint8_t pixel[] = {9, 21, 37, 255};
    sink.Push(pixel, 1, 1, GetTickCount64(), 117);
    ok &= Wait(sink, 117);
    sink.Stop();
    const auto s = sink.Stats(true);
    ok &= !receiver.timedOut && receiver.corner == 0 && receiver.b == 37 &&
          receiver.g == 21 && receiver.r == 9 && s.fresh == 3 && s.captureP50Ms >= 0 &&
          s.sent == receiver.calls && s.fresh + s.repeated == s.sent;
    printf("[sender] %s blocked burst -> idle -> resize/recover lastSeq=%llu fresh=%llu "
           "repeat=%llu overwritten=%llu maxGap=%.2fms\n", ok ? "PASS" : "FAIL", s.lastSeq,
           s.fresh, s.repeated, s.dropped, s.maxGapMs);
    return ok;
}

static bool Restart() {
    Receiver receiver(8, 8);
    SoftcamSink sink(Receiver::Send, &receiver);
    std::string error;
    if (sink.Start(0, 8, 30, error) || sink.Start(7, 8, 30, error)) return false;
    std::vector<uint8_t> rgba(8 * 8 * 4, 31);
    bool ok = true;
    for (int i = 0; i < 12; ++i) {
        if (!sink.Start(8, 8, 1, error)) return false;
        ok &= !sink.Stats().sent && !sink.Stats().pushed && !sink.IsConnected();
        sink.Push(nullptr, 8, 8);
        sink.Push(rgba.data(), 8, 8);
        ok &= Wait(sink, 1);
        const auto begin = Clock::now();
        sink.Stop();
        ok &= Clock::now() - begin < std::chrono::milliseconds(500);
        sink.Stop();
        sink.Push(rgba.data(), 8, 8);
        ok &= !sink.Running() && sink.Stats().pushed == 1 && sink.Stats().sent == 1;
    }
    printf("[sender] %s invalid args, idle stop, reset and restart x12\n", ok ? "PASS" : "FAIL");
    return ok;
}
}  // namespace sender_probe

static int RunSenderProbe() {
    const int seconds = sender_probe::Setting("SOFTCAM_PROBE_SECONDS", 2, 60);
    const int runs = sender_probe::Setting("SOFTCAM_PROBE_RUNS", 1, 10);
    if (!seconds || !runs) {
        printf("[sender] FAIL expected SOFTCAM_PROBE_SECONDS=1..60 and SOFTCAM_PROBE_RUNS=1..10\n");
        return 2;
    }
    printf("[sender] mock transport only, %d x %ds each; no Softcam/DShow/teacher receiver\n", runs, seconds);
    bool ok = sender_probe::Restart();
    ok &= sender_probe::FreshCadence();
    ok &= sender_probe::Burst();
    ok &= sender_probe::UnevenCadence();
    ok &= sender_probe::Pixels();
    ok &= sender_probe::Benchmark(1280, 720, 1920, 1080);
    ok &= sender_probe::Benchmark(1920, 1080, 1280, 720);
    ok &= sender_probe::Benchmark(853, 479, 1280, 720);
    for (int i = 0; i < runs; ++i) {
        for (int fps : {15, 30, 60})
            ok &= sender_probe::Stable(fps, seconds, 1280, 720, 1280, 720, false);
        ok &= sender_probe::Stable(30, seconds, 640, 480, 1280, 720, true);
        ok &= sender_probe::Stable(30, seconds, 1280, 720, 1920, 1080, false);
        ok &= sender_probe::Stable(30, seconds, 1920, 1080, 1280, 720, false);
    }
    printf("[sender] %s (mock only)\n", ok ? "PASS" : "FAIL");
    return ok ? 0 : 1;
}

#ifdef SENDER_PROBE_STANDALONE
void Logf(const char*, ...) {}
int main() { return RunSenderProbe(); }
#endif
#endif  // SENDER_PROBE_LOOPBACK
