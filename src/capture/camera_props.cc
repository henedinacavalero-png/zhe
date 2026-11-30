// ------------------------------------------------------------------
// camera_props.cc
// ------------------------------------------------------------------
#include "capture/camera_props.h"

#define NOMINMAX
#include <windows.h>
#include <dshow.h>
#include <ks.h>
#include <ksmedia.h>
#include <mfidl.h>

#include <chrono>
#include <cstdio>
#include <cstring>
#include <mutex>

namespace {

// Property sets (values copied from ksmedia.h so we do not depend on
// INITGUID ordering or on a specific import library).
const GUID kSetVideoProcAmp = {
    0xC6E13360, 0x30AC, 0x11d0, {0xa1, 0x8c, 0x00, 0xA0, 0xC9, 0x11, 0x89, 0x56}};
const GUID kSetCameraControl = {
    0xC6E13370, 0x30AC, 0x11d0, {0xa1, 0x8c, 0x00, 0xA0, 0xC9, 0x11, 0x89, 0x56}};

// {28F54685-06FD-11D2-B27A-00A0C9223196}
const GUID kIID_IKsControl = {
    0x28F54685, 0x06FD, 0x11D2, {0xB2, 0x7A, 0x00, 0xA0, 0xC9, 0x22, 0x31, 0x96}};

// IKsControl is missing from some SDK header configurations; declare the
// vtable exactly as documented.
struct IKsControlX : public IUnknown {
    virtual HRESULT STDMETHODCALLTYPE KsProperty(PKSPROPERTY p, ULONG pl, PVOID pd, ULONG dl,
                                                 PULONG br) = 0;
    virtual HRESULT STDMETHODCALLTYPE KsMethod(PKSMETHOD m, ULONG ml, PVOID md, ULONG dl,
                                               PULONG br) = 0;
    virtual HRESULT STDMETHODCALLTYPE KsEvent(PKSEVENT e, ULONG el, PVOID ed, ULONG dl,
                                              PULONG br) = 0;
};

constexpr int kCount = static_cast<int>(CamProp::Count);
constexpr int kThrottleMs = 50;

std::string HrHex(HRESULT hr) {
    char buf[32];
    sprintf_s(buf, "0x%08lX", static_cast<unsigned long>(hr));
    return buf;
}

long ClampToRange(long v, long lo, long hi, long step) {
    if (hi < lo) return v;
    if (v < lo) v = lo;
    if (v > hi) v = hi;
    if (step > 1) {
        v = lo + ((v - lo + step / 2) / step) * step;
        if (v > hi) v = hi;
    }
    return v;
}

int IamProcId(CamProp p) {
    switch (p) {
        case CamProp::Brightness: return VideoProcAmp_Brightness;
        case CamProp::Contrast: return VideoProcAmp_Contrast;
        case CamProp::Hue: return VideoProcAmp_Hue;
        case CamProp::Saturation: return VideoProcAmp_Saturation;
        case CamProp::Sharpness: return VideoProcAmp_Sharpness;
        case CamProp::Gamma: return VideoProcAmp_Gamma;
        case CamProp::WhiteBalance: return VideoProcAmp_WhiteBalance;
        case CamProp::BacklightComp: return VideoProcAmp_BacklightCompensation;
        case CamProp::Gain: return VideoProcAmp_Gain;
        default: return -1;
    }
}

int IamCamId(CamProp p) {
    switch (p) {
        case CamProp::Exposure: return CameraControl_Exposure;
        case CamProp::Zoom: return CameraControl_Zoom;
        case CamProp::Focus: return CameraControl_Focus;
        case CamProp::Iris: return CameraControl_Iris;
        case CamProp::Pan: return CameraControl_Pan;
        case CamProp::Tilt: return CameraControl_Tilt;
        case CamProp::Roll: return CameraControl_Roll;
        default: return -1;
    }
}

}  // namespace

struct CameraProps::Impl {
    IAMVideoProcAmp* procamp = nullptr;
    IAMCameraControl* camctl = nullptr;
    IKsControlX* ks = nullptr;

    CameraPropInfo info[kCount];
    long lastWriteValue[kCount] = {};
    bool lastWriteAuto[kCount] = {};
    int64_t lastWriteTick[kCount] = {};

    mutable std::mutex mtx;

    ~Impl() {
        if (procamp) procamp->Release();
        if (camctl) camctl->Release();
        if (ks) ks->Release();
    }
};

CameraProps::CameraProps() : impl_(new Impl()) {}

CameraProps::~CameraProps() {
    Detach();
    delete impl_;
    impl_ = nullptr;
}

bool CameraProps::Attached() const {
    return impl_ && (impl_->procamp || impl_->camctl || impl_->ks);
}

void CameraProps::Detach() {
    if (!impl_) return;
    std::lock_guard<std::mutex> lock(impl_->mtx);
    if (impl_->procamp) { impl_->procamp->Release(); impl_->procamp = nullptr; }
    if (impl_->camctl) { impl_->camctl->Release(); impl_->camctl = nullptr; }
    if (impl_->ks) { impl_->ks->Release(); impl_->ks = nullptr; }
}

// ------------------------------------------------------------------
// low level get / set
// ------------------------------------------------------------------

namespace {

bool IamGet(IAMVideoProcAmp* api, int id, long& value, bool& autoMode) {
    if (!api) return false;
    long v = 0, flags = 0;
    if (FAILED(api->Get(id, &v, &flags))) return false;
    value = v;
    autoMode = (flags & VideoProcAmp_Flags_Auto) != 0;
    return true;
}

bool IamSet(IAMVideoProcAmp* api, int id, long value, bool autoMode) {
    if (!api) return false;
    return SUCCEEDED(api->Set(id, value, autoMode ? VideoProcAmp_Flags_Auto : VideoProcAmp_Flags_Manual));
}

bool IamCamGet(IAMCameraControl* api, int id, long& value, bool& autoMode) {
    if (!api) return false;
    long v = 0, flags = 0;
    if (FAILED(api->Get(id, &v, &flags))) return false;
    value = v;
    autoMode = (flags & CameraControl_Flags_Auto) != 0;
    return true;
}

bool IamCamSet(IAMCameraControl* api, int id, long value, bool autoMode) {
    if (!api) return false;
    return SUCCEEDED(api->Set(id, value, autoMode ? CameraControl_Flags_Auto : CameraControl_Flags_Manual));
}

bool KsVideoProcGet(IKsControlX* ks, int id, long& value, bool& autoMode) {
    if (!ks) return false;
    KSPROPERTY_VIDEOPROCAMP_S d = {};
    d.Property.Set = kSetVideoProcAmp;
    d.Property.Id = id;
    d.Property.Flags = KSPROPERTY_TYPE_GET;
    ULONG returned = 0;
    HRESULT hr = ks->KsProperty(&d.Property, sizeof(d), &d, sizeof(d), &returned);
    if (FAILED(hr)) return false;
    value = d.Value;
    autoMode = (d.Flags & KSPROPERTY_VIDEOPROCAMP_FLAGS_AUTO) != 0;
    return true;
}

bool KsVideoProcSet(IKsControlX* ks, int id, long value, bool autoMode) {
    if (!ks) return false;
    KSPROPERTY_VIDEOPROCAMP_S d = {};
    d.Property.Set = kSetVideoProcAmp;
    d.Property.Id = id;
    d.Property.Flags = KSPROPERTY_TYPE_SET;
    d.Value = value;
    d.Flags = autoMode ? KSPROPERTY_VIDEOPROCAMP_FLAGS_AUTO : KSPROPERTY_VIDEOPROCAMP_FLAGS_MANUAL;
    ULONG returned = 0;
    return SUCCEEDED(ks->KsProperty(&d.Property, sizeof(d), &d, sizeof(d), &returned));
}

bool KsCamCtrlGet(IKsControlX* ks, int id, long& value, bool& autoMode) {
    if (!ks) return false;
    KSPROPERTY_CAMERACONTROL_S d = {};
    d.Property.Set = kSetCameraControl;
    d.Property.Id = id;
    d.Property.Flags = KSPROPERTY_TYPE_GET;
    ULONG returned = 0;
    HRESULT hr = ks->KsProperty(&d.Property, sizeof(d), &d, sizeof(d), &returned);
    if (FAILED(hr)) return false;
    value = d.Value;
    autoMode = (d.Flags & KSPROPERTY_CAMERACONTROL_FLAGS_AUTO) != 0;
    return true;
}

bool KsCamCtrlSet(IKsControlX* ks, int id, long value, bool autoMode) {
    if (!ks) return false;
    KSPROPERTY_CAMERACONTROL_S d = {};
    d.Property.Set = kSetCameraControl;
    d.Property.Id = id;
    d.Property.Flags = KSPROPERTY_TYPE_SET;
    d.Value = value;
    d.Flags = autoMode ? KSPROPERTY_CAMERACONTROL_FLAGS_AUTO : KSPROPERTY_CAMERACONTROL_FLAGS_MANUAL;
    ULONG returned = 0;
    return SUCCEEDED(ks->KsProperty(&d.Property, sizeof(d), &d, sizeof(d), &returned));
}

}  // namespace

// ------------------------------------------------------------------
// probe
// ------------------------------------------------------------------

bool CameraProps::Attach(IUnknown* source, IUnknown* secondary) {
    if (!source || !impl_) return false;

    Detach();

    std::lock_guard<std::mutex> lock(impl_->mtx);

    auto tryBoth = [&](REFIID iid, void** out) {
        *out = nullptr;
        if (source && SUCCEEDED(source->QueryInterface(iid, out)) && *out) return;
        *out = nullptr;
        if (secondary && SUCCEEDED(secondary->QueryInterface(iid, out)) && *out) return;
        *out = nullptr;
    };
    tryBoth(IID_IAMVideoProcAmp, (void**)&impl_->procamp);
    tryBoth(IID_IAMCameraControl, (void**)&impl_->camctl);
    tryBoth(kIID_IKsControl, (void**)&impl_->ks);

    for (int i = 0; i < kCount; ++i) impl_->info[i] = CameraPropInfo();

    for (int i = 0; i < kCount; ++i) {
        const CamProp p = static_cast<CamProp>(i);
        CameraPropInfo& info = impl_->info[i];

        const int procId = IamProcId(p);
        const int camId = IamCamId(p);

        if (procId >= 0) {
            if (!impl_->procamp) {
                info.reason = "IAMVideoProcAmp unavailable";
                continue;
            }
            long mn = 0, mx = 0, st = 1, df = 0, caps = 0;
            HRESULT hr = impl_->procamp->GetRange(procId, &mn, &mx, &st, &df, &caps);
            if (FAILED(hr)) {
                info.reason = "GetRange " + HrHex(hr);
                continue;
            }
            info.supported = true;
            info.source = "iam-procamp";
            info.minValue = mn;
            info.maxValue = mx;
            info.step = (st > 0) ? st : 1;
            info.defaultValue = df;
            info.canAuto = (caps & VideoProcAmp_Flags_Auto) != 0;
            info.writable = (caps & VideoProcAmp_Flags_Manual) != 0;

            long v = 0;
            bool autoMode = false;
            if (IamGet(impl_->procamp, procId, v, autoMode)) {
                info.currentValue = v;
                info.autoMode = autoMode;
            }
            continue;
        }

        if (camId >= 0) {
            if (!impl_->camctl) {
                info.reason = "IAMCameraControl unavailable";
                continue;
            }
            long mn = 0, mx = 0, st = 1, df = 0, caps = 0;
            HRESULT hr = impl_->camctl->GetRange(camId, &mn, &mx, &st, &df, &caps);
            if (FAILED(hr)) {
                info.reason = "GetRange " + HrHex(hr);
                continue;
            }
            info.supported = true;
            info.source = "iam-camctrl";
            info.minValue = mn;
            info.maxValue = mx;
            info.step = (st > 0) ? st : 1;
            info.defaultValue = df;
            info.canAuto = (caps & CameraControl_Flags_Auto) != 0;
            info.writable = (caps & CameraControl_Flags_Manual) != 0;
            info.mechanical = (p == CamProp::Zoom || p == CamProp::Focus ||
                               p == CamProp::Iris || p == CamProp::Pan ||
                               p == CamProp::Tilt || p == CamProp::Roll);
            // Exposure lives in the same interface but is a genuine capture
            // parameter (it changes the picture), so it is trusted immediately;
            // the mechanical ones stay unverified until a picture test passes.
            info.effective = !info.mechanical;

            long v = 0;
            bool autoMode = false;
            if (IamCamGet(impl_->camctl, camId, v, autoMode)) {
                info.currentValue = v;
                info.autoMode = autoMode;
            }
            continue;
        }

        // KS-only extras
        if (!impl_->ks) {
            info.reason = "IKsControl unavailable";
            continue;
        }

        long v = 0;
        bool autoMode = false;
        if (p == CamProp::PowerlineFreq) {
            if (!KsVideoProcGet(impl_->ks, KSPROPERTY_VIDEOPROCAMP_POWERLINE_FREQUENCY, v, autoMode)) {
                info.reason = "driver has no powerline frequency node";
                continue;
            }
            info.supported = true;
            info.writable = true;
            info.source = "ks";
            info.minValue = 0;
            info.maxValue = 2;
            info.step = 1;
            info.defaultValue = 0;
            info.currentValue = v;
            info.autoMode = false;
            continue;
        }

        if (p == CamProp::LowLight) {
            if (!KsCamCtrlGet(impl_->ks, KSPROPERTY_CAMERACONTROL_AUTO_EXPOSURE_PRIORITY, v, autoMode)) {
                info.reason = "driver has no low-light node";
                continue;
            }
            info.supported = true;
            info.writable = true;
            info.source = "ks";
            info.minValue = 0;
            info.maxValue = 1;
            info.step = 1;
            info.defaultValue = 0;
            info.currentValue = (v != 0) ? 1 : 0;
            info.autoMode = false;
            continue;
        }
    }

    return Attached();
}

// ------------------------------------------------------------------
// read / write
// ------------------------------------------------------------------

void CameraProps::SetEffective(CamProp p, bool effective) {
    const int i = static_cast<int>(p);
    if (!impl_ || i < 0 || i >= kCount) return;
    std::lock_guard<std::mutex> lock(impl_->mtx);
    impl_->info[i].effective = effective;
}

const CameraPropInfo& CameraProps::Info(CamProp p) const {
    static const CameraPropInfo empty;
    const int i = static_cast<int>(p);
    if (!impl_ || i < 0 || i >= kCount) return empty;
    return impl_->info[i];
}

bool CameraProps::ReadValue(CamProp p, long& value, bool& autoMode) {
    if (!impl_) return false;
    const int i = static_cast<int>(p);
    if (i < 0 || i >= kCount) return false;

    std::lock_guard<std::mutex> lock(impl_->mtx);
    CameraPropInfo& info = impl_->info[i];
    if (!info.supported) return false;

    long v = 0;
    bool autoFlag = false;
    bool ok = false;

    const int procId = IamProcId(p);
    const int camId = IamCamId(p);
    if (procId >= 0) {
        ok = IamGet(impl_->procamp, procId, v, autoFlag);
    } else if (camId >= 0) {
        ok = IamCamGet(impl_->camctl, camId, v, autoFlag);
    } else if (p == CamProp::PowerlineFreq) {
        ok = KsVideoProcGet(impl_->ks, KSPROPERTY_VIDEOPROCAMP_POWERLINE_FREQUENCY, v, autoFlag);
        autoFlag = false;
    } else if (p == CamProp::LowLight) {
        ok = KsCamCtrlGet(impl_->ks, KSPROPERTY_CAMERACONTROL_AUTO_EXPOSURE_PRIORITY, v, autoFlag);
        v = (v != 0) ? 1 : 0;
        autoFlag = false;
    }

    if (!ok) return false;
    info.currentValue = v;
    info.autoMode = autoFlag;
    value = v;
    autoMode = autoFlag;
    return true;
}

bool CameraProps::SetValue(CamProp p, long value, bool autoMode) {
    if (!impl_) return false;
    const int i = static_cast<int>(p);
    if (i < 0 || i >= kCount) return false;

    std::lock_guard<std::mutex> lock(impl_->mtx);
    CameraPropInfo& info = impl_->info[i];
    if (!info.supported || !info.writable) return false;

    const long clamped = ClampToRange(value, info.minValue, info.maxValue, info.step);
    if (clamped == info.currentValue && autoMode == info.autoMode) return true;  // nothing to do

    const auto now = std::chrono::duration_cast<std::chrono::milliseconds>(
                         std::chrono::steady_clock::now().time_since_epoch())
                         .count();
    if (now - impl_->lastWriteTick[i] < kThrottleMs) {
        // Dropped on purpose: the UI re-sends while dragging, so the final
        // value always lands within one throttle window.
        return true;
    }
    impl_->lastWriteTick[i] = now;
    impl_->lastWriteValue[i] = clamped;
    impl_->lastWriteAuto[i] = autoMode;

    bool ok = false;
    const int procId = IamProcId(p);
    const int camId = IamCamId(p);
    if (procId >= 0) {
        ok = IamSet(impl_->procamp, procId, clamped, autoMode);
    } else if (camId >= 0) {
        ok = IamCamSet(impl_->camctl, camId, clamped, autoMode);
    } else if (p == CamProp::PowerlineFreq) {
        ok = KsVideoProcSet(impl_->ks, KSPROPERTY_VIDEOPROCAMP_POWERLINE_FREQUENCY, clamped, false);
    } else if (p == CamProp::LowLight) {
        ok = KsCamCtrlSet(impl_->ks, KSPROPERTY_CAMERACONTROL_AUTO_EXPOSURE_PRIORITY,
                          (clamped != 0) ? 1 : 0, false);
    }
    if (!ok) return false;

    // Always trust the device, not the request: UVC drivers may rewrite the
    // auto flag or snap the value to a different step.
    long readBack = 0;
    bool autoBack = false;
    bool readOk = false;
    if (procId >= 0) {
        readOk = IamGet(impl_->procamp, procId, readBack, autoBack);
    } else if (camId >= 0) {
        readOk = IamCamGet(impl_->camctl, camId, readBack, autoBack);
    } else if (p == CamProp::PowerlineFreq) {
        readOk = KsVideoProcGet(impl_->ks, KSPROPERTY_VIDEOPROCAMP_POWERLINE_FREQUENCY, readBack, autoBack);
    } else if (p == CamProp::LowLight) {
        readOk = KsCamCtrlGet(impl_->ks, KSPROPERTY_CAMERACONTROL_AUTO_EXPOSURE_PRIORITY, readBack, autoBack);
    }
    if (readOk) {
        info.currentValue = readBack;
        info.autoMode = autoBack;
    } else {
        info.currentValue = clamped;
        info.autoMode = autoMode;
    }
    return true;
}

bool CameraProps::ResetToDefault(CamProp p) {
    if (!impl_) return false;
    const int i = static_cast<int>(p);
    if (i < 0 || i >= kCount) return false;
    if (!impl_->info[i].supported || !impl_->info[i].writable) return false;
    return SetValue(p, impl_->info[i].defaultValue, false);
}

int CameraProps::ResetAll() {
    int ok = 0;
    for (int i = 0; i < kCount; ++i) {
        const CamProp p = static_cast<CamProp>(i);
        if (ResetToDefault(p)) ++ok;
    }
    return ok;
}

int CameraProps::SupportedCount() const {
    if (!impl_) return 0;
    int n = 0;
    for (int i = 0; i < kCount; ++i) {
        if (impl_->info[i].supported) ++n;
    }
    return n;
}

int CameraProps::WritableCount() const {
    if (!impl_) return 0;
    int n = 0;
    for (int i = 0; i < kCount; ++i) {
        if (impl_->info[i].supported && impl_->info[i].writable) ++n;
    }
    return n;
}

// ------------------------------------------------------------------
// names / dump
// ------------------------------------------------------------------

const char* CameraProps::Key(CamProp p) {
    switch (p) {
        case CamProp::Brightness: return "brightness";
        case CamProp::Contrast: return "contrast";
        case CamProp::Hue: return "hue";
        case CamProp::Saturation: return "saturation";
        case CamProp::Sharpness: return "sharpness_hw";
        case CamProp::Gamma: return "gamma";
        case CamProp::WhiteBalance: return "white_balance";
        case CamProp::BacklightComp: return "backlight_comp";
        case CamProp::Gain: return "gain";
        case CamProp::PowerlineFreq: return "powerline_freq";
        case CamProp::Exposure: return "exposure";
        case CamProp::Zoom: return "zoom";
        case CamProp::Focus: return "focus";
        case CamProp::Iris: return "iris";
        case CamProp::Pan: return "pan";
        case CamProp::Tilt: return "tilt";
        case CamProp::Roll: return "roll";
        case CamProp::LowLight: return "lowlight_comp";
        default: return "?";
    }
}

const char* CameraProps::LabelZh(CamProp p) {
    switch (p) {
        case CamProp::Brightness: return "亮度";
        case CamProp::Contrast: return "对比度";
        case CamProp::Hue: return "色调";
        case CamProp::Saturation: return "饱和度";
        case CamProp::Sharpness: return "清晰度";
        case CamProp::Gamma: return "伽马";
        case CamProp::WhiteBalance: return "白平衡";
        case CamProp::BacklightComp: return "逆光对比";
        case CamProp::Gain: return "增益";
        case CamProp::PowerlineFreq: return "防闪烁";
        case CamProp::Exposure: return "曝光";
        case CamProp::Zoom: return "缩放";
        case CamProp::Focus: return "焦点";
        case CamProp::Iris: return "光圈";
        case CamProp::Pan: return "全景";
        case CamProp::Tilt: return "倾斜";
        case CamProp::Roll: return "滚动";
        case CamProp::LowLight: return "低亮度补偿";
        default: return "?";
    }
}

std::string CameraProps::DumpText(const std::string& deviceName) const {
    if (!impl_) return "[props] not attached\n";

    std::lock_guard<std::mutex> lock(impl_->mtx);

    char line[512];
    std::string out;
    out += "[cam] " + deviceName + "\n";

    sprintf_s(line, sizeof(line), "[iface] IAMVideoProcAmp=%s IAMCameraControl=%s IKsControl=%s\n",
              impl_->procamp ? "yes" : "no", impl_->camctl ? "yes" : "no", impl_->ks ? "yes" : "no");
    out += line;

    for (int i = 0; i < kCount; ++i) {
        const CamProp p = static_cast<CamProp>(i);
        const CameraPropInfo& info = impl_->info[i];
        if (!info.supported) {
            sprintf_s(line, sizeof(line), "[prop] %-16s supported=no  reason=%s\n", Key(p),
                      info.reason.c_str());
            out += line;
            continue;
        }
        if (p == CamProp::PowerlineFreq) {
            sprintf_s(line, sizeof(line),
                      "[prop] %-16s supported=yes writable=%s choices={0=off,1=50Hz,2=60Hz} current=%ld (%s) [%s]\n",
                      Key(p), info.writable ? "yes" : "no", info.currentValue,
                      info.currentValue == 1 ? "50Hz" : (info.currentValue == 2 ? "60Hz" : "off"),
                      info.source.c_str());
        } else if (p == CamProp::LowLight) {
            sprintf_s(line, sizeof(line),
                      "[prop] %-16s supported=yes writable=%s range=[0,1] current=%ld [%s]\n", Key(p),
                      info.writable ? "yes" : "no", info.currentValue, info.source.c_str());
        } else {
            const char* eff = info.mechanical ? (info.effective ? "verified" : "unverified") : "n/a";
            sprintf_s(line, sizeof(line),
                      "[prop] %-16s supported=yes writable=%s auto=%s range=[%ld,%ld] step=%ld default=%ld current=%ld effect=%s [%s]\n",
                      Key(p), info.writable ? "yes" : "no",
                      info.canAuto ? (info.autoMode ? "on" : "off") : "n/a", info.minValue,
                      info.maxValue, info.step, info.defaultValue, info.currentValue, eff,
                      info.source.c_str());
        }
        out += line;
    }

    sprintf_s(line, sizeof(line), "[summary] supported=%d/%d writable=%d\n", SupportedCount(), kCount,
              WritableCount());
    out += line;
    return out;
}