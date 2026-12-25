// ------------------------------------------------------------------
// dshow_capture.cc
//
// Graph:  camera filter -> SampleGrabber (RGB32) -> Null Renderer
// Frames arrive on the DirectShow streaming thread; each is copied into a
// top-down BGRA Frame (DirectShow hands out bottom-up RGB32) and passed to the
// app callback, which applies back-pressure so no frame is silently dropped.
//
// The open sequence deliberately mirrors a minimal, measured-good graph
// (probe: 30 fps, 29-47 ms arrival deltas). Extra reconfiguration steps are
// opt-in through environment variables while their effect is being verified.
// ------------------------------------------------------------------
#include "capture/dshow_capture.h"

#include <windows.h>
#include <dshow.h>
#include <dvdmedia.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <new>

#include "capture/camera_props.h"

#pragma comment(lib, "strmiids.lib")
#pragma comment(lib, "quartz.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "oleaut32.lib")

// qedit.h is gone from modern SDKs, so the SampleGrabber bits live here.
// {C1F400A0-3F08-11D3-9F0B-006008039E37}
static const CLSID CLSID_SampleGrabber = {
    0xc1f400a0, 0x3f08, 0x11d3, {0x9f, 0x0b, 0x00, 0x60, 0x08, 0x03, 0x9e, 0x37}};
// {C1F400A4-3F08-11D3-9F0B-006008039E37}
static const CLSID CLSID_NullRenderer = {
    0xc1f400a4, 0x3f08, 0x11d3, {0x9f, 0x0b, 0x00, 0x60, 0x08, 0x03, 0x9e, 0x37}};
// {6B652FFF-11FE-4FCE-92AD-0266B5D7C78F}
static const IID IID_ISampleGrabber = {
    0x6b652fff, 0x11fe, 0x4fce, {0x92, 0xad, 0x02, 0x66, 0xb5, 0xd7, 0xc7, 0x8f}};
// {0579154A-2B53-4994-B0D0-E773148EFF85}
static const IID IID_ISampleGrabberCB = {
    0x0579154a, 0x2b53, 0x4994, {0xb0, 0xd0, 0xe7, 0x73, 0x14, 0x8e, 0xff, 0x85}};

struct ISampleGrabberX : public IUnknown {
    virtual HRESULT STDMETHODCALLTYPE SetOneShot(BOOL oneShot) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetMediaType(const AM_MEDIA_TYPE* pmt) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetConnectedMediaType(AM_MEDIA_TYPE* pmt) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetBufferSamples(BOOL bufferThem) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetCurrentBuffer(long* pcb, long* pb) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetCurrentSample(IMediaSample** ppSample) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetCallback(IUnknown* cb, long which) = 0;
};

struct ISampleGrabberCBX : public IUnknown {
    virtual HRESULT STDMETHODCALLTYPE SampleCB(double sampleTime, IMediaSample* sample) = 0;
    virtual HRESULT STDMETHODCALLTYPE BufferCB(double sampleTime, BYTE* buffer, long len) = 0;
};

namespace {

CaptureFormat FormatFromSubtype(const GUID& g) {
    if (g == MEDIASUBTYPE_MJPG) return CaptureFormat::Mjpeg;
    if (g == MEDIASUBTYPE_NV12 || g == MEDIASUBTYPE_IYUV) return CaptureFormat::Nv12;
    if (g == MEDIASUBTYPE_YUY2) return CaptureFormat::Yuy2;
    if (g == MEDIASUBTYPE_RGB32) return CaptureFormat::Rgb32;
    if (g == MEDIASUBTYPE_RGB24) return CaptureFormat::Rgb32;
    return CaptureFormat::Auto;
}

std::string Utf8(const WCHAR* w) {
    if (!w) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, nullptr, 0, nullptr, nullptr);
    if (n <= 1) return {};
    std::string s((size_t)n - 1, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w, -1, s.data(), n, nullptr, nullptr);
    return s;
}

CaptureDevice ReadDevice(IMoniker* mon) {
    CaptureDevice device;
    IPropertyBag* bag = nullptr;
    if (SUCCEEDED(mon->BindToStorage(nullptr, nullptr, IID_PPV_ARGS(&bag))) && bag) {
        auto read = [&](const wchar_t* key, std::string& out) {
            VARIANT v;
            VariantInit(&v);
            if (SUCCEEDED(bag->Read(key, &v, nullptr)) && v.vt == VT_BSTR) out = Utf8(v.bstrVal);
            VariantClear(&v);
        };
        read(L"FriendlyName", device.name);
        read(L"DevicePath", device.path);
        bag->Release();
    }
    if (device.path.empty()) {
        // Software filters often only have a moniker display name.
        IBindCtx* context = nullptr;
        if (SUCCEEDED(CreateBindCtx(0, &context))) {
            LPOLESTR text = nullptr;
            if (SUCCEEDED(mon->GetDisplayName(context, nullptr, &text))) {
                device.path = Utf8(text);
                CoTaskMemFree(text);
            }
            context->Release();
        }
    }
    return device;
}

std::string HrText(HRESULT hr) {
    char b[48];
    sprintf_s(b, "0x%08lX", (unsigned long)hr);
    return b;
}

int ReadFps(const VIDEOINFOHEADER* vih) {
    return (vih && vih->AvgTimePerFrame) ? (int)(10000000.0 / (double)vih->AvgTimePerFrame) : 0;
}

inline uint8_t ClampU8(int v) {
    return (uint8_t)(v < 0 ? 0 : (v > 255 ? 255 : v));
}

// Fast BT.709 limited-range YUV -> BGRA (matches OBS Virtual Camera & HD webcams).
inline void YuvToBgra(int y, int u, int v, uint8_t* dst) {
    const int c = (y - 16) * 298;
    const int d = u - 128;
    const int e = v - 128;
    const int r = (c + 459 * e + 128) >> 8;
    const int g = (c - 55 * d - 136 * e + 128) >> 8;
    const int b = (c + 541 * d + 128) >> 8;
    dst[0] = ClampU8(b);
    dst[1] = ClampU8(g);
    dst[2] = ClampU8(r);
    dst[3] = 255;
}

enum class DShowPixelKind { Rgb32, Rgb24, Nv12, Iyuv, Yuy2 };

bool PixelKindFromSubtype(const GUID& g, DShowPixelKind& out) {
    if (g == MEDIASUBTYPE_RGB32) { out = DShowPixelKind::Rgb32; return true; }
    if (g == MEDIASUBTYPE_RGB24) { out = DShowPixelKind::Rgb24; return true; }
    if (g == MEDIASUBTYPE_NV12)  { out = DShowPixelKind::Nv12;  return true; }
    if (g == MEDIASUBTYPE_IYUV)  { out = DShowPixelKind::Iyuv;  return true; }
    if (g == MEDIASUBTYPE_YUY2)  { out = DShowPixelKind::Yuy2;  return true; }
    return false;
}

}  // namespace

// ------------------------------------------------------------------
// Impl
// ------------------------------------------------------------------
struct DShowCapture::Impl : public ISampleGrabberCBX {
    LONG refs = 1;

    IGraphBuilder* graph = nullptr;
    ICaptureGraphBuilder2* builder = nullptr;
    IMediaControl* control = nullptr;
    IBaseFilter* cam = nullptr;
    IBaseFilter* grabber = nullptr;
    IBaseFilter* nullRenderer = nullptr;
    ISampleGrabberX* sg = nullptr;

    std::unique_ptr<CameraProps> props;
    FrameCallback callback;

    std::mutex mtx;
    std::mutex readyMtx;
    std::condition_variable readyCv;
    bool ready = false;
    bool failed = false;
    bool comInitialised = false;
    std::atomic<bool> running{false};
    std::atomic<bool> gotFirstFrame{false};

    std::atomic<int> width{0};
    std::atomic<int> height{0};
    std::atomic<bool> bottomUp{true};
    std::atomic<int> pixelKind{(int)DShowPixelKind::Rgb32};
    std::string deviceName;
    std::string lastError;
    AppliedCapture applied;

    void SetError(const std::string& msg) {
        std::lock_guard<std::mutex> lock(readyMtx);
        lastError = msg;
    }

    // ---- ISampleGrabberCBX ----
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == IID_IUnknown || riid == IID_ISampleGrabberCB) {
            *ppv = static_cast<ISampleGrabberCBX*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return InterlockedIncrement(&refs); }
    ULONG STDMETHODCALLTYPE Release() override { return InterlockedDecrement(&refs); }
    HRESULT STDMETHODCALLTYPE SampleCB(double, IMediaSample*) override { return S_OK; }

    HRESULT STDMETHODCALLTYPE BufferCB(double, BYTE* buffer, long len) override {
        if (!buffer || len <= 0) return S_OK;
        const int w = width.load();
        const int h = height.load();
        if (w <= 0 || h <= 0) return S_OK;

        const DShowPixelKind kind = (DShowPixelKind)pixelKind.load();
        Frame f;
        f.Allocate(w, h, PixelFormat::BGRA);
        const size_t dstRowBytes = (size_t)w * 4;

        if (kind == DShowPixelKind::Rgb32) {
            if ((size_t)len < dstRowBytes * (size_t)h) return S_OK;
            const bool flipY = bottomUp.load();
            for (int y = 0; y < h; ++y) {
                const int srcRow = flipY ? (h - 1 - y) : y;
                const uint8_t* src = buffer + (size_t)srcRow * dstRowBytes;
                uint8_t* dst = f.data.data() + (size_t)y * dstRowBytes;
                std::memcpy(dst, src, dstRowBytes);
                for (int x = 0; x < w; ++x) dst[(size_t)x * 4 + 3] = 0xFF;
            }
        } else if (kind == DShowPixelKind::Rgb24) {
            const size_t srcRowBytes = (((size_t)w * 3) + 3) & ~size_t(3);
            if ((size_t)len < srcRowBytes * (size_t)h) return S_OK;
            const bool flipY = bottomUp.load();
            for (int y = 0; y < h; ++y) {
                const int srcRow = flipY ? (h - 1 - y) : y;
                const uint8_t* src = buffer + (size_t)srcRow * srcRowBytes;
                uint8_t* dst = f.data.data() + (size_t)y * dstRowBytes;
                for (int x = 0; x < w; ++x) {
                    dst[(size_t)x * 4 + 0] = src[(size_t)x * 3 + 0];
                    dst[(size_t)x * 4 + 1] = src[(size_t)x * 3 + 1];
                    dst[(size_t)x * 4 + 2] = src[(size_t)x * 3 + 2];
                    dst[(size_t)x * 4 + 3] = 0xFF;
                }
            }
        } else if (kind == DShowPixelKind::Nv12) {
            const size_t ySize = (size_t)w * (size_t)h;
            if ((size_t)len < ySize + ySize / 2) return S_OK;
            const uint8_t* yPlane = buffer;
            const uint8_t* uvPlane = buffer + ySize;
            for (int y = 0; y < h; ++y) {
                const uint8_t* yRow = yPlane + (size_t)y * (size_t)w;
                const uint8_t* uvRow = uvPlane + (size_t)(y >> 1) * (size_t)w;
                uint8_t* dst = f.data.data() + (size_t)y * dstRowBytes;
                for (int x = 0; x < w; ++x) {
                    const int uvIdx = (x & ~1);
                    YuvToBgra(yRow[x], uvRow[uvIdx], uvRow[uvIdx + 1], dst + (size_t)x * 4);
                }
            }
        } else if (kind == DShowPixelKind::Iyuv) {
            const size_t ySize = (size_t)w * (size_t)h;
            const size_t uvSize = ySize / 4;
            if ((size_t)len < ySize + uvSize * 2) return S_OK;
            const uint8_t* yPlane = buffer;
            const uint8_t* uPlane = buffer + ySize;
            const uint8_t* vPlane = buffer + ySize + uvSize;
            const int halfW = w >> 1;
            for (int y = 0; y < h; ++y) {
                const uint8_t* yRow = yPlane + (size_t)y * (size_t)w;
                const uint8_t* uRow = uPlane + (size_t)(y >> 1) * (size_t)halfW;
                const uint8_t* vRow = vPlane + (size_t)(y >> 1) * (size_t)halfW;
                uint8_t* dst = f.data.data() + (size_t)y * dstRowBytes;
                for (int x = 0; x < w; ++x) {
                    YuvToBgra(yRow[x], uRow[x >> 1], vRow[x >> 1], dst + (size_t)x * 4);
                }
            }
        } else if (kind == DShowPixelKind::Yuy2) {
            const size_t srcRowBytes = (size_t)w * 2;
            if ((size_t)len < srcRowBytes * (size_t)h) return S_OK;
            for (int y = 0; y < h; ++y) {
                const uint8_t* src = buffer + (size_t)y * srcRowBytes;
                uint8_t* dst = f.data.data() + (size_t)y * dstRowBytes;
                for (int x = 0; x + 1 < w; x += 2) {
                    const int y0 = src[(size_t)x * 2 + 0];
                    const int u  = src[(size_t)x * 2 + 1];
                    const int y1 = src[(size_t)x * 2 + 2];
                    const int v  = src[(size_t)x * 2 + 3];
                    YuvToBgra(y0, u, v, dst + (size_t)x * 4);
                    YuvToBgra(y1, u, v, dst + (size_t)(x + 1) * 4);
                }
            }
        }
        f.captureTickMs = (int64_t)GetTickCount64();

        if (!gotFirstFrame.exchange(true)) {
            readyCv.notify_all();
        }
        // Keep the callback protected while it runs: Stop must not return (and
        // let the owner release its frame handoff) before this call finishes.
        std::lock_guard<std::mutex> lock(mtx);
        if (running.load() && callback) callback(f);
        return S_OK;
    }

    void ReleaseGraph() {
        if (control) {
            control->Stop();
            control->Release();
            control = nullptr;
        }
        if (sg) {
            sg->SetCallback(nullptr, 0);
            sg->Release();
            sg = nullptr;
        }
        if (grabber) {
            grabber->Release();
            grabber = nullptr;
        }
        if (nullRenderer) {
            nullRenderer->Release();
            nullRenderer = nullptr;
        }
        if (cam) {
            if (props) {
                props->Detach();
                props.reset();
            }
            cam->Release();
            cam = nullptr;
        }
        if (builder) {
            builder->Release();
            builder = nullptr;
        }
        if (graph) {
            graph->Release();
            graph = nullptr;
        }
        running.store(false);
        gotFirstFrame.store(false);
        ready = false;
    }
};

// ------------------------------------------------------------------
DShowCapture::DShowCapture() : impl_(new Impl()) {}
DShowCapture::~DShowCapture() {
    Stop();
}

int DShowCapture::EnumerateDevices(std::vector<std::string>& names, std::vector<std::string>* paths) {
    names.clear();
    if (paths) paths->clear();
    const HRESULT co = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    const bool uninit = SUCCEEDED(co);

    ICreateDevEnum* devEnum = nullptr;
    IEnumMoniker* enumMon = nullptr;
    if (SUCCEEDED(CoCreateInstance(CLSID_SystemDeviceEnum, nullptr, CLSCTX_INPROC_SERVER,
                                   IID_PPV_ARGS(&devEnum))) &&
        devEnum) {
        if (SUCCEEDED(devEnum->CreateClassEnumerator(CLSID_VideoInputDeviceCategory, &enumMon, 0)) &&
            enumMon) {
            IMoniker* mon = nullptr;
            while (enumMon->Next(1, &mon, nullptr) == S_OK && mon) {
                const auto device = ReadDevice(mon);
                // Preserve moniker indices even for a broken property bag.
                names.push_back(device.name.empty() ? "<unnamed camera>" : device.name);
                if (paths) paths->push_back(device.path);
                mon->Release();
            }
            enumMon->Release();
        }
        devEnum->Release();
    }
    if (uninit) CoUninitialize();
    return (int)names.size();
}

int DShowCapture::EnumerateFormatsForDevice(int deviceIndex, std::vector<NativeFormat>& out) {
    out.clear();

    const HRESULT co = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    const bool uninit = SUCCEEDED(co);

    ICreateDevEnum* devEnum = nullptr;
    IEnumMoniker* enumMon = nullptr;
    IMoniker* mon = nullptr;
    IBaseFilter* cam = nullptr;
    IGraphBuilder* graph = nullptr;
    ICaptureGraphBuilder2* builder = nullptr;
    IPin* pin = nullptr;
    IAMStreamConfig* config = nullptr;

    do {
        if (FAILED(CoCreateInstance(CLSID_SystemDeviceEnum, nullptr, CLSCTX_INPROC_SERVER,
                                    IID_PPV_ARGS(&devEnum))) ||
            !devEnum)
            break;
        if (FAILED(devEnum->CreateClassEnumerator(CLSID_VideoInputDeviceCategory, &enumMon, 0)) ||
            !enumMon)
            break;
        for (int i = 0; i <= deviceIndex; ++i) {
            if (mon) {
                mon->Release();
                mon = nullptr;
            }
            if (enumMon->Next(1, &mon, nullptr) != S_OK) break;
        }
        if (!mon) break;
        if (FAILED(mon->BindToObject(nullptr, nullptr, IID_PPV_ARGS(&cam))) || !cam) break;

        if (FAILED(CoCreateInstance(CLSID_FilterGraph, nullptr, CLSCTX_INPROC_SERVER,
                                    IID_PPV_ARGS(&graph))) ||
            !graph)
            break;
        if (FAILED(CoCreateInstance(CLSID_CaptureGraphBuilder2, nullptr, CLSCTX_INPROC_SERVER,
                                    IID_PPV_ARGS(&builder))) ||
            !builder)
            break;
        builder->SetFiltergraph(graph);
        graph->AddFilter(cam, L"Camera");

        if (FAILED(builder->FindPin(cam, PINDIR_OUTPUT, &PIN_CATEGORY_CAPTURE, &MEDIATYPE_Video, TRUE,
                                    0, &pin)) ||
            !pin) {
            if (FAILED(builder->FindPin(cam, PINDIR_OUTPUT, nullptr, &MEDIATYPE_Video, TRUE, 0,
                                        &pin)) ||
                !pin)
                break;
        }
        if (FAILED(pin->QueryInterface(IID_PPV_ARGS(&config))) || !config) break;

        int count = 0, size = 0;
        if (FAILED(config->GetNumberOfCapabilities(&count, &size))) break;

        for (int i = 0; i < count; ++i) {
            BYTE* caps = new (std::nothrow) BYTE[size > 0 ? size : 1];
            if (!caps) break;
            AM_MEDIA_TYPE* pmt = nullptr;
            if (SUCCEEDED(config->GetStreamCaps(i, &pmt, caps)) && pmt) {
                if (pmt->pbFormat && pmt->formattype == FORMAT_VideoInfo) {
                    const VIDEOINFOHEADER* vih = (const VIDEOINFOHEADER*)pmt->pbFormat;
                    const int w = (int)vih->bmiHeader.biWidth;
                    const int h = std::abs((int)vih->bmiHeader.biHeight);
                    const int fps = ReadFps(vih);
                    const CaptureFormat fmt = FormatFromSubtype(pmt->subtype);
                    auto it = std::find_if(out.begin(), out.end(), [&](const NativeFormat& n) {
                        return n.width == w && n.height == h;
                    });
                    if (it == out.end()) {
                        NativeFormat n;
                        n.width = w;
                        n.height = h;
                        if (fps > 0) n.fps.push_back(fps);
                        if (fmt != CaptureFormat::Auto) n.formats.push_back(fmt);
                        out.push_back(n);
                    } else {
                        if (fps > 0 &&
                            std::find(it->fps.begin(), it->fps.end(), fps) == it->fps.end())
                            it->fps.push_back(fps);
                        if (fmt != CaptureFormat::Auto &&
                            std::find(it->formats.begin(), it->formats.end(), fmt) ==
                                it->formats.end())
                            it->formats.push_back(fmt);
                    }
                }
                if (pmt->pbFormat) CoTaskMemFree(pmt->pbFormat);
                CoTaskMemFree(pmt);
            }
            delete[] caps;
        }

        for (NativeFormat& n : out) {
            std::sort(n.fps.begin(), n.fps.end());
            std::sort(n.formats.begin(), n.formats.end(),
                      [](CaptureFormat a, CaptureFormat b) { return (int)a < (int)b; });
        }
        std::sort(out.begin(), out.end(), [](const NativeFormat& a, const NativeFormat& b) {
            if (a.width != b.width) return a.width > b.width;
            return a.height > b.height;
        });
    } while (false);

    if (config) config->Release();
    if (pin) pin->Release();
    if (builder) builder->Release();
    if (graph) graph->Release();
    if (cam) cam->Release();
    if (mon) mon->Release();
    if (enumMon) enumMon->Release();
    if (devEnum) devEnum->Release();
    if (uninit) CoUninitialize();
    return (int)out.size();
}

int DShowCapture::EnumerateFormats(std::vector<NativeFormat>& out) const {
    (void)out;
    return 0;  // use the static form with a device index
}

CaptureConfig DShowCapture::Recommend(const std::vector<NativeFormat>& formats) {
    return RecommendCaptureConfig(formats);
}

// ------------------------------------------------------------------
bool DShowCapture::Start(int deviceIndex, int reqWidth, int reqHeight, int reqFps,
                         FrameCallback callback) {
    CaptureConfig cfg;
    cfg.width = reqWidth;
    cfg.height = reqHeight;
    cfg.fps = reqFps;
    return Start(deviceIndex, cfg, std::move(callback));
}

bool DShowCapture::Start(int deviceIndex, const CaptureConfig& cfg, FrameCallback callback) {
    Stop();
    Impl& d = *impl_;

    const HRESULT co = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    d.comInitialised = SUCCEEDED(co);
    d.gotFirstFrame.store(false);
    {
        std::lock_guard<std::mutex> lock(d.readyMtx);
        d.ready = false;
        d.failed = false;
        d.lastError.clear();
    }
    {
        std::lock_guard<std::mutex> lock(d.mtx);
        d.callback = std::move(callback);
    }

    ICreateDevEnum* devEnum = nullptr;
    IEnumMoniker* enumMon = nullptr;
    IMoniker* mon = nullptr;

    do {
        if (FAILED(CoCreateInstance(CLSID_SystemDeviceEnum, nullptr, CLSCTX_INPROC_SERVER,
                                    IID_PPV_ARGS(&devEnum))) ||
            !devEnum) {
            d.SetError("CoCreateInstance(SystemDeviceEnum) failed");
            break;
        }
        if (FAILED(devEnum->CreateClassEnumerator(CLSID_VideoInputDeviceCategory, &enumMon, 0)) ||
            !enumMon) {
            d.SetError("no video capture devices");
            break;
        }
        for (int i = 0; i <= deviceIndex; ++i) {
            if (mon) {
                mon->Release();
                mon = nullptr;
            }
            if (enumMon->Next(1, &mon, nullptr) != S_OK) break;
        }
        if (!mon) {
            d.SetError("camera index out of range");
            break;
        }

        const auto device = ReadDevice(mon);
        d.deviceName = device.name;
        if (!cfg.expected.name.empty() && !SameCaptureDevice(cfg.expected, device)) {
            d.SetError("DirectShow device changed or cannot be identified");
            break;
        }

        if (FAILED(mon->BindToObject(nullptr, nullptr, IID_PPV_ARGS(&d.cam))) || !d.cam) {
            d.SetError("cannot open camera filter");
            break;
        }

        if (FAILED(CoCreateInstance(CLSID_FilterGraph, nullptr, CLSCTX_INPROC_SERVER,
                                    IID_PPV_ARGS(&d.graph))) ||
            !d.graph) {
            d.SetError("cannot create filter graph");
            break;
        }
        if (FAILED(CoCreateInstance(CLSID_CaptureGraphBuilder2, nullptr, CLSCTX_INPROC_SERVER,
                                    IID_PPV_ARGS(&d.builder))) ||
            !d.builder) {
            d.SetError("cannot create capture graph builder");
            break;
        }
        d.builder->SetFiltergraph(d.graph);
        if (FAILED(d.graph->QueryInterface(IID_PPV_ARGS(&d.control))) || !d.control) {
            d.SetError("no IMediaControl");
            break;
        }
        if (FAILED(d.graph->AddFilter(d.cam, L"Camera"))) {
            d.SetError("cannot add camera filter");
            break;
        }

        // Pick best matching capture pin format (preferring requested size/MJPEG,
        // else 720p) unless explicitly disabled via BEAUTY_DSHOW_NO_SETFORMAT.
        CaptureFormat chosenFormat = CaptureFormat::Auto;
        if (getenv("BEAUTY_DSHOW_NO_SETFORMAT") == nullptr) {
            IPin* pin = nullptr;
            HRESULT hrPin = d.builder->FindPin(d.cam, PINDIR_OUTPUT, &PIN_CATEGORY_CAPTURE,
                                               &MEDIATYPE_Video, TRUE, 0, &pin);
            if (FAILED(hrPin) || !pin) {
                hrPin = d.builder->FindPin(d.cam, PINDIR_OUTPUT, nullptr, &MEDIATYPE_Video, TRUE,
                                           0, &pin);
            }
            if (SUCCEEDED(hrPin) && pin) {
                IAMStreamConfig* sc = nullptr;
                if (SUCCEEDED(pin->QueryInterface(IID_PPV_ARGS(&sc))) && sc) {
                    int count = 0, size = 0;
                    if (SUCCEEDED(sc->GetNumberOfCapabilities(&count, &size)) && count > 0) {
                        int bestIdx = -1;
                        long long bestScore = -1;
                        CaptureFormat bestFmt = CaptureFormat::Auto;
                        int bestW = 0, bestH = 0, bestFps = 0;
                        for (int i = 0; i < count; ++i) {
                            BYTE* caps = new (std::nothrow) BYTE[size > 0 ? size : 1];
                            if (!caps) break;
                            AM_MEDIA_TYPE* pmt = nullptr;
                            if (SUCCEEDED(sc->GetStreamCaps(i, &pmt, caps)) && pmt) {
                                if (pmt->pbFormat && pmt->formattype == FORMAT_VideoInfo) {
                                    const VIDEOINFOHEADER* vih = (const VIDEOINFOHEADER*)pmt->pbFormat;
                                    const int w = (int)vih->bmiHeader.biWidth;
                                    const int h = std::abs((int)vih->bmiHeader.biHeight);
                                    const int fps = ReadFps(vih);
                                    const CaptureFormat f = FormatFromSubtype(pmt->subtype);
                                    if (f != CaptureFormat::Auto && w >= 640 && h >= 360 && fps >= 15) {
                                        long long score = 0;
                                        if (w == cfg.width && h == cfg.height) score += 1000000;
                                        else if (w == 1280 && h == 720) score += 500000;
                                        else if (w <= cfg.width && h <= cfg.height) score += 200000;
                                        if (fps >= 28) score += 100000;
                                        else score += fps * 1000;
                                        if (f == CaptureFormat::Mjpeg) score += 40000;
                                        else if (f == CaptureFormat::Nv12) score += 30000;
                                        else if (f == CaptureFormat::Yuy2) score += 20000;
                                        if (score > bestScore) {
                                            bestScore = score;
                                            bestIdx = i;
                                            bestFmt = f;
                                            bestW = w;
                                            bestH = h;
                                            bestFps = fps;
                                        }
                                    }
                                }
                                if (pmt->pbFormat) CoTaskMemFree(pmt->pbFormat);
                                CoTaskMemFree(pmt);
                            }
                            delete[] caps;
                        }
                        if (bestIdx >= 0) {
                            BYTE* caps = new (std::nothrow) BYTE[size > 0 ? size : 1];
                            if (caps) {
                                AM_MEDIA_TYPE* pmt = nullptr;
                                if (SUCCEEDED(sc->GetStreamCaps(bestIdx, &pmt, caps)) && pmt) {
                                    if (sc->SetFormat(pmt) == S_OK) {
                                        chosenFormat = bestFmt;
                                        d.applied.width = bestW;
                                        d.applied.height = bestH;
                                        d.applied.fpsNum = bestFps;
                                    }
                                    if (pmt->pbFormat) CoTaskMemFree(pmt->pbFormat);
                                    CoTaskMemFree(pmt);
                                }
                                delete[] caps;
                            }
                        }
                    }
                    sc->Release();
                }
                pin->Release();
            }
        }

        if (FAILED(CoCreateInstance(CLSID_SampleGrabber, nullptr, CLSCTX_INPROC_SERVER,
                                    IID_PPV_ARGS(&d.grabber))) ||
            !d.grabber) {
            d.SetError("SampleGrabber unavailable");
            break;
        }
        if (FAILED(d.grabber->QueryInterface(IID_ISampleGrabber, (void**)&d.sg)) || !d.sg) {
            d.SetError("ISampleGrabber unavailable");
            break;
        }
        if (FAILED(d.graph->AddFilter(d.grabber, L"Grabber"))) {
            d.SetError("cannot add grabber");
            break;
        }

        AM_MEDIA_TYPE mt = {};
        mt.majortype = MEDIATYPE_Video;
        // Connect in the camera's native uncompressed format (NV12/IYUV/YUY2/RGB24/RGB32)
        // when possible so DirectShow does not insert broken Color Space Converter chains
        // (OBS Virtual Camera NV12 -> RGB32 via CSC delivers 0 frames on Windows 10/11).
        // If the camera outputs MJPG/unknown, force RGB32 so MJPEG Decompressor decodes it.
        const bool preferNative = (chosenFormat == CaptureFormat::Nv12 ||
                                   chosenFormat == CaptureFormat::Yuy2 ||
                                   chosenFormat == CaptureFormat::Rgb32);
        if (!preferNative) {
            mt.subtype = MEDIASUBTYPE_RGB32;
            mt.formattype = FORMAT_VideoInfo;
        }
        d.sg->SetMediaType(&mt);
        d.sg->SetBufferSamples(FALSE);

        if (FAILED(CoCreateInstance(CLSID_NullRenderer, nullptr, CLSCTX_INPROC_SERVER,
                                    IID_PPV_ARGS(&d.nullRenderer))) ||
            !d.nullRenderer) {
            d.SetError("NullRenderer unavailable");
            break;
        }
        d.graph->AddFilter(d.nullRenderer, L"Null");

        HRESULT hr = d.builder->RenderStream(nullptr, &MEDIATYPE_Video, d.cam,
                                             d.grabber, d.nullRenderer);
        if (FAILED(hr)) {
            hr = d.builder->RenderStream(&PIN_CATEGORY_CAPTURE, &MEDIATYPE_Video, d.cam,
                                         d.grabber, d.nullRenderer);
        }
        if (FAILED(hr)) {
            d.SetError("RenderStream failed " + HrText(hr));
            break;
        }

        AM_MEDIA_TYPE conn = {};
        if (SUCCEEDED(d.sg->GetConnectedMediaType(&conn))) {
            DShowPixelKind pk = DShowPixelKind::Rgb32;
            if (!PixelKindFromSubtype(conn.subtype, pk)) {
                // Unexpected compressed subtype negotiated under unconstrained connect;
                // fall back to RGB32 via a clean graph rebuild? Keep safe guard.
                pk = DShowPixelKind::Rgb32;
            }
            d.pixelKind.store((int)pk);
            if (conn.pbFormat && conn.formattype == FORMAT_VideoInfo) {
                const VIDEOINFOHEADER* vih = (const VIDEOINFOHEADER*)conn.pbFormat;
                const int rawH = (int)vih->bmiHeader.biHeight;
                d.bottomUp.store(rawH >= 0);
                d.width.store((int)vih->bmiHeader.biWidth);
                d.height.store(std::abs(rawH));
                d.applied.width = (int)vih->bmiHeader.biWidth;
                d.applied.height = std::abs(rawH);
                d.applied.fpsNum = ReadFps(vih) > 0 ? ReadFps(vih) : cfg.fps;
                d.applied.fpsDen = 1;
            } else if (conn.pbFormat && conn.formattype == FORMAT_VideoInfo2) {
                const VIDEOINFOHEADER2* vih2 = (const VIDEOINFOHEADER2*)conn.pbFormat;
                const int rawH = (int)vih2->bmiHeader.biHeight;
                d.bottomUp.store(rawH >= 0);
                d.width.store((int)vih2->bmiHeader.biWidth);
                d.height.store(std::abs(rawH));
                d.applied.width = (int)vih2->bmiHeader.biWidth;
                d.applied.height = std::abs(rawH);
                const int fps2 = vih2->AvgTimePerFrame
                                     ? (int)(10000000.0 / (double)vih2->AvgTimePerFrame)
                                     : 0;
                d.applied.fpsNum = fps2 > 0 ? fps2 : cfg.fps;
                d.applied.fpsDen = 1;
            }
            if (conn.pbFormat) CoTaskMemFree(conn.pbFormat);
        }
        if (d.width.load() <= 0 || d.height.load() <= 0) {
            d.width.store(cfg.width);
            d.height.store(cfg.height);
            d.applied.width = cfg.width;
            d.applied.height = cfg.height;
        }
        d.applied.format =
            chosenFormat == CaptureFormat::Auto ? CaptureFormat::Mjpeg : chosenFormat;
        d.applied.note = "dshow";
        d.applied.fellBack =
            (d.applied.width != cfg.width) || (d.applied.height != cfg.height);

        // Hardware controls: filter or capture pin, whichever exposes them.
        {
            IPin* pin = nullptr;
            const bool skipProps = getenv("BEAUTY_VCAM_NO_PROPS") != nullptr;
            if (SUCCEEDED(d.builder->FindPin(d.cam, PINDIR_OUTPUT, &PIN_CATEGORY_CAPTURE,
                                             &MEDIATYPE_Video, TRUE, 0, &pin)) &&
                pin) {
                if (!skipProps) {
                    d.props.reset(new CameraProps());
                    if (!d.props->Attach(d.cam, pin)) {
                        printf("[CAM][WARN] DShow: no hardware control interface\n");
                        fflush(stdout);
                    }
                }
                pin->Release();
            } else if (!skipProps) {
                d.props.reset(new CameraProps());
                d.props->Attach(d.cam, nullptr);
            }
        }

        hr = d.sg->SetCallback(static_cast<ISampleGrabberCBX*>(&d), 1);  // 1 = BufferCB
        if (FAILED(hr)) {
            d.SetError("SetCallback failed " + HrText(hr));
            break;
        }

        // Disable reference-clock pacing on NullRenderer so live virtual cameras
        // (OBS Virtual Camera, YY, WebcastMate, etc.) deliver every frame at full
        // native FPS instead of stalling on timestamp epoch mismatches.
        {
            IMediaFilter* mf = nullptr;
            if (SUCCEEDED(d.graph->QueryInterface(IID_PPV_ARGS(&mf))) && mf) {
                mf->SetSyncSource(nullptr);
                mf->Release();
            }
        }

        d.running.store(true);
        hr = d.control->Run();
        if (FAILED(hr)) {
            d.running.store(false);
            d.SetError("graph Run failed " + HrText(hr));
            break;
        }
        {
            std::lock_guard<std::mutex> lock(d.readyMtx);
            d.ready = true;
        }
        d.readyCv.notify_all();

        if (mon) mon->Release();
        if (enumMon) enumMon->Release();
        if (devEnum) devEnum->Release();
        return true;
    } while (false);

    if (mon) mon->Release();
    if (enumMon) enumMon->Release();
    if (devEnum) devEnum->Release();
    d.ReleaseGraph();
    {
        std::lock_guard<std::mutex> lock(d.readyMtx);
        d.failed = true;
    }
    d.readyCv.notify_all();
    if (d.comInitialised) {
        CoUninitialize();
        d.comInitialised = false;
    }
    return false;
}

bool DShowCapture::WaitReady(int timeoutMs) {
    std::unique_lock<std::mutex> lock(impl_->readyMtx);
    auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
    impl_->readyCv.wait_until(lock, deadline,
                              [this] { return impl_->gotFirstFrame.load() || impl_->failed; });
    if (!impl_->gotFirstFrame.load() && impl_->ready) {
        impl_->lastError = "DirectShow graph running but no video frames arrived";
    }
    return impl_->ready && impl_->gotFirstFrame.load();
}

bool DShowCapture::IsStreaming() const {
    return impl_->running.load();
}

void DShowCapture::Stop() {
    Impl& d = *impl_;
    d.running.store(false);
    // Wait for any in-flight callback before releasing the graph or returning.
    {
        std::lock_guard<std::mutex> lock(d.mtx);
        d.callback = {};
    }
    if (d.graph || d.cam) d.ReleaseGraph();
    {
        std::lock_guard<std::mutex> lock(d.readyMtx);
        d.ready = false;
        d.failed = false;
    }
    if (d.comInitialised) {
        CoUninitialize();
        d.comInitialised = false;
    }
}

int DShowCapture::Width() const {
    return impl_->width.load();
}
int DShowCapture::Height() const {
    return impl_->height.load();
}
const std::string& DShowCapture::DeviceName() const {
    return impl_->deviceName;
}
const std::string& DShowCapture::LastError() const {
    return impl_->lastError;
}
CameraProps* DShowCapture::Props() {
    return impl_->props.get();
}
const AppliedCapture& DShowCapture::Applied() const {
    return impl_->applied;
}

// ------------------------------------------------------------------
// Diagnostic raw probe: exactly the minimal graph that measured 30 fps on this
// camera. If this is fast inside beauty_vcam.exe while DShowCapture is slow,
// the difference is in the wrapper, not the process.
// ------------------------------------------------------------------
namespace {
struct RawCb : public ISampleGrabberCBX {
    std::vector<double>* deltas = nullptr;
    double* last = nullptr;
    LARGE_INTEGER* freq = nullptr;

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (riid == IID_IUnknown) {
            *ppv = static_cast<ISampleGrabberCBX*>(this);
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return 2; }
    ULONG STDMETHODCALLTYPE Release() override { return 1; }
    HRESULT STDMETHODCALLTYPE SampleCB(double, IMediaSample*) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE BufferCB(double, BYTE*, long) override {
        LARGE_INTEGER pc;
        QueryPerformanceCounter(&pc);
        const double now = (double)pc.QuadPart * 1000.0 / (double)freq->QuadPart;
        if (*last > 0 && deltas->size() < 24) deltas->push_back(now - *last);
        *last = now;
        return S_OK;
    }
};
}  // namespace

int DShowRawProbe(int deviceIndex, int seconds) {
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    ICreateDevEnum* devEnum = nullptr;
    CoCreateInstance(CLSID_SystemDeviceEnum, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&devEnum));
    IEnumMoniker* enumMon = nullptr;
    devEnum->CreateClassEnumerator(CLSID_VideoInputDeviceCategory, &enumMon, 0);
    IMoniker* mon = nullptr;
    for (int i = 0; i <= deviceIndex; ++i) {
        if (mon) {
            mon->Release();
            mon = nullptr;
        }
        if (!enumMon || enumMon->Next(1, &mon, nullptr) != S_OK) break;
    }
    if (!mon) return 2;

    IBaseFilter* cam = nullptr;
    mon->BindToObject(nullptr, nullptr, IID_PPV_ARGS(&cam));
    mon->Release();
    if (enumMon) enumMon->Release();
    if (devEnum) devEnum->Release();
    if (!cam) return 3;

    IGraphBuilder* graph = nullptr;
    CoCreateInstance(CLSID_FilterGraph, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&graph));
    ICaptureGraphBuilder2* builder = nullptr;
    CoCreateInstance(CLSID_CaptureGraphBuilder2, nullptr, CLSCTX_INPROC_SERVER,
                     IID_PPV_ARGS(&builder));
    IMediaControl* control = nullptr;
    graph->QueryInterface(IID_PPV_ARGS(&control));
    builder->SetFiltergraph(graph);
    graph->AddFilter(cam, L"Camera");

    IBaseFilter* grabber = nullptr;
    CoCreateInstance(CLSID_SampleGrabber, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&grabber));
    ISampleGrabberX* sg = nullptr;
    grabber->QueryInterface(IID_ISampleGrabber, (void**)&sg);
    graph->AddFilter(grabber, L"Grabber");

    AM_MEDIA_TYPE mt = {};
    mt.majortype = MEDIATYPE_Video;
    mt.subtype = MEDIASUBTYPE_RGB32;
    mt.formattype = FORMAT_VideoInfo;
    sg->SetMediaType(&mt);
    sg->SetBufferSamples(FALSE);

    IBaseFilter* nullR = nullptr;
    CoCreateInstance(CLSID_NullRenderer, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&nullR));
    graph->AddFilter(nullR, L"Null");

    HRESULT hr = builder->RenderStream(&PIN_CATEGORY_CAPTURE, &MEDIATYPE_Video, cam, grabber, nullR);
    printf("[raw] RenderStream hr=0x%08lX\n", (unsigned long)hr);
    if (FAILED(hr)) return 4;

    AM_MEDIA_TYPE conn = {};
    if (SUCCEEDED(sg->GetConnectedMediaType(&conn)) && conn.pbFormat) {
        const VIDEOINFOHEADER* vih = (const VIDEOINFOHEADER*)conn.pbFormat;
        printf("[raw] connected %ldx%ld %.1f fps\n", vih->bmiHeader.biWidth,
               vih->bmiHeader.biHeight, vih->AvgTimePerFrame ? 1e7 / vih->AvgTimePerFrame : 0.0);
        CoTaskMemFree(conn.pbFormat);
    }

    std::vector<double> deltas;
    double last = -1;
    LARGE_INTEGER freq;
    QueryPerformanceFrequency(&freq);
    RawCb cb;
    cb.deltas = &deltas;
    cb.last = &last;
    cb.freq = &freq;
    sg->SetCallback(reinterpret_cast<IUnknown*>(static_cast<ISampleGrabberCBX*>(&cb)), 1);

    control->Run();
    Sleep((DWORD)seconds * 1000);
    control->Stop();

    printf("[raw] deltas(ms):");
    for (double v : deltas) printf(" %.0f", v);
    printf("\n");
    fflush(stdout);

    sg->SetCallback(nullptr, 0);
    sg->Release();
    grabber->Release();
    nullR->Release();
    control->Release();
    builder->Release();
    graph->Release();
    cam->Release();
    CoUninitialize();
    return deltas.empty() ? 5 : 0;
}