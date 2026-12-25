// ------------------------------------------------------------------
// mf_capture.cc - Media Foundation SourceReader capture implementation.
//
// Requests RGB32 (BGRA, top-down) at the requested size/fps, so the beauty
// engine can consume the buffer without any colour-space conversion.
// ------------------------------------------------------------------
#include "capture/mf_capture.h"

#include <windows.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <mferror.h>
#include <shlwapi.h>

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <system_error>

#include "log.h"

namespace {

std::string WideToUtf8(const std::wstring& w) {
    if (w.empty()) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    std::string s(n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), s.data(), n, nullptr, nullptr);
    return s;
}

// At most one unresolved MF worker, even after an explicit remove/re-add.
std::atomic<bool> workerActive{false};

std::string DeviceAttribute(IMFActivate* device, REFGUID key) {
    WCHAR* text = nullptr;
    UINT32 len = 0;
    if (FAILED(device->GetAllocatedString(key, &text, &len))) return {};
    std::string out = text ? WideToUtf8(text) : std::string{};
    CoTaskMemFree(text);
    return out;
}

std::string HrToText(HRESULT hr) {
    char buf[64];
    sprintf_s(buf, "0x%08lX", static_cast<unsigned long>(hr));
    return buf;
}

}  // namespace

MfCapture::~MfCapture() {
    Stop();
}

void MfCapture::Session::SetError(const std::string& msg) {
    std::lock_guard<std::mutex> lock(readyMutex_);
    lastError_ = msg;
}

int MfCapture::EnumerateDevices(std::vector<std::string>& names, std::vector<std::string>* paths) {
    names.clear();
    if (paths) paths->clear();

    HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    bool needUninit = SUCCEEDED(hr);
    if (hr == RPC_E_CHANGED_MODE) needUninit = false;

    hr = MFStartup(MF_VERSION);
    if (FAILED(hr)) {
        if (needUninit) CoUninitialize();
        return 0;
    }

    IMFAttributes* attrs = nullptr;
    hr = MFCreateAttributes(&attrs, 1);
    if (SUCCEEDED(hr)) {
        attrs->SetGUID(MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE,
                       MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_GUID);

        IMFActivate** devices = nullptr;
        UINT32 count = 0;
        if (SUCCEEDED(MFEnumDeviceSources(attrs, &devices, &count))) {
            for (UINT32 i = 0; i < count; ++i) {
                auto name = DeviceAttribute(devices[i], MF_DEVSOURCE_ATTRIBUTE_FRIENDLY_NAME);
                names.push_back(name.empty() ? "<unnamed camera>" : name);
                if (paths) paths->push_back(DeviceAttribute(devices[i],
                    MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_SYMBOLIC_LINK));
                devices[i]->Release();
            }
            CoTaskMemFree(devices);
        }
        attrs->Release();
    }

    MFShutdown();
    if (needUninit) CoUninitialize();
    return static_cast<int>(names.size());
}

namespace {

CaptureFormat FormatFromSubtype(const GUID& sub) {
    if (sub == MFVideoFormat_MJPG) return CaptureFormat::Mjpeg;
    if (sub == MFVideoFormat_NV12) return CaptureFormat::Nv12;
    if (sub == MFVideoFormat_YUY2) return CaptureFormat::Yuy2;
    if (sub == MFVideoFormat_RGB32) return CaptureFormat::Rgb32;
    return CaptureFormat::Auto;
}

// Lower is better: MJPEG keeps USB 2.0 cameras alive at 1080p.
int FormatRank(CaptureFormat f) {
    switch (f) {
        case CaptureFormat::Mjpeg: return 0;
        case CaptureFormat::Nv12: return 1;
        case CaptureFormat::Yuy2: return 2;
        case CaptureFormat::Rgb32: return 3;
        default: return 4;
    }
}

// Alternate rank when MJPEG decoder MFT is broken/missing on the host PC.
int FormatRankRawFirst(CaptureFormat f) {
    switch (f) {
        case CaptureFormat::Nv12: return 0;
        case CaptureFormat::Yuy2: return 1;
        case CaptureFormat::Rgb32: return 2;
        case CaptureFormat::Mjpeg: return 3;
        default: return 4;
    }
}

struct NativeEntry {
    IMFMediaType* type = nullptr;
    int width = 0;
    int height = 0;
    int fps = 0;
    UINT32 fpsNum = 0;
    UINT32 fpsDen = 1;
    CaptureFormat format = CaptureFormat::Auto;
};

int ReadNativeEntries(IMFSourceReader* reader, std::vector<NativeEntry>& out) {
    const DWORD stream = (DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM;
    for (DWORD i = 0;; ++i) {
        IMFMediaType* t = nullptr;
        if (FAILED(reader->GetNativeMediaType(stream, i, &t)) || !t) break;
        NativeEntry e;
        e.type = t;
        GUID sub = GUID_NULL;
        t->GetGUID(MF_MT_SUBTYPE, &sub);
        e.format = FormatFromSubtype(sub);
        UINT32 w = 0, h = 0, num = 0, den = 1;
        MFGetAttributeSize(t, MF_MT_FRAME_SIZE, &w, &h);
        MFGetAttributeRatio(t, MF_MT_FRAME_RATE, &num, &den);
        e.width = (int)w;
        e.height = (int)h;
        e.fpsNum = num;
        e.fpsDen = den ? den : 1;
        e.fps = (den != 0) ? (int)(num / den) : 0;
        out.push_back(e);
    }
    return (int)out.size();
}

void ReleaseNativeEntries(std::vector<NativeEntry>& v) {
    for (NativeEntry& e : v) {
        if (e.type) e.type->Release();
    }
    v.clear();
}

}  // namespace

int MfCapture::EnumerateFormatsForDevice(int deviceIndex, std::vector<NativeFormat>& out) {
    out.clear();

    HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    bool needUninit = SUCCEEDED(hr);
    if (hr == RPC_E_CHANGED_MODE) needUninit = false;
    hr = MFStartup(MF_VERSION);
    if (FAILED(hr)) {
        if (needUninit) CoUninitialize();
        return 0;
    }

    IMFAttributes* attrs = nullptr;
    IMFActivate** devices = nullptr;
    UINT32 count = 0;
    IMFMediaSource* source = nullptr;
    IMFSourceReader* reader = nullptr;

    do {
        if (FAILED(MFCreateAttributes(&attrs, 1))) break;
        attrs->SetGUID(MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE,
                       MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_GUID);
        if (FAILED(MFEnumDeviceSources(attrs, &devices, &count)) || count == 0) break;
        if (deviceIndex < 0 || (UINT32)deviceIndex >= count) break;
        if (FAILED(devices[deviceIndex]->ActivateObject(IID_PPV_ARGS(&source)))) break;

        IMFAttributes* ra = nullptr;
        MFCreateAttributes(&ra, 2);
        ra->SetUINT32(MF_SOURCE_READER_ENABLE_ADVANCED_VIDEO_PROCESSING, TRUE);
        ra->SetUINT32(MF_READWRITE_ENABLE_HARDWARE_TRANSFORMS, TRUE);
        hr = MFCreateSourceReaderFromMediaSource(source, ra, &reader);
        ra->Release();
        if (FAILED(hr) || !reader) break;

        std::vector<NativeEntry> entries;
        ReadNativeEntries(reader, entries);

        // merge identical (width, height): union of fps and formats
        for (const NativeEntry& e : entries) {
            auto it = std::find_if(out.begin(), out.end(), [&](const NativeFormat& n) {
                return n.width == e.width && n.height == e.height;
            });
            if (it == out.end()) {
                NativeFormat n;
                n.width = e.width;
                n.height = e.height;
                if (e.fps > 0) n.fps.push_back(e.fps);
                if (e.format != CaptureFormat::Auto) n.formats.push_back(e.format);
                out.push_back(n);
            } else {
                if (e.fps > 0 && std::find(it->fps.begin(), it->fps.end(), e.fps) == it->fps.end())
                    it->fps.push_back(e.fps);
                if (e.format != CaptureFormat::Auto &&
                    std::find(it->formats.begin(), it->formats.end(), e.format) == it->formats.end())
                    it->formats.push_back(e.format);
            }
        }
        ReleaseNativeEntries(entries);

        for (NativeFormat& n : out) {
            std::sort(n.fps.begin(), n.fps.end());
            std::sort(n.formats.begin(), n.formats.end(),
                      [](CaptureFormat a, CaptureFormat b) { return FormatRank(a) < FormatRank(b); });
        }
        std::sort(out.begin(), out.end(), [](const NativeFormat& a, const NativeFormat& b) {
            if (a.width != b.width) return a.width > b.width;
            return a.height > b.height;
        });
    } while (false);

    if (reader) reader->Release();
    if (source) source->Release();
    if (devices) {
        for (UINT32 i = 0; i < count; ++i) devices[i]->Release();
        CoTaskMemFree(devices);
    }
    if (attrs) attrs->Release();
    MFShutdown();
    if (needUninit) CoUninitialize();
    return (int)out.size();
}

int MfCapture::EnumerateFormats(std::vector<NativeFormat>& out) const {
    return EnumerateFormatsForDevice(session_ ? session_->deviceIndex_ : -1, out);
}

CaptureConfig MfCapture::Recommend(const std::vector<NativeFormat>& formats) {
    return RecommendCaptureConfig(formats);
}

bool MfCapture::Session::ApplyCaptureConfig(IMFSourceReader* reader, const CaptureConfig& cfg,
                                   bool preferUncompressed, std::string& why) {
    const DWORD stream = (DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM;

    IMFSourceReaderEx* readerEx = nullptr;
    if (FAILED(reader->QueryInterface(IID_PPV_ARGS(&readerEx))) || !readerEx) {
        why = "IMFSourceReaderEx unavailable";
        return false;
    }

    std::vector<NativeEntry> entries;
    if (ReadNativeEntries(reader, entries) == 0) {
        readerEx->Release();
        why = "device reported no native media types";
        return false;
    }

    auto pickBest = [&](bool honourFormat) -> int {
        int best = -1;
        long long bestScore = -1;
        for (int i = 0; i < (int)entries.size(); ++i) {
            const NativeEntry& e = entries[i];
            if (e.format == CaptureFormat::Auto) continue;
            if (preferUncompressed && e.format == CaptureFormat::Mjpeg && honourFormat) continue;
            if (!preferUncompressed && honourFormat && cfg.format != CaptureFormat::Auto &&
                e.format != cfg.format)
                continue;

            long long score = 0;
            if (e.width == cfg.width && e.height == cfg.height) score += 1000000;
            else if (e.width <= cfg.width && e.height <= cfg.height) score += 200000;
            if (e.fps == cfg.fps) score += 100000;
            else if (e.fps > cfg.fps) score += 50000;
            else score += e.fps * 100;
            const int rk = preferUncompressed ? FormatRankRawFirst(e.format) : FormatRank(e.format);
            score += (10 - rk) * 1000;
            score += ((long long)e.width * e.height) / 1000;
            if (score > bestScore) {
                bestScore = score;
                best = i;
            }
        }
        return best;
    };

    int chosen = pickBest(true);
    bool formatFallback = false;
    if (chosen < 0) {
        chosen = pickBest(false);  // requested format does not exist at all
        formatFallback = (chosen >= 0);
    }
    if (chosen < 0) {
        ReleaseNativeEntries(entries);
        readerEx->Release();
        why = "no usable native media type";
        return false;
    }

    const NativeEntry& sel = entries[chosen];

    auto setColourAttrs = [&](IMFMediaType* t) {
        if (cfg.colorSpace == ColorSpace::BT601)
            t->SetUINT32(MF_MT_YUV_MATRIX, MFVideoTransferMatrix_BT601);
        else if (cfg.colorSpace == ColorSpace::BT709)
            t->SetUINT32(MF_MT_YUV_MATRIX, MFVideoTransferMatrix_BT709);
        if (cfg.colorRange == ColorRange::Limited)
            t->SetUINT32(MF_MT_VIDEO_NOMINAL_RANGE, MFNominalRange_16_235);
        else if (cfg.colorRange == ColorRange::Full)
            t->SetUINT32(MF_MT_VIDEO_NOMINAL_RANGE, MFNominalRange_0_255);
    };

    // The device accepts the media type it handed out, but some UVC stacks
    // reject even a byte-identical copy (observed: 0xC00D36E6). So: pass the
    // untouched type whenever no colour override is requested, and when one is
    // requested try the annotated copy first, falling back to the original.
    const bool wantColour =
        (cfg.colorSpace != ColorSpace::Auto) || (cfg.colorRange != ColorRange::Default);
    IMFMediaType* native = nullptr;
    DWORD streamFlags = 0;
    HRESULT hr = E_FAIL;
    if (wantColour) {
        MFCreateMediaType(&native);
        native->CopyAllItems(sel.type);
        setColourAttrs(native);
        hr = readerEx->SetNativeMediaType(stream, native, &streamFlags);
        if (FAILED(hr)) {
            native->Release();
            native = sel.type;
            native->AddRef();
            hr = readerEx->SetNativeMediaType(stream, native, &streamFlags);
            why = "colour attributes rejected, using untouched native type";
        }
    } else {
        native = sel.type;
        native->AddRef();
        hr = readerEx->SetNativeMediaType(stream, native, &streamFlags);
    }
    if (FAILED(hr)) {
        native->Release();
        ReleaseNativeEntries(entries);
        readerEx->Release();
        why = "SetNativeMediaType failed " + HrToText(hr);
        return false;
    }
    native->Release();
    readerEx->Release();

    // Ask for RGB32 at the native size; preserve the camera's exact native frame rate
    // (avoiding fractional-rate mismatches like 30000/1001 on Logitech UVC cameras).
    IMFMediaType* out = nullptr;
    MFCreateMediaType(&out);
    out->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    out->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_RGB32);
    MFSetAttributeSize(out, MF_MT_FRAME_SIZE, (UINT32)sel.width, (UINT32)sel.height);
    if (sel.fpsNum > 0 && sel.fpsDen > 0) {
        MFSetAttributeRatio(out, MF_MT_FRAME_RATE, sel.fpsNum, sel.fpsDen);
    }
    MFSetAttributeRatio(out, MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
    hr = reader->SetCurrentMediaType(stream, nullptr, out);
    out->Release();
    if (FAILED(hr)) {
        // Retry with minimal RGB32 output type (let MF infer frame size & rate from native type).
        IMFMediaType* outMin = nullptr;
        MFCreateMediaType(&outMin);
        outMin->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
        outMin->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_RGB32);
        hr = reader->SetCurrentMediaType(stream, nullptr, outMin);
        outMin->Release();
    }
    if (FAILED(hr)) {
        ReleaseNativeEntries(entries);
        why = "SetCurrentMediaType(RGB32) failed " + HrToText(hr);
        return false;
    }

    applied_ = AppliedCapture{};
    applied_.width = sel.width;
    applied_.height = sel.height;
    applied_.fpsNum = sel.fpsNum > 0 && sel.fpsDen > 0 ? sel.fpsNum : cfg.fps;
    applied_.fpsDen = sel.fpsNum > 0 && sel.fpsDen > 0 ? sel.fpsDen : 1;
    applied_.format = sel.format;
    applied_.fellBack = formatFallback || sel.width != cfg.width || sel.height != cfg.height ||
                        sel.fps < cfg.fps;

    IMFMediaType* current = nullptr;
    if (SUCCEEDED(reader->GetCurrentMediaType(stream, &current)) && current) {
        UINT32 w = 0, h = 0, num = 0, den = 1;
        MFGetAttributeSize(current, MF_MT_FRAME_SIZE, &w, &h);
        MFGetAttributeRatio(current, MF_MT_FRAME_RATE, &num, &den);
        if (w && h) {
            applied_.width = (int)w;
            applied_.height = (int)h;
        }
        if (num && den) {
            applied_.fpsNum = (int)num;
            applied_.fpsDen = (int)den;
        }
        current->Release();
    }

    if (why.empty()) {
        char buf[160];
        sprintf_s(buf, "%s %dx%d@%d", CaptureFormatKey(applied_.format), applied_.width,
                  applied_.height, applied_.fpsNum / (applied_.fpsDen ? applied_.fpsDen : 1));
        applied_.note = buf;
    } else {
        applied_.note = why;
    }

    ReleaseNativeEntries(entries);
    return true;
}

bool MfCapture::Start(int deviceIndex, int reqWidth, int reqHeight, int reqFps,
                      FrameCallback callback) {
    CaptureConfig cfg;
    cfg.width = reqWidth;
    cfg.height = reqHeight;
    cfg.fps = reqFps;
    return Start(deviceIndex, cfg, std::move(callback));
}

bool MfCapture::Start(int deviceIndex, const CaptureConfig& cfg, FrameCallback callback) {
    if (thread_.joinable()) return false;
    session_ = std::make_shared<Session>();
    auto& s = *session_;
    s.deviceIndex_ = deviceIndex;
    s.cfg_ = cfg;
    s.callback_ = std::move(callback);
    if (!workerActive.exchange(true)) {
        try {
            thread_ = std::thread([state = session_] {
                state->ThreadMain();
                {
                    std::lock_guard<std::mutex> lock(state->readyMutex_);
                    state->finished_.store(true);
                    workerActive.store(false);
                }
                state->readyCv_.notify_all();
            });
            return true;
        } catch (const std::system_error&) {
            workerActive.store(false);
            s.SetError("cannot start camera worker");
        }
    } else {
        s.SetError("previous camera worker still closing");
    }
    s.finished_.store(true);
    return false;
}

bool MfCapture::WorkerActive() { return workerActive.load(); }
bool MfCapture::Finished() const { return !session_ || session_->finished_.load(); }
bool MfCapture::IsStreaming() const { return session_ && session_->streaming_.load(); }
int MfCapture::Width() const { return session_ ? session_->width_.load() : 0; }
int MfCapture::Height() const { return session_ ? session_->height_.load() : 0; }
const AppliedCapture& MfCapture::Applied() const {
    static const AppliedCapture empty;
    return session_ && session_->ready_.load() ? session_->applied_ : empty;
}
const std::string& MfCapture::DeviceName() const {
    static const std::string empty;
    return session_ && session_->ready_.load() ? session_->deviceName_ : empty;
}
const std::string& MfCapture::LastError() const {
    if (session_) {
        std::lock_guard<std::mutex> lock(session_->readyMutex_);
        errorCopy_ = session_->lastError_;
    }
    return errorCopy_;
}
CameraProps* MfCapture::Props() {
    return IsStreaming() ? session_->props_.get() : nullptr;
}

bool MfCapture::WaitReady(int timeoutMs) {
    if (!session_) return false;
    auto& s = *session_;
    std::unique_lock<std::mutex> lock(s.readyMutex_);
    s.readyCv_.wait_for(lock, std::chrono::milliseconds(timeoutMs), [&] {
        return s.ready_.load() || s.finished_.load();
    });
    return s.ready_.load() && s.streaming_.load();
}

void MfCapture::Stop() {
    if (!thread_.joinable()) return;
    auto& s = *session_;
    s.running_.store(false);
    {
        // Drain only the application handoff, never hold a lock across driver calls.
        std::lock_guard<std::mutex> lock(s.callbackMutex_);
        s.callback_ = {};
    }
    s.streaming_.store(false);
    if (WaitForSingleObject(thread_.native_handle(), 250) == WAIT_OBJECT_0) {
        thread_.join();
    } else {
        // No raw this or UI references remain. The single worker owns its Session
        // through COM teardown. Do not launch another source while it is stuck.
        Logf("[CAM][MF] driver still closing; suppressing further opens");
        thread_.detach();
    }
}

void MfCapture::Session::RefreshCurrentFormat(IMFSourceReader* reader) {
    if (!reader) return;
    IMFMediaType* current = nullptr;
    if (SUCCEEDED(reader->GetCurrentMediaType((DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, &current)) &&
        current) {
        UINT32 w = 0, h = 0;
        MFGetAttributeSize(current, MF_MT_FRAME_SIZE, &w, &h);
        UINT32 stride = 0;
        if (FAILED(current->GetUINT32(MF_MT_DEFAULT_STRIDE, &stride))) {
            stride = w * 4;
        }
        int s = static_cast<int>(static_cast<INT32>(stride));
        if (s == 0 && w > 0) s = static_cast<int>(w * 4);
        if (w > 0 && h > 0) {
            curStride_ = s;
            width_.store(static_cast<int>(w));
            height_.store(static_cast<int>(h));
        }
        current->Release();
    }
}

template<class... Args>
void MfCapture::Session::Trace(const char* format, Args... args) {
    // The process logger can be gone when a hung driver finally returns.
    std::lock_guard<std::mutex> lock(callbackMutex_);
    if (running_.load()) Logf(format, args...);
}

bool MfCapture::Session::DeliverSample(IMFSample* sample, long long timestamp) {
    if (!sample) return false;
    IMFMediaBuffer* buffer = nullptr;
    if (FAILED(sample->ConvertToContiguousBuffer(&buffer)) || !buffer) return false;

    BYTE* ptr = nullptr;
    DWORD maxLen = 0, curLen = 0;
    bool delivered = false;
    if (SUCCEEDED(buffer->Lock(&ptr, &maxLen, &curLen)) && ptr && curLen > 0) {
        const int w = width_.load();
        const int h = height_.load();
        int srcStride = curStride_;
        if (srcStride == 0) srcStride = w * 4;
        const int absStride = srcStride >= 0 ? srcStride : -srcStride;
        const size_t minNeeded =
            (w > 0 && h > 0 && absStride >= w * 4)
                ? ((size_t)(h - 1) * (size_t)absStride + (size_t)w * 4)
                : 0;

        if (w > 0 && h > 0 && minNeeded > 0 && (size_t)curLen >= minNeeded) {
            Frame& frame = reuseFrame_;
            const bool captureOnly = getenv("BEAUTY_VCAM_CAPTURE_ONLY") != nullptr;
            if (captureOnly) {
                frame.width = w;
                frame.height = h;
                frame.stride = w * 4;
            } else {
                const size_t needBytes = (size_t)w * 4 * (size_t)h;
                if (frame.data.size() != needBytes) {
                    frame.Allocate(w, h, PixelFormat::BGRA);
                } else {
                    frame.width = w;
                    frame.height = h;
                    frame.stride = w * 4;
                    frame.format = PixelFormat::BGRA;
                }
            }

            if (!captureOnly) {
                const uint8_t* src = ptr;
                if (srcStride > 0) {
                    for (int y = 0; y < h; ++y) {
                        std::memcpy(frame.data.data() + (size_t)y * frame.stride,
                                    src + (size_t)y * srcStride, (size_t)frame.stride);
                    }
                } else {
                    for (int y = 0; y < h; ++y) {
                        std::memcpy(frame.data.data() + (size_t)y * frame.stride,
                                    src + (size_t)(h - 1 - y) * absStride, (size_t)frame.stride);
                    }
                }
            }

            frame.timestampNs = timestamp * 100;
            frame.captureTickMs = GetTickCount64();
            buffer->Unlock();
            std::lock_guard<std::mutex> lock(callbackMutex_);
            if (running_.load()) {
                if (callback_) callback_(frame);
                delivered = true;
            }
        } else {
            buffer->Unlock();
        }
    }
    buffer->Release();
    return delivered;
}

void MfCapture::Session::ThreadMain() {
    HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    bool needUninit = SUCCEEDED(hr);
    if (hr == RPC_E_CHANGED_MODE) needUninit = false;

    // Single-worker gate serializes access. Retain one process reference, not
    // one per retry while an unplugged camera is absent for hours.
    static bool platformStarted = false;
    hr = platformStarted ? S_OK : MFStartup(MF_VERSION);
    if (FAILED(hr)) {
        SetError("MFStartup failed " + HrToText(hr));
        if (needUninit) CoUninitialize();
        return;
    }

    platformStarted = true;

    // Cross-PC compatibility & low-memory ladder:
    // Prefer software video processing ('mf-sw-vp-native') first: Windows' built-in
    // CPU MJPEG/NV12 decoder uses <1.5% CPU and avoids spawning an extra DXVA/D3D11
    // hardware video context (~65-80 MB RAM, ~30 threads, ~900 handles on iGPU PCs).
    // Fall back to 'mf-hw-native' and lower profiles if any webcam requires HW MFT.
    const OpenProfile profiles[] = {
        {"mf-sw-vp-native",   false, false, true,  false, false, 0,    0},
        {"mf-hw-native",      true,  true,  true,  false, false, 0,    0},
        {"mf-sw-default-req", false, false, false, false, false, 0,    0},
        {"mf-sw-720p-auto",   false, false, true,  false, false, 1280, 720},
        {"mf-sw-720p-raw",    false, false, true,  true,  false, 1280, 720},
        {"mf-sw-any-default", false, false, false, false, true,  0,    0},
    };

    bool openedAndVerified = false;
    std::string firstFailure;
    DWORD streamIndex = static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM);

    for (const OpenProfile& prof : profiles) {
        if (!running_.load()) break;
        if (prof.overrideW == 1280 && prof.overrideH == 720 && !prof.preferUncompressed &&
            cfg_.width == 1280 && cfg_.height == 720) {
            continue;
        }

        if (!OpenInternal(prof)) {
            if (firstFailure.empty()) firstFailure = lastError_;
            Trace("[CAM][MF] profile '%s' open failed: %s", prof.name, lastError_.c_str());
            CloseInternal();
            if (identityMismatch_ || !running_.load()) break;
            Sleep(50);
            continue;
        }

        // Verify that ReadSample actually delivers a real frame before signalling ready.
        bool gotFirstFrame = false;
        const auto probeStart = std::chrono::steady_clock::now();
        for (int attempt = 0; attempt < 24 && running_.load(); ++attempt) {
            DWORD flags = 0;
            LONGLONG timestamp = 0;
            IMFSample* sample = nullptr;
            hr = reader_->ReadSample(streamIndex, 0, nullptr, &flags, &timestamp, &sample);
            if (!running_.load() || FAILED(hr) || (flags & MF_SOURCE_READERF_ERROR)) {
                if (sample) sample->Release();
                if (!running_.load()) break;
                SetError(std::string(prof.name) + " ReadSample failed " + HrToText(hr));
                if (firstFailure.empty()) firstFailure = lastError_;
                Trace("[CAM][MF] profile '%s' first-frame error: %s (flags=0x%lX)", prof.name,
                     HrToText(hr).c_str(), (unsigned long)flags);
                break;
            }
            if (flags & MF_SOURCE_READERF_CURRENTMEDIATYPECHANGED) {
                RefreshCurrentFormat(reader_);
            }
            if (flags & MF_SOURCE_READERF_ENDOFSTREAM) {
                SetError(std::string(prof.name) + " end of stream on first frame");
                if (firstFailure.empty()) firstFailure = lastError_;
                Trace("[CAM][MF] profile '%s' EOS on first frame", prof.name);
                if (sample) sample->Release();
                break;
            }
            if (sample) {
                const bool ok = DeliverSample(sample, timestamp);
                sample->Release();
                if (ok) {
                    gotFirstFrame = true;
                    break;
                }
            }
            const auto elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                                       std::chrono::steady_clock::now() - probeStart)
                                       .count();
            if (elapsedMs > 2000) {
                SetError(std::string(prof.name) + " first frame timeout");
                if (firstFailure.empty()) firstFailure = lastError_;
                Trace("[CAM][MF] profile '%s' first frame timeout (%lld ms)", prof.name, elapsedMs);
                break;
            }
        }

        if (gotFirstFrame) {
            openedAndVerified = true;
            Trace("[CAM][MF] streaming via '%s' %dx%d (%s)", prof.name, width_.load(),
                 height_.load(), applied_.note.c_str());
            break;
        }

        CloseInternal();
        Sleep(60);
    }

    if (openedAndVerified && running_.load()) {
        {
            std::lock_guard<std::mutex> lock(readyMutex_);
            streaming_.store(true);
            ready_.store(true);
        }
        readyCv_.notify_all();
    } else {
        if (lastError_.empty() && !firstFailure.empty()) SetError(firstFailure);
        streaming_.store(false);
        CloseInternal();
        if (needUninit) CoUninitialize();
        return;
    }

    IMFSourceReader* reader = reader_;
    while (running_.load()) {
        DWORD flags = 0;
        LONGLONG timestamp = 0;
        IMFSample* sample = nullptr;

        hr = reader->ReadSample(streamIndex, 0, nullptr, &flags, &timestamp, &sample);
        if (!running_.load() || FAILED(hr) || (flags & MF_SOURCE_READERF_ERROR)) {
            if (sample) sample->Release();
            if (!running_.load()) break;
            SetError("ReadSample failed " + HrToText(hr));
            Trace("[CAM][MF] ReadSample stopped: %s", HrToText(hr).c_str());
            break;
        }

        if (flags & MF_SOURCE_READERF_CURRENTMEDIATYPECHANGED) {
            RefreshCurrentFormat(reader);
        }

        if (flags & MF_SOURCE_READERF_ENDOFSTREAM) {
            SetError("camera reported end of stream");
            Trace("[CAM][MF] camera reported end of stream");
            if (sample) sample->Release();
            break;
        }

        if (sample) {
            DeliverSample(sample, timestamp);
            sample->Release();
        }
    }

    streaming_.store(false);
    CloseInternal();
    // Deliberately no MFShutdown here: taking the platform down between
    // sessions left the next MFStartup alive but unable to stream (reopen
    // delivered a single burst and stalled). Media Foundation stays up for the
    // process lifetime; the OS reclaims it at exit.
    if (needUninit) CoUninitialize();
}

bool MfCapture::Session::OpenInternal(const OpenProfile& prof) {
    IMFAttributes* attrs = nullptr;
    HRESULT hr = MFCreateAttributes(&attrs, 2);
    if (FAILED(hr)) {
        SetError("MFCreateAttributes failed " + HrToText(hr));
        return false;
    }

    attrs->SetGUID(MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE,
                   MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_GUID);

    IMFActivate** devices = nullptr;
    UINT32 count = 0;
    hr = MFEnumDeviceSources(attrs, &devices, &count);
    attrs->Release();

    if (FAILED(hr) || count == 0) {
        CoTaskMemFree(devices);
        identityMismatch_ = true;
        SetError("no video capture device found");
        return false;
    }

    // Match inside the same enumeration used for activation on *every* profile.
    // Hotplug may have reordered this list since the UI selection or last attempt.
    if (!cfg_.expected.name.empty()) {
        std::vector<std::string> names, paths;
        for (UINT32 i = 0; i < count; ++i) {
            names.push_back(DeviceAttribute(devices[i], MF_DEVSOURCE_ATTRIBUTE_FRIENDLY_NAME));
            paths.push_back(DeviceAttribute(devices[i], MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_SYMBOLIC_LINK));
        }
        deviceIndex_ = MatchCaptureDevice(names, cfg_.expected.name, paths, cfg_.expected.path);
    }
    if (deviceIndex_ < 0 || static_cast<UINT32>(deviceIndex_) >= count) {
        for (UINT32 i = 0; i < count; ++i) devices[i]->Release();
        CoTaskMemFree(devices);
        identityMismatch_ = true;
        SetError("camera absent or ambiguous");
        return false;
    }

    IMFActivate* device = devices[deviceIndex_];
    device->AddRef();

    for (UINT32 i = 0; i < count; ++i) devices[i]->Release();
    CoTaskMemFree(devices);

    deviceName_ = DeviceAttribute(device, MF_DEVSOURCE_ATTRIBUTE_FRIENDLY_NAME);
    if (!running_.load()) {
        device->Release();
        return false;
    }

    hr = device->ActivateObject(IID_PPV_ARGS(&source_));
    device->Release();
    if (FAILED(hr)) {
        SetError("cannot activate camera " + HrToText(hr));
        return false;
    }

    // Hardware controls: created here (source is activated) and released in
    // CloseInternal before the source, otherwise the camera stays locked.
    if (!running_.load()) return false;
    const bool skipProps = getenv("BEAUTY_VCAM_NO_PROPS") != nullptr;
    props_.reset(new CameraProps());
    if (skipProps) {
        Trace("[CAM][WARN] hardware props disabled by environment (diagnostic)");
    } else if (!props_->Attach(source_)) {
        Trace("[CAM][WARN] no hardware control interface available");
    } else {
        Trace("[CAM] hardware controls: %d/%d supported", props_->SupportedCount(),
              static_cast<int>(CamProp::Count));
    }
    if (!running_.load()) return false;

    IMFAttributes* readerAttrs = nullptr;
    MFCreateAttributes(&readerAttrs, 2);
    if (readerAttrs) {
        if (prof.advancedVp) {
            readerAttrs->SetUINT32(MF_SOURCE_READER_ENABLE_ADVANCED_VIDEO_PROCESSING, TRUE);
        } else {
            readerAttrs->SetUINT32(MF_SOURCE_READER_ENABLE_VIDEO_PROCESSING, TRUE);
        }
        readerAttrs->SetUINT32(MF_READWRITE_ENABLE_HARDWARE_TRANSFORMS,
                               prof.hwTransforms ? TRUE : FALSE);
    }

    hr = MFCreateSourceReaderFromMediaSource(source_, readerAttrs, &reader_);
    if (readerAttrs) readerAttrs->Release();
    if (FAILED(hr)) {
        SetError("MFCreateSourceReaderFromMediaSource failed " + HrToText(hr));
        return false;
    }

    const bool minimalOpen = getenv("BEAUTY_VCAM_MINIMAL_OPEN") != nullptr;
    if (!minimalOpen) {
        reader_->SetStreamSelection((DWORD)MF_SOURCE_READER_ALL_STREAMS, FALSE);
        reader_->SetStreamSelection((DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, TRUE);
    }

    CaptureConfig effCfg = cfg_;
    if (prof.overrideW > 0 && prof.overrideH > 0) {
        effCfg.width = prof.overrideW;
        effCfg.height = prof.overrideH;
    }

    std::string applyWhy;
    const bool skipNativeType =
        !prof.useNativeType || (getenv("BEAUTY_VCAM_NO_NATIVE_TYPE") != nullptr);
    if (skipNativeType) applyWhy = prof.name;
    if (skipNativeType || !ApplyCaptureConfig(reader_, effCfg, prof.preferUncompressed, applyWhy)) {
        applied_ = AppliedCapture{};
        applied_.note = std::string(prof.name) + ": " + applyWhy;

        hr = E_FAIL;
        if (!prof.acceptDefaultSize) {
            IMFMediaType* type = nullptr;
            MFCreateMediaType(&type);
            type->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
            type->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_RGB32);
            MFSetAttributeSize(type, MF_MT_FRAME_SIZE, effCfg.width, effCfg.height);
            MFSetAttributeRatio(type, MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
            hr = reader_->SetCurrentMediaType((DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, nullptr,
                                              type);
            type->Release();
        }

        if (FAILED(hr)) {
            // Minimal RGB32 subtype request: accept camera's native size & fps.
            IMFMediaType* typeMin = nullptr;
            MFCreateMediaType(&typeMin);
            typeMin->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
            typeMin->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_RGB32);
            hr = reader_->SetCurrentMediaType((DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, nullptr,
                                              typeMin);
            typeMin->Release();
        }

        if (FAILED(hr)) {
            IMFMediaType* native = nullptr;
            if (SUCCEEDED(reader_->GetNativeMediaType((DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, 0,
                                                      &native))) {
                native->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_RGB32);
                hr = reader_->SetCurrentMediaType((DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM,
                                                  nullptr, native);
                native->Release();
            }
            if (FAILED(hr)) {
                SetError(std::string(prof.name) + " rejected RGB32 output " + HrToText(hr));
                return false;
            }
        }
    } else {
        applied_.note = std::string(prof.name) + " " + applied_.note;
    }

    width_.store(effCfg.width);
    height_.store(effCfg.height);
    curStride_ = effCfg.width * 4;
    RefreshCurrentFormat(reader_);

    if (applied_.width == 0) {
        applied_.width = width_.load();
        applied_.height = height_.load();
        applied_.fpsNum = effCfg.fps;
        applied_.fpsDen = 1;
        applied_.format = CaptureFormat::Rgb32;
        if (applied_.note.empty()) applied_.note = prof.name;
    }

    return true;
}

void MfCapture::Session::CloseInternal() {
    // Detach releases COM references. Keep the published wrapper alive through Stop.
    if (props_) {
        props_->Detach();
        if (!ready_.load()) props_.reset();
    }
    if (reader_) {
        // Stop the stream explicitly: just releasing the reader leaves the UVC
        // device streaming for a moment, and the next open then receives one
        // stale burst and goes silent.
        reader_->Flush((DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM);
        reader_->SetStreamSelection((DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, FALSE);
        reader_->Release();
        reader_ = nullptr;
    }
    if (source_) {
        // Without Shutdown the UVC device can stay half-open: reopening then
        // delivers a single burst and goes silent (observed with hot switching).
        source_->Shutdown();
        source_->Release();
        source_ = nullptr;
    }
    std::vector<uint8_t>().swap(reuseFrame_.data);
    reuseFrame_.width = reuseFrame_.height = reuseFrame_.stride = 0;
}