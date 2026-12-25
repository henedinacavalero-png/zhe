// ------------------------------------------------------------------
// dshow_capture.h - DirectShow capture backend.
//
// Why this exists: Media Foundation's SourceReader delivers frames from this
// UVC camera in ~500 ms batches (measured: 15 frames per burst while the media
// timestamps are 33 ms apart), which forces either 0.5 s of buffering or a
// stuttering picture. The same camera through DirectShow arrives every
// 30-32 ms. Since the project already ships a DirectShow virtual camera, using
// DirectShow for capture keeps one API family and gives real-time latency.
// ------------------------------------------------------------------
#pragma once

#include <memory>
#include <string>
#include <vector>

#include "capture/icapture_source.h"

// Diagnostic: minimal graph, no wrappers. Returns 0 on success.
int DShowRawProbe(int deviceIndex, int seconds);

class DShowCapture : public ICaptureSource {
public:
    DShowCapture();
    ~DShowCapture() override;

    bool Start(int deviceIndex, int reqWidth, int reqHeight, int reqFps,
               FrameCallback callback) override;
    bool Start(int deviceIndex, const CaptureConfig& cfg, FrameCallback callback) override;
    bool WaitReady(int timeoutMs) override;
    void Stop() override;

    int Width() const override;
    int Height() const override;
    const std::string& DeviceName() const override;
    const std::string& LastError() const override;
    bool IsStreaming() const override;
    CameraProps* Props() override;
    const AppliedCapture& Applied() const override;
    int EnumerateFormats(std::vector<NativeFormat>& out) const override;

    static int EnumerateDevices(std::vector<std::string>& names, std::vector<std::string>* paths = nullptr);
    static int EnumerateFormatsForDevice(int deviceIndex, std::vector<NativeFormat>& out);
    static CaptureConfig Recommend(const std::vector<NativeFormat>& formats);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
