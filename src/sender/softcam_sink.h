// ------------------------------------------------------------------
// softcam_sink.h - publish processed frames to the DirectShow Softcam
//
// A dedicated sender thread owns the camera handle; the render loop only
// drops the newest frame into a depth-1 slot, so a slow or absent consumer
// can never block rendering.
//
// Frame contract (verified against softcam source):
//   scSendFrame expects packed, TOP-DOWN, 3 bytes/pixel, BGR order,
//   exactly 3*width*height bytes (no row padding).
// ------------------------------------------------------------------
#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

struct SoftcamStats {
    uint64_t pushed = 0;    // frames handed to the slot
    uint64_t sent = 0;      // frames actually sent to softcam
    uint64_t dropped = 0;   // frames replaced before being sent
};

class SoftcamSink {
public:
    SoftcamSink() = default;
    ~SoftcamSink();

    bool Start(int width, int height, int targetFps, std::string& error);
    void Stop();

    // Queues a top-down RGBA frame. Input geometry can vary without restarting the stream.
    void Push(const uint8_t* rgba, int width, int height);

    bool IsConnected() const;
    const SoftcamStats& Stats() const { return stats_; }
    bool Running() const { return running_.load(); }
    int Width() const { return width_; }
    int Height() const { return height_; }

private:
    void ThreadMain();

    void* camera_ = nullptr;  // scCamera
    std::thread thread_;
    std::mutex mutex_;
    std::condition_variable cv_;

    std::vector<uint8_t> slot_;      // producer side, RGBA (written by Push)
    std::vector<uint8_t> sendRgba_;  // consumer side, RGBA (read by sender thread)
    std::vector<uint8_t> sendBuf_;   // BGR staging handed to scSendFrame
    int slotW_ = 0, slotH_ = 0;  // dimensions travel with the queued pixels
    bool hasNew_ = false;
    int width_ = 0;
    int height_ = 0;
    int intervalMs_ = 33;
    int targetFps_ = 30;

    std::atomic<bool> running_{false};
    SoftcamStats stats_;
};