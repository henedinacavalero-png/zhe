// ------------------------------------------------------------------
// mf_capture.h - Media Foundation SourceReader based camera capture
// ------------------------------------------------------------------
#pragma once

#include <atomic>
#include <condition_variable>
#include <mutex>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "capture/icapture_source.h"

struct IMFMediaType;
struct IMFSample;

struct IMFSourceReader;
struct IMFMediaSource;

class MfCapture : public ICaptureSource {
public:
    MfCapture() = default;
    ~MfCapture() override;

    bool Start(int deviceIndex, int reqWidth, int reqHeight, int reqFps,
               FrameCallback callback) override;
    bool Start(int deviceIndex, const CaptureConfig& cfg, FrameCallback callback) override;
    bool WaitReady(int timeoutMs) override;
    void Stop() override;

    int Width() const override { return width_.load(); }
    int Height() const override { return height_.load(); }
    const std::string& DeviceName() const override { return deviceName_; }
    const std::string& LastError() const override { return lastError_; }
    bool IsStreaming() const override { return streaming_.load(); }
    CameraProps* Props() override { return props_.get(); }

    // 2B: negotiated mode + native capability enumeration.
    const AppliedCapture& Applied() const override { return applied_; }
    int EnumerateFormats(std::vector<NativeFormat>& out) const override;

    // Friendly names of all video capture devices (UTF-8). Returns count.
    static int EnumerateDevices(std::vector<std::string>& names);

    // Opens the device, walks its native media types and merges duplicates.
    static int EnumerateFormatsForDevice(int deviceIndex, std::vector<NativeFormat>& out);
    // 1080p30 MJPEG first, then the best (resolution, fps) that still reaches 30.
    static CaptureConfig Recommend(const std::vector<NativeFormat>& formats);

private:
    struct OpenProfile {
        const char* name = "";
        bool hwTransforms = true;
        bool advancedVp = true;
        bool useNativeType = true;
        bool preferUncompressed = false;
        bool acceptDefaultSize = false;
        int overrideW = 0;
        int overrideH = 0;
    };

    void ThreadMain();
    bool OpenInternal(const OpenProfile& prof);
    void CloseInternal();
    void SetError(const std::string& msg);
    void RefreshCurrentFormat(IMFSourceReader* reader);
    bool DeliverSample(IMFSample* sample, long long timestamp);

    // Picks the native media type matching cfg (with a documented fallback
    // chain) and configures the reader for RGB32 output at that size.
    bool ApplyCaptureConfig(IMFSourceReader* reader, const CaptureConfig& cfg,
                            bool preferUncompressed, std::string& why);

    std::thread             thread_;
    std::atomic<bool>       running_{false};
    std::atomic<bool>       ready_{false};
    std::atomic<bool>       streaming_{false};
    std::atomic<bool>       openFailed_{false};
    std::atomic<int>        width_{0};
    std::atomic<int>        height_{0};

    int                     reqWidth_ = 1280;
    int                     reqHeight_ = 720;
    int                     reqFps_ = 30;
    int                     deviceIndex_ = 0;
    CaptureConfig           cfg_;
    AppliedCapture          applied_;
    FrameCallback           callback_;

    std::mutex              readyMutex_;
    std::condition_variable readyCv_;

    std::unique_ptr<CameraProps> props_;
    IMFSourceReader*        reader_ = nullptr;
    IMFMediaSource*         source_ = nullptr;
    int                     curStride_ = 0;

    std::string             deviceName_;
    std::string             lastError_;
    Frame                   reuseFrame_;  // recycled across frames (zero 8.3 MB/frame heap churn)
};