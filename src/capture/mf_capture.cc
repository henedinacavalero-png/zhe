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
#include <cstdlib>
#include <cstring>

namespace {

std::string WideToUtf8(const std::wstring& w) {
    if (w.empty()) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    std::string s(n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), s.data(), n, nullptr, nullptr);
    return s;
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

void MfCapture::SetError(const std::string& msg) {
    std::lock_guard<std::mutex> lock(readyMutex_);
    lastError_ = msg;
}

int MfCapture::EnumerateDevices(std::vector<std::string>& names) {
    names.clear();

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
                WCHAR* friendly = nullptr;
                UINT32 len = 0;
                if (SUCCEEDED(devices[i]->GetAllocatedString(
                        MF_DEVSOURCE_ATTRIBUTE_FRIENDLY_NAME, &friendly, &len))) {
                    names.push_back(WideToUtf8(friendly));
                    CoTaskMemFree(friendly);
                } else {
                    names.push_back("<unnamed camera>");
                }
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

struct NativeEntry {
    IMFMediaType* type = nullptr;
    int width = 0;
    int height = 0;
    int fps = 0;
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
    return EnumerateFormatsForDevice(deviceIndex_, out);
}

CaptureConfig MfCapture::Recommend(const std::vector<NativeFormat>& formats) {
    return RecommendCaptureConfig(formats);
}

bool MfCapture::ApplyCaptureConfig(IMFSourceReader* reader, const CaptureConfig& cfg,
                                   std::string& why) {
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
            if (honourFormat && cfg.format != CaptureFormat::Auto && e.format != cfg.format) continue;

            long long score = 0;
            if (e.width == cfg.width && e.height == cfg.height) score += 1000000;
            if (e.fps == cfg.fps) score += 100000;
            else if (e.fps > cfg.fps) score += 50000;
            else score += e.fps * 100;
            score += (10 - FormatRank(e.format)) * 1000;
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

    // Ask for RGB32 at the native size; the reader inserts the decoder/converters.
    IMFMediaType* out = nullptr;
    MFCreateMediaType(&out);
    out->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    out->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_RGB32);
    MFSetAttributeSize(out, MF_MT_FRAME_SIZE, (UINT32)sel.width, (UINT32)sel.height);
    MFSetAttributeRatio(out, MF_MT_FRAME_RATE, (UINT32)cfg.fps, 1);
    MFSetAttributeRatio(out, MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
    hr = reader->SetCurrentMediaType(stream, nullptr, out);
    out->Release();
    if (FAILED(hr)) {
        ReleaseNativeEntries(entries);
        why = "SetCurrentMediaType(RGB32) failed " + HrToText(hr);
        return false;
    }

    applied_ = AppliedCapture{};
    applied_.width = sel.width;
    applied_.height = sel.height;
    applied_.fpsNum = cfg.fps;
    applied_.fpsDen = 1;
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
    if (running_.load()) return false;

    deviceIndex_ = deviceIndex;
    cfg_ = cfg;
    reqWidth_ = cfg.width;
    reqHeight_ = cfg.height;
    reqFps_ = cfg.fps;
    applied_ = AppliedCapture{};
    callback_ = std::move(callback);

    {
        std::lock_guard<std::mutex> lock(readyMutex_);
        lastError_.clear();
        deviceName_.clear();
    }
    ready_.store(false);
    streaming_.store(false);
    openFailed_.store(false);
    running_.store(true);

    thread_ = std::thread(&MfCapture::ThreadMain, this);
    return true;
}

bool MfCapture::WaitReady(int timeoutMs) {
    std::unique_lock<std::mutex> lock(readyMutex_);
    auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
    readyCv_.wait_until(lock, deadline, [this] { return ready_.load() || openFailed_.load(); });
    return ready_.load();
}

void MfCapture::Stop() {
    running_.store(false);
    if (thread_.joinable()) thread_.join();
}

void MfCapture::ThreadMain() {
    HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    bool needUninit = SUCCEEDED(hr);
    if (hr == RPC_E_CHANGED_MODE) needUninit = false;

    hr = MFStartup(MF_VERSION);
    if (FAILED(hr)) {
        SetError("MFStartup failed " + HrToText(hr));
        openFailed_.store(true);
        readyCv_.notify_all();
        if (needUninit) CoUninitialize();
        return;
    }

    if (OpenInternal()) {
        streaming_.store(true);
        ready_.store(true);
        readyCv_.notify_all();
    } else {
        openFailed_.store(true);
        readyCv_.notify_all();
        streaming_.store(false);
    CloseInternal();
        if (needUninit) CoUninitialize();
        return;
    }

    IMFSourceReader* reader = reader_;
    DWORD streamIndex = static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM);

    while (running_.load()) {
        DWORD flags = 0;
        LONGLONG timestamp = 0;
        IMFSample* sample = nullptr;

        hr = reader->ReadSample(streamIndex, 0, nullptr, &flags, &timestamp, &sample);
        if (FAILED(hr)) {
            SetError("ReadSample failed " + HrToText(hr));
            break;
        }

        if (flags & MF_SOURCE_READERF_ENDOFSTREAM) {
            SetError("camera reported end of stream");
            break;
        }

        if (sample) {
            IMFMediaBuffer* buffer = nullptr;
            if (SUCCEEDED(sample->ConvertToContiguousBuffer(&buffer))) {
                BYTE* ptr = nullptr;
                DWORD maxLen = 0, curLen = 0;
                if (SUCCEEDED(buffer->Lock(&ptr, &maxLen, &curLen))) {
                    Frame frame;
                    const int w = width_.load();
                    const int h = height_.load();
                    const int srcStride = curStride_;

                    // Diagnostic: measure MF delivery cadence without the per-frame
                    // copy/allocation, to tell a camera problem from a copy problem.
                    const bool captureOnly = getenv("BEAUTY_VCAM_CAPTURE_ONLY") != nullptr;
                    if (captureOnly) {
                        frame.width = w;
                        frame.height = h;
                        frame.stride = w * 4;
                    } else {
                        frame.Allocate(w, h, PixelFormat::BGRA);
                    }

                    if (captureOnly) {
                        // no pixel copy
                    } else if (srcStride > 0) {
                        const uint8_t* src = ptr;
                        for (int y = 0; y < h; ++y) {
                            std::memcpy(frame.data.data() + (size_t)y * frame.stride,
                                        src + (size_t)y * srcStride,
                                        (size_t)frame.stride);
                        }
                    } else {
                        // bottom-up buffer: flip while copying
                        const uint8_t* src = ptr;
                        const int absStride = -srcStride;
                        for (int y = 0; y < h; ++y) {
                            std::memcpy(frame.data.data() + (size_t)y * frame.stride,
                                        src + (size_t)(h - 1 - y) * absStride,
                                        (size_t)frame.stride);
                        }
                    }

                    frame.timestampNs = timestamp * 100;
                    frame.captureTickMs = GetTickCount64();

                    buffer->Unlock();

                    if (callback_) callback_(frame);
                }
                buffer->Release();
            }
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

bool MfCapture::OpenInternal() {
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
        SetError("no video capture device found");
        return false;
    }

    if (deviceIndex_ < 0 || static_cast<UINT32>(deviceIndex_) >= count) {
        for (UINT32 i = 0; i < count; ++i) devices[i]->Release();
        CoTaskMemFree(devices);
        SetError("camera index out of range");
        return false;
    }

    IMFActivate* device = devices[deviceIndex_];
    device->AddRef();

    for (UINT32 i = 0; i < count; ++i) devices[i]->Release();
    CoTaskMemFree(devices);

    WCHAR* friendly = nullptr;
    UINT32 len = 0;
    if (SUCCEEDED(device->GetAllocatedString(MF_DEVSOURCE_ATTRIBUTE_FRIENDLY_NAME, &friendly, &len))) {
        {
            std::lock_guard<std::mutex> lock(readyMutex_);
            deviceName_ = WideToUtf8(friendly);
        }
        CoTaskMemFree(friendly);
    }

    hr = device->ActivateObject(IID_PPV_ARGS(&source_));
    device->Release();
    if (FAILED(hr)) {
        SetError("cannot activate camera " + HrToText(hr));
        return false;
    }

    // Hardware controls: created here (source is activated) and released in
    // CloseInternal before the source, otherwise the camera stays locked.
    const bool skipProps = getenv("BEAUTY_VCAM_NO_PROPS") != nullptr;
    props_.reset(new CameraProps());
    if (skipProps) {
        printf("[CAM][WARN] hardware props disabled by environment (diagnostic)\n");
        fflush(stdout);
    } else if (!props_->Attach(source_)) {
        printf("[CAM][WARN] no hardware control interface available\n");
        fflush(stdout);
    } else {
        printf("[CAM] hardware controls: %d/%d supported\n", props_->SupportedCount(),
               static_cast<int>(CamProp::Count));
        fflush(stdout);
    }

    IMFAttributes* readerAttrs = nullptr;
    MFCreateAttributes(&readerAttrs, 2);
    if (readerAttrs) {
        readerAttrs->SetUINT32(MF_SOURCE_READER_ENABLE_ADVANCED_VIDEO_PROCESSING, TRUE);
        readerAttrs->SetUINT32(MF_READWRITE_ENABLE_HARDWARE_TRANSFORMS, TRUE);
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

    // 2B: select the native type first (MJPEG 1080p, NV12, ...) and only then
    // ask the reader for RGB32 at that size. Everything below is the V1
    // behaviour, kept as a fallback so a picky driver can never stop the app
    // from opening the camera.
    std::string applyWhy;
    // Escape hatch: forcing a native type is not smooth on every UVC stack
    // (this HP camera delivers MJPEG in bursts when the type is pinned), so the
    // behaviour can be disabled for A/B testing without a rebuild.
    const bool skipNativeType = getenv("BEAUTY_VCAM_NO_NATIVE_TYPE") != nullptr;
    if (skipNativeType) applyWhy = "native type selection disabled by environment";
    if (skipNativeType || !ApplyCaptureConfig(reader_, cfg_, applyWhy)) {
        printf("[CAM][WARN] native type selection failed (%s); using legacy RGB32 request\n",
               applyWhy.c_str());
        fflush(stdout);
        applied_ = AppliedCapture{};
        applied_.note = "legacy: " + applyWhy;

        IMFMediaType* type = nullptr;
        MFCreateMediaType(&type);
        type->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
        type->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_RGB32);
        MFSetAttributeSize(type, MF_MT_FRAME_SIZE, reqWidth_, reqHeight_);
        MFSetAttributeRatio(type, MF_MT_FRAME_RATE, reqFps_, 1);
        MFSetAttributeRatio(type, MF_MT_PIXEL_ASPECT_RATIO, 1, 1);

        hr = reader_->SetCurrentMediaType((DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, nullptr, type);
        type->Release();

        if (FAILED(hr)) {
            // Fall back to whatever the camera prefers; the reader still converts to RGB32.
            IMFMediaType* native = nullptr;
            if (SUCCEEDED(reader_->GetNativeMediaType((DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, 0,
                                                      &native))) {
                native->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_RGB32);
                hr = reader_->SetCurrentMediaType((DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, nullptr,
                                                  native);
                native->Release();
            }
            if (FAILED(hr)) {
                SetError("camera rejected RGB32 output " + HrToText(hr));
                return false;
            }
        }
    }

    IMFMediaType* current = nullptr;
    if (SUCCEEDED(reader_->GetCurrentMediaType((DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, &current))) {
        UINT32 w = 0, h = 0;
        MFGetAttributeSize(current, MF_MT_FRAME_SIZE, &w, &h);
        UINT32 stride = 0;
        if (FAILED(current->GetUINT32(MF_MT_DEFAULT_STRIDE, &stride))) {
            stride = w * 4;
        }
        curStride_ = static_cast<int>(static_cast<INT32>(stride));
        if (curStride_ == 0) curStride_ = static_cast<int>(w * 4);

        width_.store(static_cast<int>(w));
        height_.store(static_cast<int>(h));
        current->Release();
    } else {
        width_.store(reqWidth_);
        height_.store(reqHeight_);
        curStride_ = reqWidth_ * 4;
    }

    if (applied_.width == 0) {
        // legacy path: report what actually got opened
        applied_.width = width_.load();
        applied_.height = height_.load();
        applied_.fpsNum = reqFps_;
        applied_.fpsDen = 1;
        applied_.format = CaptureFormat::Rgb32;
        applied_.note = "legacy RGB32 request";
    }

    return true;
}

void MfCapture::CloseInternal() {
    // release the property interfaces first (they hold references on the source)
    if (props_) {
        props_->Detach();
        props_.reset();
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
}