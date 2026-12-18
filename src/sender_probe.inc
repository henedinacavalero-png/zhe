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

static bool Wait(SoftcamSink& sink, uint64_t seq, uint64_t repeats = 0) {
    const auto end = Clock::now() + std::chrono::seconds(1);
    do {
        const auto s = sink.Stats();
        if (s.lastSeq == seq && s.repeated >= repeats) return true;
        precise::SleepMs(1);
    } while (Clock::now() < end);
    return false;
}

static bool Stable(int fps, int seconds, bool scale) {
    const int w = scale ? 640 : 1280, h = scale ? 480 : 720;
    Receiver receiver(1280, 720);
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
        s.queueP50Ms >= 0 && s.queueP50Ms <= s.queueP95Ms && s.captureP50Ms >= 0 &&
        s.sendP50Ms >= 0 && s.convertP50Ms >= 0 && freshFps >= fps * 0.9 && repeats <= 10 &&
        (fps != 30 || queueGoal) && receiver.corner == (scale ? 0 : 77);
    printf("[sender] %s mock %dx%d->1280x720 %dfps span=%.2fs pushed=%llu fresh=%llu "
           "fps=%.2f repeat=%llu(%.2f%%) overwritten=%llu maxGap=%.2fms "
           "p50/p95(ms) queue=%.3f/%.3f convert=%.3f/%.3f send=%.3f/%.3f "
           "capture=%.1f/%.1f quarterFrame=%s\n", ok ? "PASS" : "FAIL", w, h, fps, span,
           s.pushed, s.fresh, freshFps, s.repeated, repeats, s.dropped, s.maxGapMs,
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

static bool Burst() {
    Receiver receiver(320, 240);
    receiver.block = true;
    SoftcamSink sink(Receiver::Send, &receiver);
    std::string error;
    if (!sink.Start(320, 240, 30, error)) return false;
    precise::SleepMs(50);
    bool ok = sink.Stats().sent == 0;
    std::vector<uint8_t> rgba(320 * 240 * 4, 11);
    sink.Push(rgba.data(), 320, 240, 0, 101);
    {
        std::unique_lock<std::mutex> guard(receiver.mutex);
        ok &= receiver.cv.wait_for(guard, std::chrono::seconds(1), [&]{ return receiver.entered; });
    }
    for (int i = 1; i <= 15; ++i) {
        std::fill(rgba.begin(), rgba.end(), uint8_t(i));
        sink.Push(rgba.data(), 320, 240, 0, 101 + i);
    }
    ok &= sink.Stats().dropped == 14;
    {
        std::lock_guard<std::mutex> guard(receiver.mutex);
        receiver.block = false;
        receiver.cv.notify_one();
    }
    ok &= Wait(sink, 116, 3);
    const auto idle = sink.Stats(true);
    ok &= idle.fresh == 2 && idle.repeated >= 3 && idle.dropped == 14 &&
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
    ok &= sender_probe::Burst();
    ok &= sender_probe::UnevenCadence();
    for (int i = 0; i < runs; ++i) {
        for (int fps : {15, 30, 60}) ok &= sender_probe::Stable(fps, seconds, false);
        ok &= sender_probe::Stable(30, seconds, true);
    }
    printf("[sender] %s (mock only)\n", ok ? "PASS" : "FAIL");
    return ok ? 0 : 1;
}

#ifdef SENDER_PROBE_STANDALONE
void Logf(const char*, ...) {}
int main() { return RunSenderProbe(); }
#endif
#endif  // SENDER_PROBE_LOOPBACK
