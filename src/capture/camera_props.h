// ------------------------------------------------------------------
// camera_props.h - hardware camera control (ProcAmp + CameraControl)
//
// Wraps the three interfaces a UVC device exposes through Media Foundation:
//   IAMVideoProcAmp   : brightness/contrast/hue/saturation/sharpness/gamma/
//                       white balance/backlight compensation/gain
//   IAMCameraControl  : pan/tilt/roll/zoom/exposure/iris/focus
//   IKsControl        : power line frequency (anti-flicker) and
//                       low-light compensation, which have no IAM equivalent
//
// Lifecycle: Attach() right after the IMFMediaSource is activated, Detach()
// BEFORE the media source is released, otherwise the camera stays locked.
// Every device call is serialised by an internal mutex and throttled so a
// slider drag cannot flood a slow UVC driver.
// ------------------------------------------------------------------
#pragma once

#include <string>

struct IUnknown;

enum class CamProp : int {
    // IAMVideoProcAmp
    Brightness = 0,
    Contrast,
    Hue,
    Saturation,
    Sharpness,
    Gamma,
    WhiteBalance,
    BacklightComp,
    Gain,
    // IKsControl (PROPSETID_VIDCAP_VIDEOPROCAMP)
    PowerlineFreq,
    // IAMCameraControl
    Exposure,
    Zoom,
    Focus,
    Iris,
    Pan,
    Tilt,
    Roll,
    // IKsControl (PROPSETID_VIDCAP_CAMERACONTROL)
    LowLight,
    Count
};

struct CameraPropInfo {
    bool supported = false;
    bool writable = false;
    bool canAuto = false;
    bool autoMode = false;
    long minValue = 0;
    long maxValue = 0;
    long step = 1;
    long defaultValue = 0;
    long currentValue = 0;
    // Mechanical controls (pan/tilt/roll/zoom/focus/iris) are often stubs in
    // UVC drivers: writes succeed and read back, but the picture never moves.
    // Those start as "unverified" and only become usable after a frame-diff
    // probe confirms them (cached per device by the caller).
    bool mechanical = false;
    bool effective = true;
    std::string source;  // "iam-procamp" | "iam-camctrl" | "ks" | "-"
    std::string reason;  // why unsupported
};

class CameraProps {
public:
    CameraProps();
    ~CameraProps();

    CameraProps(const CameraProps&) = delete;
    CameraProps& operator=(const CameraProps&) = delete;

    // Probe all 18 properties on an already activated object: an
    // IMFMediaSource (Media Foundation) or the capture IBaseFilter
    // (DirectShow). Returns true if at least one control interface was found.
    // Some drivers expose the interfaces on the capture filter, some on its
    // output pin, so both objects are tried for every interface.
    bool Attach(IUnknown* source, IUnknown* secondary = nullptr);
    void Detach();
    bool Attached() const;

    const CameraPropInfo& Info(CamProp p) const;

    // Read the live value from the device, updating the cached info.
    bool ReadValue(CamProp p, long& value, bool& autoMode);

    // Write + read back. Throttled to one device write per 50 ms per property;
    // repeated identical values are skipped entirely.
    bool SetValue(CamProp p, long value, bool autoMode);

    // Restore the driver default in manual mode.
    bool ResetToDefault(CamProp p);
    int ResetAll();

    int SupportedCount() const;
    int WritableCount() const;

    std::string DumpText(const std::string& deviceName) const;

    // Mark a control as confirmed-dead (or re-confirmed) after a picture test.
    void SetEffective(CamProp p, bool effective);

    static const char* Key(CamProp p);      // stable key for config.json
    static const char* LabelZh(CamProp p);  // UI label

private:
    struct Impl;
    Impl* impl_ = nullptr;
};