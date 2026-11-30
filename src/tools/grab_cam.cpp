// ------------------------------------------------------------------
// grab_cam.cpp - pull one frame OUT of "DirectShow Softcam" and save a BMP.
//
// This is the loop-back proof for stage 3: beauty_vcam publishes frames,
// this tool consumes them through a real DirectShow graph, so the BMP is
// exactly what a 3rd-party camera application would receive.
//
// Usage: grab_cam.exe <out.bmp> [waitMs] [width] [height]
// ------------------------------------------------------------------
#define NOMINMAX
#include <windows.h>
#include <dshow.h>
#include <stdio.h>
#include <stdlib.h>
#include <vector>

// {AEF3B972-5FA5-4647-9571-358EB472BC9E}
static const CLSID CLSID_SoftcamFilter = {
    0xaef3b972, 0x5fa5, 0x4647, {0x95, 0x71, 0x35, 0x8e, 0xb4, 0x72, 0xbc, 0x9e}};
// {C1F400A0-3F08-11D3-9F0B-006008039E37}
static const CLSID CLSID_SampleGrabber = {
    0xc1f400a0, 0x3f08, 0x11d3, {0x9f, 0x0b, 0x00, 0x60, 0x08, 0x03, 0x9e, 0x37}};
// {C1F400A4-3F08-11D3-9F0B-006008039E37}
static const CLSID CLSID_NullRenderer = {
    0xc1f400a4, 0x3f08, 0x11d3, {0x9f, 0x0b, 0x00, 0x60, 0x08, 0x03, 0x9e, 0x37}};
// {6B652FFF-11FE-4FCE-92AD-0266B5D7C78F}
static const IID IID_ISampleGrabber2 = {
    0x6b652fff, 0x11fe, 0x4fce, {0x92, 0xad, 0x02, 0x66, 0xb5, 0xd7, 0xc7, 0x8f}};

// Minimal ISampleGrabber declaration (qedit.h is gone from modern SDKs).
struct ISampleGrabberX : public IUnknown {
    virtual HRESULT STDMETHODCALLTYPE SetOneShot(BOOL oneShot) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetMediaType(const AM_MEDIA_TYPE* pmt) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetConnectedMediaType(AM_MEDIA_TYPE* pmt) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetBufferSamples(BOOL bufferThem) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetCurrentBuffer(long* pcb, long* pb) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetCurrentSample(IMediaSample** ppSample) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetCallback(IUnknown* cb, long which) = 0;
};

static IPin* FirstPin(IBaseFilter* filter, PIN_DIRECTION dir) {
    IEnumPins* pins = nullptr;
    if (FAILED(filter->EnumPins(&pins)) || !pins) return nullptr;
    IPin* pin = nullptr;
    IPin* found = nullptr;
    while (pins->Next(1, &pin, nullptr) == S_OK) {
        PIN_DIRECTION d;
        pin->QueryDirection(&d);
        if (d == dir) {
            found = pin;
            break;
        }
        pin->Release();
        pin = nullptr;
    }
    pins->Release();
    return found;
}

static bool SaveBmp(const char* path, const std::vector<uint8_t>& rgb, int w, int h) {
    const uint32_t pixelBytes = (uint32_t)rgb.size();
    const uint32_t rowBytes = (uint32_t)w * 3;
    const uint32_t pad = (4 - (rowBytes % 4)) % 4;
    const uint32_t outRow = rowBytes + pad;
    const uint32_t dataBytes = outRow * (uint32_t)h;
    const uint32_t fileSize = 54 + dataBytes;

    uint8_t hdr[54] = {};
    hdr[0] = 'B';
    hdr[1] = 'M';
    memcpy(hdr + 2, &fileSize, 4);
    const uint32_t off = 54;
    memcpy(hdr + 10, &off, 4);
    const uint32_t dib = 40;
    memcpy(hdr + 14, &dib, 4);
    memcpy(hdr + 18, &w, 4);
    memcpy(hdr + 22, &h, 4);
    const uint16_t planes = 1;
    memcpy(hdr + 26, &planes, 2);
    const uint16_t bpp = 24;
    memcpy(hdr + 28, &bpp, 2);
    memcpy(hdr + 34, &dataBytes, 4);

    FILE* f = nullptr;
    if (fopen_s(&f, path, "wb") != 0 || !f) return false;
    fwrite(hdr, 1, 54, f);

    // DShow RGB24 samples are bottom-up DIBs, which is what BMP wants
    std::vector<uint8_t> row(outRow, 0);
    for (int y = 0; y < h; ++y) {
        memcpy(row.data(), rgb.data() + (size_t)y * rowBytes, rowBytes);
        fwrite(row.data(), 1, outRow, f);
    }
    fclose(f);
    return true;
}

int main(int argc, char** argv) {
    const char* out = (argc > 1) ? argv[1] : "grab.bmp";
    const int waitMs = (argc > 2) ? atoi(argv[2]) : 1500;
    const int width = (argc > 3) ? atoi(argv[3]) : 1280;
    const int height = (argc > 4) ? atoi(argv[4]) : 720;

    HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    if (FAILED(hr) && hr != RPC_E_CHANGED_MODE) {
        printf("[grab] CoInitializeEx failed 0x%08lX\n", (unsigned long)hr);
        return 2;
    }

    IGraphBuilder* graph = nullptr;
    ICaptureGraphBuilder2* builder = nullptr;
    IBaseFilter* source = nullptr;
    IBaseFilter* grabber = nullptr;
    IBaseFilter* nullRenderer = nullptr;
    ISampleGrabberX* sg = nullptr;
    IMediaControl* control = nullptr;
    int rc = 1;

    do {
        hr = CoCreateInstance(CLSID_FilterGraph, nullptr, CLSCTX_INPROC_SERVER,
                              IID_IGraphBuilder, (void**)&graph);
        if (FAILED(hr)) { printf("[grab] FilterGraph failed 0x%08lX\n", (unsigned long)hr); break; }

        hr = CoCreateInstance(CLSID_CaptureGraphBuilder2, nullptr, CLSCTX_INPROC_SERVER,
                              IID_ICaptureGraphBuilder2, (void**)&builder);
        if (FAILED(hr)) { printf("[grab] CaptureGraphBuilder2 failed 0x%08lX\n", (unsigned long)hr); break; }
        builder->SetFiltergraph(graph);

        hr = CoCreateInstance(CLSID_SoftcamFilter, nullptr, CLSCTX_INPROC_SERVER,
                              IID_IBaseFilter, (void**)&source);
        if (FAILED(hr)) {
            printf("[grab] cannot create 'DirectShow Softcam' 0x%08lX (registered? sender running?)\n",
                   (unsigned long)hr);
            break;
        }
        graph->AddFilter(source, L"Softcam");

        hr = CoCreateInstance(CLSID_SampleGrabber, nullptr, CLSCTX_INPROC_SERVER,
                              IID_IBaseFilter, (void**)&grabber);
        if (FAILED(hr)) { printf("[grab] SampleGrabber unavailable 0x%08lX\n", (unsigned long)hr); break; }
        graph->AddFilter(grabber, L"Grabber");

        hr = grabber->QueryInterface(IID_ISampleGrabber2, (void**)&sg);
        if (FAILED(hr) || !sg) { printf("[grab] ISampleGrabber QI failed 0x%08lX\n", (unsigned long)hr); break; }

        AM_MEDIA_TYPE mt = {};
        mt.majortype = MEDIATYPE_Video;
        mt.subtype = MEDIASUBTYPE_RGB24;
        mt.formattype = FORMAT_VideoInfo;
        mt.bFixedSizeSamples = TRUE;
        mt.bTemporalCompression = FALSE;
        mt.lSampleSize = (ULONG)width * height * 3;
        mt.cbFormat = sizeof(VIDEOINFOHEADER);
        auto* vih = (VIDEOINFOHEADER*)CoTaskMemAlloc(sizeof(VIDEOINFOHEADER));
        ZeroMemory(vih, sizeof(VIDEOINFOHEADER));
        vih->bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        vih->bmiHeader.biWidth = width;
        vih->bmiHeader.biHeight = height;
        vih->bmiHeader.biPlanes = 1;
        vih->bmiHeader.biBitCount = 24;
        vih->bmiHeader.biCompression = BI_RGB;
        vih->bmiHeader.biSizeImage = (DWORD)(width * height * 3);
        mt.pbFormat = (BYTE*)vih;
        sg->SetMediaType(&mt);
        sg->SetBufferSamples(TRUE);
        sg->SetOneShot(FALSE);

        hr = CoCreateInstance(CLSID_NullRenderer, nullptr, CLSCTX_INPROC_SERVER,
                              IID_IBaseFilter, (void**)&nullRenderer);
        if (FAILED(hr)) { printf("[grab] NullRenderer unavailable 0x%08lX\n", (unsigned long)hr); break; }
        graph->AddFilter(nullRenderer, L"Null");

        IPin* srcOut = FirstPin(source, PINDIR_OUTPUT);
        IPin* grabIn = FirstPin(grabber, PINDIR_INPUT);
        if (!srcOut || !grabIn) { printf("[grab] pin lookup failed\n"); break; }
        hr = graph->Connect(srcOut, grabIn);
        srcOut->Release();
        grabIn->Release();
        if (FAILED(hr)) { printf("[grab] connect source->grabber failed 0x%08lX\n", (unsigned long)hr); break; }

        IPin* grabOut = FirstPin(grabber, PINDIR_OUTPUT);
        IPin* nullIn = FirstPin(nullRenderer, PINDIR_INPUT);
        if (!grabOut || !nullIn) { printf("[grab] renderer pin lookup failed\n"); break; }
        hr = graph->Connect(grabOut, nullIn);
        grabOut->Release();
        nullIn->Release();
        if (FAILED(hr)) { printf("[grab] connect grabber->null failed 0x%08lX\n", (unsigned long)hr); break; }

        graph->QueryInterface(IID_IMediaControl, (void**)&control);
        if (!control) { printf("[grab] no IMediaControl\n"); break; }
        hr = control->Run();
        if (FAILED(hr)) { printf("[grab] Run failed 0x%08lX\n", (unsigned long)hr); break; }

        printf("[grab] graph running, waiting %d ms for frames...\n", waitMs);
        fflush(stdout);
        Sleep(waitMs);

        long size = 0;
        sg->GetCurrentBuffer(&size, nullptr);
        if (size <= 0) {
            printf("[grab] no frame received (is beauty_vcam pushing?)\n");
            break;
        }
        std::vector<uint8_t> buf((size_t)size);
        sg->GetCurrentBuffer(&size, (long*)buf.data());
        printf("[grab] got frame: %ld bytes (%dx%d RGB24)\n", size, width, height);

        if (SaveBmp(out, buf, width, height)) {
            printf("[grab] saved %s\n", out);
            rc = 0;
        }
        break;
    } while (false);

    if (control) {
        control->Stop();
        control->Release();
    }
    if (sg) sg->Release();
    if (nullRenderer) nullRenderer->Release();
    if (grabber) grabber->Release();
    if (source) source->Release();
    if (builder) builder->Release();
    if (graph) graph->Release();
    CoUninitialize();
    return rc;
}