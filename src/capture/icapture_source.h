// ------------------------------------------------------------------
// icapture_source.h - camera abstraction.
//
// V1 ships MfCapture (Media Foundation SourceReader). Keeping this
// interface means a DirectShow backend or a synthetic test pattern can be
// swapped in without touching the beauty or streaming code.
//
// 2B: capture is now described by CaptureConfig (resolution, fps, native
// format, colour space/range) instead of three loose integers, because the
// same camera can expose the same resolution over MJPEG and NV12 with very
// different bandwidth/latency, and the user has to be able to choose.
// ------------------------------------------------------------------
#pragma once

#include <functional>
#include <string>
#include <vector>

#include "capture/camera_props.h"
#include "capture/capture_recovery.h"
#include "frame.h"

// Native (compressed / packed) formats a UVC camera can deliver.
enum class CaptureFormat {
    Auto = 0,  // pick the best available (MJPEG first)
    Mjpeg,
    Nv12,
    Yuy2,
    Rgb32,
};

enum class ColorSpace {
    Auto = 0,
    BT601,
    BT709,
};

enum class ColorRange {
    Default = 0,
    Limited,  // 16-235
    Full,     // 0-255
};

const char* CaptureFormatKey(CaptureFormat f);      // "auto" / "mjpg" / "nv12" / "yuy2" / "rgb32"
const char* CaptureFormatLabel(CaptureFormat f);    // "自动（优先 MJPEG）" / "MJPEG" ...
CaptureFormat CaptureFormatFromKey(const std::string& key);

const char* ColorSpaceKey(ColorSpace c);            // "auto" / "601" / "709"
const char* ColorSpaceLabel(ColorSpace c);
ColorSpace ColorSpaceFromKey(const std::string& key);

const char* ColorRangeKey(ColorRange r);            // "default" / "limited" / "full"
const char* ColorRangeLabel(ColorRange r);
ColorRange ColorRangeFromKey(const std::string& key);

struct CaptureConfig {
    int width = 960;
    int height = 720;
    int fps = 30;
    CaptureFormat format = CaptureFormat::Auto;
    ColorSpace colorSpace = ColorSpace::Auto;
    ColorRange colorRange = ColorRange::Default;
    CaptureDevice expected;  // bound at selection; verify before activating the driver
};

// What one (width, height) pair of the device can deliver.
struct NativeFormat {
    int width = 0;
    int height = 0;
    std::vector<int> fps;                 // de-duplicated, ascending
    std::vector<CaptureFormat> formats;   // de-duplicated, MJPEG first
};

// Shared policy: 1080p30 (MJPEG first), else the biggest mode that still
// reaches 30 fps, else the biggest mode at its best frame rate.
CaptureConfig RecommendCaptureConfig(const std::vector<NativeFormat>& formats);

// What the reader actually negotiated (may differ from the request).
struct AppliedCapture {
    int width = 0;
    int height = 0;
    int fpsNum = 0;
    int fpsDen = 1;
    CaptureFormat format = CaptureFormat::Auto;
    bool fellBack = false;      // requested mode was not available
    std::string note;           // human readable, for logs / status line
};

class ICaptureSource {
public:
    using FrameCallback = std::function<void(Frame&)>;

    virtual ~ICaptureSource() = default;

    // Async open; on success the callback fires for every frame.
    virtual bool Start(int deviceIndex, int reqWidth, int reqHeight, int reqFps,
                       FrameCallback callback) = 0;

    // 2B: open with an explicit capture configuration. Backends that do not
    // care about the extra fields can keep using the overload above.
    virtual bool Start(int deviceIndex, const CaptureConfig& cfg, FrameCallback callback) {
        return Start(deviceIndex, cfg.width, cfg.height, cfg.fps, std::move(callback));
    }

    // Block until the device is open (or timeout). Returns false on failure.
    virtual bool WaitReady(int timeoutMs) = 0;

    virtual void Stop() = 0;

    virtual int Width() const = 0;
    virtual int Height() const = 0;
    virtual const std::string& DeviceName() const = 0;
    virtual const std::string& LastError() const = 0;
    virtual bool IsStreaming() const { return true; }
    // False while an asynchronous open/read/cleanup is still in flight.
    virtual bool Finished() const { return !IsStreaming(); }

    // Hardware property access; nullptr when the backend has none.
    virtual CameraProps* Props() { return nullptr; }

    // 2B: negotiated capture mode (empty/default when unknown).
    virtual const AppliedCapture& Applied() const {
        static const AppliedCapture kNone;
        return kNone;
    }

    // 2B: native capability enumeration. Returns the number of entries.
    virtual int EnumerateFormats(std::vector<NativeFormat>& out) const {
        (void)out;
        return 0;
    }
};
