// ------------------------------------------------------------------
// softcam_sink.cc
// ------------------------------------------------------------------
#include "sender/softcam_sink.h"

#include <softcam/softcam.h>

#include <chrono>
#include <cstring>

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

    slot_.assign((size_t)width_ * height_ * 3, 0);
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

    // RGBA top-down -> BGR packed top-down, channel swap only (no flip)
    uint8_t* dst = slot_.data();
    const size_t rowBytes = (size_t)width * 4;
    for (int y = 0; y < height; ++y) {
        const uint8_t* s = rgba + (size_t)y * rowBytes;
        for (int x = 0; x < width; ++x) {
            dst[0] = s[2];
            dst[1] = s[1];
            dst[2] = s[0];
            dst += 3;
            s += 4;
        }
    }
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

    while (running_.load()) {
        {
            std::unique_lock<std::mutex> lock(mutex_);
            if (hasNew_) {
                sendBuf_.swap(slot_);  // both buffers stay full size: pointer swap
                hasNew_ = false;
            }
        }

        const auto now = std::chrono::steady_clock::now();
        if (now < next) {
            std::this_thread::sleep_until(next);
        }
        next += std::chrono::milliseconds(intervalMs_);
        if (next < std::chrono::steady_clock::now()) {
            next = std::chrono::steady_clock::now();  // fell behind, resync
        }

        scSendFrame(camera_, sendBuf_.data());
        ++stats_.sent;
    }
}