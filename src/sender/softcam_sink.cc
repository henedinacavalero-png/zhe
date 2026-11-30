// ------------------------------------------------------------------
// softcam_sink.cc
// ------------------------------------------------------------------
#include "sender/softcam_sink.h"

#include <softcam/softcam.h>

#include "log.h"
#include "precise_sleep.h"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace {

// RGBA (4 B/px) -> packed BGR (3 B/px). Written with 32-bit stores so the
// inner loop is one load + one store per pixel group instead of six byte ops;
// at 1080p the naive version alone cost ~10 ms per frame.
void RgbaToBgr(const uint8_t* __restrict src, uint8_t* __restrict dst, int width, int height) {
    for (int y = 0; y < height; ++y) {
        const uint8_t* s = src + (size_t)y * width * 4;
        uint8_t* d = dst + (size_t)y * width * 3;
        int x = 0;
        for (; x + 4 <= width; x += 4) {
            const uint32_t p0 = *reinterpret_cast<const uint32_t*>(s + 0);
            const uint32_t p1 = *reinterpret_cast<const uint32_t*>(s + 4);
            const uint32_t p2 = *reinterpret_cast<const uint32_t*>(s + 8);
            const uint32_t p3 = *reinterpret_cast<const uint32_t*>(s + 12);
            // little-endian RGBA => byte0=R byte1=G byte2=B byte3=A
            const uint32_t q0 = ((p0 & 0x00FF0000u) >> 16) | (p0 & 0x0000FF00u) |
                                ((p0 & 0x000000FFu) << 16);
            const uint32_t q1 = ((p1 & 0x00FF0000u) >> 16) | (p1 & 0x0000FF00u) |
                                ((p1 & 0x000000FFu) << 16);
            const uint32_t q2 = ((p2 & 0x00FF0000u) >> 16) | (p2 & 0x0000FF00u) |
                                ((p2 & 0x000000FFu) << 16);
            const uint32_t q3 = ((p3 & 0x00FF0000u) >> 16) | (p3 & 0x0000FF00u) |
                                ((p3 & 0x000000FFu) << 16);
            // q0..q3 now hold 00BBGGRR; drop the empty high byte and pack 3+3+3+3.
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
    if (width != width_ || height != height_) return;

    std::lock_guard<std::mutex> lock(mutex_);
    if (hasNew_) ++stats_.dropped;  // previous frame never got sent

    // Engine output is tightly packed RGBA, so this is one linear copy: the
    // per-pixel work moved to ThreadMain (see SoftcamSink::ThreadMain).
    std::memcpy(slot_.data(), rgba, (size_t)width_ * height_ * 4);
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

    while (running_.load()) {
        bool fresh = false;
        {
            std::unique_lock<std::mutex> lock(mutex_);
            if (hasNew_) {
                sendRgba_.swap(slot_);  // both buffers stay full size: pointer swap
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
        RgbaToBgr(sendRgba_.data(), sendBuf_.data(), width_, height_);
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