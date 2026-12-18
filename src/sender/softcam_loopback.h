// Independent, opt-in DirectShow diagnostic; never built into the application.
// Build from a separate directory in an x64 Developer Command Prompt. Set ROOT
// to the repo and SRC to either %ROOT%\src or a build-only copy of the old sink:
// cl /c /nologo /O2 /std:c++17 /utf-8 /EHsc /I%SRC% /I%ROOT%\src /I%ROOT%\build\softcam\include /DscSendFrame=ProbeSendFrame %SRC%\sender\softcam_sink.cc
// cl /nologo /O2 /std:c++17 /utf-8 /EHsc /I%SRC% /I%ROOT%\src /I%ROOT%\build\softcam\include /DSENDER_PROBE_LOOPBACK /Tp%ROOT%\src\sender_probe.inc softcam_sink.obj %ROOT%\build\softcam\lib\x64\softcam.lib ole32.lib strmiids.lib winmm.lib /Fe:receiver.exe
// Put the existing x64 softcam.dll beside receiver.exe. Close all senders and
// run receiver.exe --loopback 30 60. Uses the registered virtual CLSID only;
// no enumeration of physical devices, no registration, no speaker or display.
#pragma once
#include "precise_sleep.h"
#include <sender/softcam_sink.h>  // first /I path selects current or baseline API
#include <softcam/softcam.h>
#include <dshow.h>
#include <wrl/client.h>
#include <mmsystem.h>
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace softcam_loopback {
using Microsoft::WRL::ComPtr;
using Clock = std::chrono::steady_clock;
using Time = Clock::time_point;
constexpr int w = 1280, h = 720;
constexpr GUID cameraId = {0xaef3b972,0x5fa5,0x4647,{0x95,0x71,0x35,0x8e,0xb4,0x72,0xbc,0x9e}};
constexpr GUID grabId = {0xc1f400a0,0x3f08,0x11d3,{0x9f,0x0b,0x00,0x60,0x08,0x03,0x9e,0x37}};
constexpr GUID nullId = {0xc1f400a4,0x3f08,0x11d3,{0x9f,0x0b,0x00,0x60,0x08,0x03,0x9e,0x37}};

// Modern Windows SDKs no longer ship qedit.h.
struct __declspec(uuid("0579154A-2B53-4994-B0D0-E773148EFF85")) Callback : IUnknown {
    virtual HRESULT STDMETHODCALLTYPE SampleCB(double, IMediaSample*) = 0;
    virtual HRESULT STDMETHODCALLTYPE BufferCB(double, BYTE*, long) = 0;
};
struct __declspec(uuid("6B652FFF-11FE-4FCE-92AD-0266B5D7C78F")) Grabber : IUnknown {
    virtual HRESULT STDMETHODCALLTYPE SetOneShot(BOOL) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetMediaType(const AM_MEDIA_TYPE*) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetConnectedMediaType(AM_MEDIA_TYPE*) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetBufferSamples(BOOL) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetCurrentBuffer(long*, long*) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetCurrentSample(IMediaSample**) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetCallback(Callback*, long) = 0;
};

// Fixed storage before any thread starts. Producer, sender and graph each own
// disjoint fields. Only read the joined result after both workers have stopped.
struct Stamp {
    Time captured{}, sent{}, received{};
    ULONGLONG captureTick = 0, receiveTick = 0;
    unsigned sends = 0, receives = 0;
};
static std::vector<Stamp> stamps;
static unsigned Decode(const BYTE* p) {
    if (p[0] != 0xa7) return 0;  // startup / warm-up
    return unsigned(p[2]) | unsigned(p[1]) << 8;
}
struct Reader final : Callback {
    unsigned previous = 0, malformed = 0;
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID id, void** p) override {
        if (!p) return E_POINTER;
        *p = nullptr;
        if (id != IID_IUnknown && id != __uuidof(Callback)) return E_NOINTERFACE;
        *p = static_cast<Callback*>(this);
        AddRef();
        return S_OK;
    }
    // Stack owner outlives the entire graph, including teardown on early return.
    ULONG STDMETHODCALLTYPE AddRef() override { return 2; }
    ULONG STDMETHODCALLTYPE Release() override { return 1; }
    HRESULT STDMETHODCALLTYPE SampleCB(double, IMediaSample*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE BufferCB(double, BYTE* data, long length) override {
        const auto now = Clock::now();
        const auto tick = GetTickCount64();
        if (!data || length != w*h*3) { ++malformed; return S_OK; }
        const unsigned id = Decode(data + (h-1)*w*3);  // bottom-up RGB24 DIB
        if (!id && !previous) return S_OK;
        if (id < previous || id >= stamps.size()) { ++malformed; return S_OK; }
        previous = id;
        auto& s = stamps[id];
        if (!s.receives++) { s.received = now; s.receiveTick = tick; }
        return S_OK;
    }
};

static ComPtr<IPin> Pin(IBaseFilter* filter, PIN_DIRECTION wanted) {
    ComPtr<IEnumPins> it;
    if (FAILED(filter->EnumPins(&it))) return {};
    ComPtr<IPin> p;
    while (it->Next(1, p.ReleaseAndGetAddressOf(), nullptr) == S_OK) {
        PIN_DIRECTION dir;
        if (SUCCEEDED(p->QueryDirection(&dir)) && dir == wanted) return p;
    }
    return {};
}
static HRESULT Connect(IGraphBuilder* graph, IBaseFilter* from, IBaseFilter* to) {
    auto out = Pin(from, PINDIR_OUTPUT), in = Pin(to, PINDIR_INPUT);
    return out && in ? graph->ConnectDirect(out.Get(), in.Get(), nullptr) : E_FAIL;
}
static double Ms(Time a, Time b) { return std::chrono::duration<double,std::milli>(a-b).count(); }
static void Ranks(const char* label, std::vector<double>& v) {
    if (v.empty()) return;
    std::sort(v.begin(), v.end());
    printf(" %s=%.3f/%.3f", label, v[(v.size()-1)/2], v[(v.size()*95-1)/100]);
}
static int Report(bool connected, const Reader& reader, int fps, int seconds) {
    std::vector<double> capture, ticks, send, pushToSend;
    unsigned tx = 0, rx = 0, unmatched = 0;
    Time first{}, last{};
    double maxGap = 0;
    for (size_t id = 1; id < stamps.size(); ++id) {
        const auto& s = stamps[id];
        // Exclude trailing repeats after the test pattern has ended.
        tx += id + 1 == stamps.size() ? unsigned(s.sends != 0) : s.sends;
        rx += id + 1 == stamps.size() ? unsigned(s.receives != 0) : s.receives;
        if (s.sends) pushToSend.push_back(Ms(s.sent, s.captured));
        if (!s.receives) continue;
        if (!s.sends || s.sent > s.received || s.sent < s.captured) { ++unmatched; continue; }
        if (first == Time{}) first = s.received;
        else maxGap = std::max(maxGap, Ms(s.received, last));
        last = s.received;
        capture.push_back(Ms(s.received, s.captured));
        ticks.push_back(double(s.receiveTick - s.captureTick));
        send.push_back(Ms(s.received, s.sent));
    }
    const double effective = last > first ? (capture.size()-1)*1000.0/Ms(last,first) : 0;
    const bool ok = connected && !unmatched && !reader.malformed &&
                    capture.size() >= 0.9 * (stamps.size()-1) && effective >= 0.9 * fps;
    printf("[loopback] %s %dx%d %dfps %ds connected=%d pushed=%zu txFresh=%zu txTotal=%u "
           "rxFresh=%zu rxTotal=%u rxFps=%.2f rxRepeat=%.2f%% maxFreshGap=%.3fms malformed=%u unmatched=%u\n",
           ok ? "PASS" : "FAIL", w,h,fps,seconds,int(connected),stamps.size()-1,pushToSend.size(),tx,
           capture.size(),rx,effective,rx ? 100.0*(rx-capture.size())/rx : 0, maxGap,reader.malformed,unmatched);
    printf("[loopback] p50/p95(ms)");
    Ranks("beforePushToSend",pushToSend);
    Ranks("sendToFirstSample",send);
    Ranks("beforePushToFirstSample",capture);
    Ranks("tick64ToFirstSample",ticks);
    printf(" (synthetic capture; RGB24 sample callback, no display/audio/network)\n");
    return ok ? 0 : 1;
}

static int Run(int fps, int seconds) {
    stamps.resize(fps*seconds+2);
    SoftcamSink sink;
    std::string error;
    if (!sink.Start(w,h,fps,error)) { printf("FAIL: %s\n",error.c_str()); return 2; }
    Reader reader;
    ComPtr<IGraphBuilder> graph;
    ComPtr<IBaseFilter> cam, grab, target;
    ComPtr<Grabber> sg;
    ComPtr<IMediaControl> control;
    ComPtr<IMediaFilter> filter;
#define SC_CHECK(call) do { HRESULT hr_ = (call); if (FAILED(hr_)) { \
    printf("[loopback] FAIL %s: 0x%08lx\n", #call, (unsigned long)hr_); return 2; } } while (0)
    SC_CHECK(CoCreateInstance(CLSID_FilterGraph,nullptr,CLSCTX_INPROC_SERVER,IID_PPV_ARGS(&graph)));
    SC_CHECK(CoCreateInstance(cameraId,nullptr,CLSCTX_INPROC_SERVER,IID_PPV_ARGS(&cam)));
    SC_CHECK(CoCreateInstance(grabId,nullptr,CLSCTX_INPROC_SERVER,IID_PPV_ARGS(&grab)));
    SC_CHECK(CoCreateInstance(nullId,nullptr,CLSCTX_INPROC_SERVER,IID_PPV_ARGS(&target)));
    SC_CHECK(graph->AddFilter(cam.Get(),L"Softcam"));
    SC_CHECK(graph->AddFilter(grab.Get(),L"RGB24"));
    SC_CHECK(graph->AddFilter(target.Get(),L"Null"));
    SC_CHECK(grab.As(&sg));
    AM_MEDIA_TYPE type{};
    type.majortype = MEDIATYPE_Video;
    type.subtype = MEDIASUBTYPE_RGB24;
    type.formattype = FORMAT_VideoInfo;
    SC_CHECK(sg->SetMediaType(&type));
    SC_CHECK(Connect(graph.Get(),cam.Get(),grab.Get()));
    SC_CHECK(Connect(graph.Get(),grab.Get(),target.Get()));
    SC_CHECK(sg->SetCallback(&reader,1));
    SC_CHECK(graph.As(&filter));
    SC_CHECK(filter->SetSyncSource(nullptr));  // raw delivery, no presentation clock
    SC_CHECK(graph.As(&control));
    std::vector<uint8_t> rgba(w*h*4,32);
    sink.Push(rgba.data(),w,h);
    SC_CHECK(control->Run());
    precise::SleepMs(500);
    const auto start = Clock::now();
    for (size_t id=1; id<stamps.size(); ++id) {
        precise::SleepUntil(start + std::chrono::nanoseconds((id-1)*1000000000LL/fps));
        rgba[0] = BYTE(id); rgba[1] = BYTE(id>>8); rgba[2] = 0xa7;
        stamps[id].captureTick = GetTickCount64();
        stamps[id].captured = Clock::now();
        sink.Push(rgba.data(),w,h);
    }
    precise::SleepMs(250);
    const bool connected = sink.IsConnected();
    SC_CHECK(control->Stop());
    SC_CHECK(sg->SetCallback(nullptr,1));
    sink.Stop();
    return Report(connected,reader,fps,seconds);
#undef SC_CHECK
}
}  // namespace softcam_loopback

// Only the sink translation unit renames scSendFrame during the standalone
// build. Record the entry time, then forward every call to the real DLL.
extern "C" void __cdecl ProbeSendFrame(scCamera camera, const void* data) {
    using namespace softcam_loopback;
    const auto now = Clock::now();
    const unsigned id = Decode(static_cast<const BYTE*>(data));
    if (id && id < stamps.size()) {
        auto& s = stamps[id];
        if (!s.sends++) s.sent = now;
    }
    scSendFrame(camera,data);
}
void Logf(const char*, ...) {}
int main(int argc, char** argv) {
    const int fps = argc == 4 ? std::atoi(argv[2]) : 0;
    const int seconds = argc == 4 ? std::atoi(argv[3]) : 0;
    if (argc != 4 || std::strcmp(argv[1],"--loopback") ||
        (fps != 15 && fps != 30 && fps != 60) || seconds < 1 || seconds > 600) {
        printf("Usage: receiver.exe --loopback <15|30|60> <seconds 1..600>\n");
        return 2;
    }
    if (FAILED(CoInitializeEx(nullptr,COINIT_MULTITHREADED))) return 2;
    const bool timer = timeBeginPeriod(1) == TIMERR_NOERROR;
    const int result = softcam_loopback::Run(fps, seconds);
    if (timer) timeEndPeriod(1);
    CoUninitialize();
    return result;
}
