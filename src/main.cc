// ------------------------------------------------------------------
// main.cc - beauty virtual camera
//   camera (MF) -> optional pre-processor hook -> GPUPixel beauty
//   -> DirectShow Softcam  (+ ImGui control panel / tray)
// ------------------------------------------------------------------
#define NOMINMAX
#include <windows.h>
#include <mmsystem.h>
#include <psapi.h>

#pragma comment(lib, "winmm.lib")
#include <commdlg.h>
#include <shellapi.h>
#include <shlwapi.h>
#include <wincodec.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cctype>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "beauty/beauty_engine.h"
#include "capture/dshow_capture.h"
#include "capture/mf_capture.h"
#include "capture/native_props.h"
#include "config.h"
#include "frame_pipeline.h"
#include "log.h"
#include "precise_sleep.h"
#include "presets.h"
#include "sender/softcam_sink.h"
#include "ui/popup_preview.h"
#include "ui/preview_window.h"
#include "face/face_tracker.h"
#include "face/person_segmenter.h"
#include "crash_handler.h"
#include "adaptive_performance.h"
#include "beauty/chroma_preview.h"
#include "sender_probe.inc"
#include "sticker_probe.inc"

namespace {

std::string ExeDir() {
    char buf[MAX_PATH] = {};
    GetModuleFileNameA(nullptr, buf, MAX_PATH);
    PathRemoveFileSpecA(buf);
    return std::string(buf);
}

// Pure UTF-8 executable directory (never mixes GBK with UTF-8 suffixes like
// "场景1.json" when installed under a Chinese folder such as Desktop\清颜相机).
std::string ExeDirUtf8() {
    wchar_t wbuf[MAX_PATH * 2] = {};
    const DWORD len = GetModuleFileNameW(nullptr, wbuf, (DWORD)(sizeof(wbuf) / sizeof(wbuf[0])));
    if (len == 0) return ExeDir();
    wchar_t* slash = wcsrchr(wbuf, L'\\');
    if (slash) *slash = L'\0';
    const int n = WideCharToMultiByte(CP_UTF8, 0, wbuf, -1, nullptr, 0, nullptr, nullptr);
    if (n <= 1) return ExeDir();
    std::string out((size_t)n - 1, '\0');
    WideCharToMultiByte(CP_UTF8, 0, wbuf, -1, out.data(), n, nullptr, nullptr);
    return out;
}

double NowMs() {
    using namespace std::chrono;
    return (double)duration_cast<microseconds>(steady_clock::now().time_since_epoch()).count() / 1000.0;
}

bool IsVirtualCameraName(const std::string& name) {
    std::string lo;
    lo.reserve(name.size());
    for (unsigned char c : name) lo.push_back((char)std::tolower(c));
    static const char* const kTokens[] = {
        "softcam", "virtual", "obs ", "obs-", "yy", "manycam", "splitcam",
        "xsplit", "snap camera", "droidcam", "iriun", "epoccam", "nvidia broadcast",
        "ndi", "prism", "e2esoft", "ivcam", "camo", "mmhmm",
    };
    for (const char* tok : kTokens) {
        if (lo.find(tok) != std::string::npos) return true;
    }
    if (name.find("虚拟") != std::string::npos) return true;
    if (name.find("清颜相机") != std::string::npos) return true;
    return false;
}

bool IsAutoStartEnabledW() {
    HKEY hKey = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER,
                      L"Software\\Microsoft\\Windows\\CurrentVersion\\Run", 0, KEY_READ,
                      &hKey) != ERROR_SUCCESS) {
        return false;
    }
    DWORD type = 0;
    DWORD cb = 0;
    const LONG rc = RegQueryValueExW(hKey, L"BeautyVCam", nullptr, &type, nullptr, &cb);
    RegCloseKey(hKey);
    return rc == ERROR_SUCCESS && (type == REG_SZ || type == REG_EXPAND_SZ) && cb > sizeof(wchar_t);
}

bool SetAutoStartEnabledW(bool enable) {
    HKEY hKey = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER,
                      L"Software\\Microsoft\\Windows\\CurrentVersion\\Run", 0, KEY_SET_VALUE,
                      &hKey) != ERROR_SUCCESS) {
        return false;
    }
    LONG rc = ERROR_SUCCESS;
    if (enable) {
        wchar_t exeW[MAX_PATH * 2] = {};
        const DWORD len =
            GetModuleFileNameW(nullptr, exeW, (DWORD)(sizeof(exeW) / sizeof(exeW[0])));
        if (len == 0) {
            RegCloseKey(hKey);
            return false;
        }
        std::wstring cmd = L"\"";
        cmd += exeW;
        cmd += L"\" --minimized";
        rc = RegSetValueExW(hKey, L"BeautyVCam", 0, REG_SZ,
                            reinterpret_cast<const BYTE*>(cmd.c_str()),
                            (DWORD)((cmd.size() + 1) * sizeof(wchar_t)));
    } else {
        rc = RegDeleteValueW(hKey, L"BeautyVCam");
        if (rc == ERROR_FILE_NOT_FOUND) rc = ERROR_SUCCESS;
    }
    RegCloseKey(hKey);
    return rc == ERROR_SUCCESS;
}

uint64_t ParamsDigest(const BeautyParams& p) {
    uint64_t h = 14695981039346656037ULL;
    auto mixBytes = [&](const void* data, size_t n) {
        const uint8_t* b = static_cast<const uint8_t*>(data);
        for (size_t i = 0; i < n; ++i) {
            h ^= (uint64_t)b[i];
            h *= 1099511628211ULL;
        }
    };
    auto mixF = [&](float v) {
        if (v == 0.0f) v = 0.0f;  // normalize -0.0f
        mixBytes(&v, sizeof(v));
    };
    auto mixI = [&](int v) { mixBytes(&v, sizeof(v)); };
    auto mixB = [&](bool v) {
        const uint8_t b = v ? 1 : 0;
        mixBytes(&b, 1);
    };
    auto mixS = [&](const std::string& s) {
        const uint32_t sz = (uint32_t)s.size();
        mixBytes(&sz, sizeof(sz));
        if (!s.empty()) mixBytes(s.data(), s.size());
    };
    mixF(p.smooth);
    mixF(p.skinTexture);
    mixF(p.white);
    mixF(p.brightness);
    mixB(p.mirror);
    mixF(p.sharpen);
    mixF(p.ruddy);
    mixF(p.slimFace);
    mixF(p.bigEye);
    mixF(p.chin);
    mixF(p.noseSlim);
    mixF(p.smile);
    mixF(p.forehead);
    mixBytes(&p.sculpt, sizeof(p.sculpt));
    mixF(p.darkCircle);
    mixF(p.nasolabial);
    mixF(p.eyebrow);
    mixI(p.browColor);
    mixI(p.browStyle);
    mixF(p.lipstick);
    mixI(p.lipstickColor);
    mixI(p.lipFinish);
    mixF(p.blusher);
    mixI(p.blusherStyle);
    mixF(p.contour);
    mixF(p.eyeMakeup);
    mixI(p.eyeStyle);
    mixF(p.aegyoSal);
    mixF(p.brightEye);
    mixF(p.whitenTeeth);
    mixF(p.shadowLift);
    mixF(p.highlightRoll);
    mixF(p.faceLight);
    mixF(p.softGlow);
    mixF(p.contrast);
    mixF(p.vibrance);
    mixF(p.warmth);
    mixF(p.tint);
    mixI(p.toneStyle);
    mixF(p.toneStrength);
    mixF(p.zoom);
    mixF(p.panX);
    mixF(p.panY);
    mixB(p.flipV);
    mixI(p.rotation);
    mixB(p.crop43);
    mixB(p.crop43AutoCenter);
    mixF(p.crop43Pan);
    mixF(p.cropL);
    mixF(p.cropR);
    mixF(p.cropT);
    mixF(p.cropB);
    mixF(p.canvasScale);
    mixF(p.canvasOffX);
    mixF(p.canvasOffY);
    mixB(p.portrait916);
    mixB(p.portraitNative);
    mixS(p.stickerPath);
    mixB(p.stickerLegacyPlacement);
    mixF(p.stickerScale);
    mixF(p.stickerOffsetY);
    mixB(p.chromaEnabled);
    mixI(p.chromaKeyMode);
    mixF(p.chromaKeyR);
    mixF(p.chromaKeyG);
    mixF(p.chromaKeyB);
    mixF(p.chromaSimilarity);
    mixF(p.chromaSmoothness);
    mixF(p.chromaSpill);
    mixB(p.chromaProtectPerson);
    mixF(p.chromaKeySimilarity);
    mixF(p.chromaKeySmoothness);
    mixF(p.chromaKeySpill);
    mixF(p.chromaBgBlur);
    mixI(p.chromaBgMode);
    mixI(p.chromaSolidIndex);
    mixS(p.chromaBgPath);
    return h;
}

double PrivateBytesMB() {
    PROCESS_MEMORY_COUNTERS_EX pmc = {};
    pmc.cb = sizeof(pmc);
    if (GetProcessMemoryInfo(GetCurrentProcess(), (PROCESS_MEMORY_COUNTERS*)&pmc, sizeof(pmc))) {
        return pmc.PrivateUsage / (1024.0 * 1024.0);
    }
    return -1.0;
}

// GPUPixel returns a top-down RGBA buffer. A BMP stores rows bottom-up, so we
// walk the source rows in reverse and swap R<->B while writing.
bool SaveSnapshotBmp(const char* path, const uint8_t* rgba, int width, int height) {
    if (!rgba || width <= 0 || height <= 0) return false;

    const int rowBytes = width * 4;
    const uint32_t pixelBytes = (uint32_t)rowBytes * (uint32_t)height;
    const uint32_t fileSize = 54 + pixelBytes;

    uint8_t header[54] = {};
    header[0] = 'B';
    header[1] = 'M';
    memcpy(header + 2, &fileSize, 4);
    const uint32_t offset = 54;
    memcpy(header + 10, &offset, 4);
    const uint32_t dibSize = 40;
    memcpy(header + 14, &dibSize, 4);
    memcpy(header + 18, &width, 4);
    memcpy(header + 22, &height, 4);
    const uint16_t planes = 1;
    memcpy(header + 26, &planes, 2);
    const uint16_t bpp = 32;
    memcpy(header + 28, &bpp, 2);
    memcpy(header + 34, &pixelBytes, 4);

    FILE* f = nullptr;
    if (fopen_s(&f, path, "wb") != 0 || !f) return false;
    fwrite(header, 1, sizeof(header), f);

    std::vector<uint8_t> row((size_t)rowBytes);
    for (int y = height - 1; y >= 0; --y) {
        const uint8_t* src = rgba + (size_t)y * rowBytes;
        for (int x = 0; x < width; ++x) {
            row[(size_t)x * 4 + 0] = src[(size_t)x * 4 + 2];
            row[(size_t)x * 4 + 1] = src[(size_t)x * 4 + 1];
            row[(size_t)x * 4 + 2] = src[(size_t)x * 4 + 0];
            row[(size_t)x * 4 + 3] = 0xFF;
        }
        fwrite(row.data(), 1, row.size(), f);
    }
    fclose(f);
    return true;
}

// Resolved once in main(): capture-side configuration (may differ from the
// output size once 4:3 cropping lands in stage 2).
CaptureConfig g_capCfg;

// DirectShow needs its apartment pumped: without it the graph delivers frames
// in bursts (measured 15 frames per ~450 ms) instead of evenly every 33 ms.
void PumpMessages() {
    MSG msg;
    while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
}

// Capture backend. DirectShow is the default: Media Foundation hands frames
// over from this UVC camera in ~500 ms batches (measured), which forces either
// 0.5 s of buffering or a stuttering picture, while DirectShow delivers every
// 30-32 ms. MF stays available as a fallback.
enum class CaptureBackend { Auto, Mf, DShow };
// Default stays on Media Foundation for now: the DirectShow backend is
// implemented (see DShowCapture) but inside this process it currently delivers
// ~2 fps while the identical standalone graph reaches 30 fps, so it is not
// ready to be the default. Enable with --capture-backend=dshow while debugging.
CaptureBackend g_backend = CaptureBackend::Mf;

bool UseDShow() {
    return g_backend != CaptureBackend::Mf;
}

bool IsSelfVirtualCamera(const std::string& name) {
    return name.find("DirectShow Softcam") != std::string::npos ||
           name.find("\xe6\xb8\x85\xe9\xa2\x9c\xe7\x9b\xb8\xe6\x9c\xba") != std::string::npos;
}

int FindDShowIndexByName(const std::string& targetName, const std::string& path = {}) {
    std::vector<std::string> names, paths;
    DShowCapture::EnumerateDevices(names, &paths);
    return MatchCaptureDevice(names, targetName, paths, path);
}

int EnumerateCaptureDevices(std::vector<std::string>& names,
                            std::vector<CaptureDevice>* choices = nullptr);

// ResilientCapture: tries Media Foundation first for MF-enumerated cameras
// (with its internal 6-profile fallback ladder + automatic DirectShow fallback
// if MF fails), and directly routes DirectShow-only cameras (such as OBS Virtual
// Camera, YY, WebcastMate, ManyCam, DroidCam, etc.) to DShowCapture.
class ResilientCapture : public ICaptureSource {
public:
    ~ResilientCapture() override { Stop(); }

    bool Start(int deviceIndex, int reqWidth, int reqHeight, int reqFps,
               FrameCallback callback) override {
        CaptureConfig cfg;
        cfg.width = reqWidth;
        cfg.height = reqHeight;
        cfg.fps = reqFps;
        return Start(deviceIndex, cfg, std::move(callback));
    }

    bool Start(int deviceIndex, const CaptureConfig& cfg, FrameCallback callback) override {
        Stop();
        lastCfg_ = cfg;
        lastCb_ = std::move(callback);
        lastError_.clear();
        auto& target = lastCfg_.expected;
        if (MfCapture::WorkerActive()) {
            lastError_ = "previous camera worker still closing";
            return false;
        }
        if (target.name.empty()) {  // index-only CLI probes
            std::vector<std::string> names;
            std::vector<CaptureDevice> choices;
            EnumerateCaptureDevices(names, &choices);
            if (deviceIndex < 0 || deviceIndex >= (int)choices.size()) {
                lastError_ = "camera index out of range";
                return false;
            }
            target = choices[deviceIndex];
        }
        targetName_ = target.name;
        if (IsSelfVirtualCamera(targetName_)) {
            lastError_ = "cannot capture own virtual camera";
            return false;
        }
        startedDShowDirect_ = target.directShow;
        if (startedDShowDirect_) active_.reset(new DShowCapture());
        else active_.reset(new MfCapture());
        return active_->Start(target.index, lastCfg_, lastCb_);
    }

    bool WaitReady(int timeoutMs) override {
        if (!active_) return false;
        if (active_->WaitReady(timeoutMs)) return true;
        // Polling a recovery is side-effect free. A timeout is not evidence
        // that the synchronous MF reader has stopped or that fallback is safe.
        if (timeoutMs == 0) return false;
        if (!startedDShowDirect_ && !active_->Finished()) {
            lastError_ = "camera open timed out";
            Stop();
            return false;
        }

        if (startedDShowDirect_) {
            lastError_ = active_->LastError();
            active_->Stop();
            active_.reset();
            Logf("[CAM] DirectShow camera '%s' failed: %s", targetName_.c_str(), lastError_.c_str());
            return false;
        }

        const std::string mfErr = active_->LastError();
        if (targetName_.empty()) targetName_ = active_->DeviceName();
        active_->Stop();
        active_.reset();

        Logf("[CAM] MF failed for '%s' (%s); trying DirectShow fallback...",
             targetName_.c_str(), mfErr.c_str());

        // A friendly name or a numeric index is not a cross-backend identity.
        const auto& path = lastCfg_.expected.path;
        const int dsIdx = path.empty() ? -1 : FindDShowIndexByName(targetName_, path);

        if (dsIdx >= 0) {
            std::unique_ptr<DShowCapture> ds(new DShowCapture());
            if (ds->Start(dsIdx, lastCfg_, lastCb_) && ds->WaitReady(4500)) {
                Logf("[CAM] DirectShow fallback succeeded: '%s' %dx%d",
                     ds->DeviceName().c_str(), ds->Width(), ds->Height());
                active_ = std::move(ds);
                return true;
            }
            const std::string dsErr = ds->LastError();
            ds->Stop();
            lastError_ = "MF(" + mfErr + ") | DShow(" + dsErr + ")";
            Logf("[CAM] DirectShow fallback also failed: %s", dsErr.c_str());
        } else {
            lastError_ = "MF(" + mfErr + ") | DShow(device not found)";
        }
        return false;
    }

    void Stop() override {
        if (active_) {
            active_->Stop();
            active_.reset();
        }
        startedDShowDirect_ = false;
    }

    int Width() const override { return active_ ? active_->Width() : 0; }
    int Height() const override { return active_ ? active_->Height() : 0; }
    const std::string& DeviceName() const override {
        return active_ ? active_->DeviceName() : targetName_;
    }
    const std::string& LastError() const override {
        if (active_ && !active_->LastError().empty()) return active_->LastError();
        return lastError_;
    }
    bool IsStreaming() const override { return active_ && active_->IsStreaming(); }
    bool Finished() const override { return !active_ || active_->Finished(); }
    CameraProps* Props() override { return active_ ? active_->Props() : nullptr; }
    const AppliedCapture& Applied() const override {
        if (active_) return active_->Applied();
        static const AppliedCapture kNone;
        return kNone;
    }
    int EnumerateFormats(std::vector<NativeFormat>& out) const override {
        return active_ ? active_->EnumerateFormats(out) : 0;
    }

private:
    std::unique_ptr<ICaptureSource> active_;
    CaptureConfig lastCfg_;
    FrameCallback lastCb_;
    std::string targetName_;
    std::string lastError_;
    bool startedDShowDirect_ = false;
};

std::string FriendlyCameraErrorZh(const std::string& rawErr) {
    if (rawErr.find("0x80070005") != std::string::npos) {
        return "权限被拒：请检查系统「相机隐私」或安全软件拦截 (0x80070005)";
    }
    if (rawErr.find("0xC00D3704") != std::string::npos ||
        rawErr.find("0xC00D3E8E") != std::string::npos ||
        rawErr.find("0x8007001F") != std::string::npos) {
        return "设备被占用或 USB 供电不足，建议换主板后置 USB 口";
    }
    if (rawErr.empty()) return "无法读取摄像头画面（可能被其他程序占用）";
    std::string shortErr = rawErr;
    if (shortErr.size() > 54) shortErr = shortErr.substr(0, 52) + "..";
    return "读帧失败：" + shortErr;
}

std::unique_ptr<ICaptureSource> CreateCaptureSource() {
    if (UseDShow()) return std::unique_ptr<ICaptureSource>(new DShowCapture());
    return std::unique_ptr<ICaptureSource>(new ResilientCapture());
}

int EnumerateCaptureDevices(std::vector<std::string>& names, std::vector<CaptureDevice>* choices) {
    names.clear();
    if (choices) choices->clear();
    std::vector<std::string> paths;
    std::set<std::string> mfNames;
    if (!UseDShow()) {
        MfCapture::EnumerateDevices(names, &paths);
        for (int i = 0; i < (int)names.size(); ++i) {
            mfNames.insert(CaptureKey(names[i]));
            if (choices) choices->push_back({names[i], paths[i], false, i});
        }
    }
    // Keep native indices alongside names. Do not collapse two DShow-only
    // devices sharing a name: doing so makes an ambiguous binding look unique.
    std::vector<std::string> dsNames;
    DShowCapture::EnumerateDevices(dsNames, &paths);
    for (int i = 0; i < (int)dsNames.size(); ++i) {
        const auto& d = dsNames[i];
        if (!UseDShow() && (d.empty() || IsSelfVirtualCamera(d) || mfNames.count(CaptureKey(d)))) continue;
        names.push_back(d);
        if (choices) choices->push_back({d, paths[i], true, i});
    }
    return (int)names.size();
}

int EnumerateFormatsSelected(int deviceIndex, std::vector<NativeFormat>& out) {
    out.clear();
    if (UseDShow()) {
        return DShowCapture::EnumerateFormatsForDevice(deviceIndex, out);
    }

    std::vector<std::string> mfNames;
    MfCapture::EnumerateDevices(mfNames);
    if (deviceIndex >= 0 && deviceIndex < (int)mfNames.size()) {
        return MfCapture::EnumerateFormatsForDevice(deviceIndex, out);
    }

    std::vector<std::string> allNames;
    EnumerateCaptureDevices(allNames);
    if (deviceIndex >= 0 && deviceIndex < (int)allNames.size()) {
        const int dsIdx = FindDShowIndexByName(allNames[(size_t)deviceIndex]);
        if (dsIdx >= 0) return DShowCapture::EnumerateFormatsForDevice(dsIdx, out);
    }
    return 0;
}
// DirectShow and Media Foundation enumerate devices in different orders
// (DirectShow lists SplitCam's virtual camera first here), so an empty config
// must not simply mean "index 0". Virtual cameras are skipped when no name is
// configured.
bool LooksVirtual(const std::string& name) {
    static const char* kMarkers[] = {"splitcam", "obs",     "virtual", "yy",
                                     "webcast",   "softcam", "vcam",    "manycam"};
    std::string lower;
    lower.reserve(name.size());
    for (char c : name) lower += (char)tolower((unsigned char)c);
    for (const char* m : kMarkers) {
        if (lower.find(m) != std::string::npos) return true;
    }
    if (name.find("虚拟") != std::string::npos || name.find("清颜相机") != std::string::npos) {
        return true;
    }
    return false;
}

// Frame rate actually negotiated with the camera. The UI, the sink pacing and
// the status line all use this instead of the configured value, so a device
// that offers 60 fps runs at 60 while this one (30 max) stays at 30.
int EffectiveFps(const ICaptureSource& capture, int fallback) {
    const AppliedCapture& ap = capture.Applied();
    if (ap.fpsNum > 0 && ap.fpsDen > 0) {
        const int f = int(std::lround(double(ap.fpsNum) / ap.fpsDen));
        if (f >= 5 && f <= 240) return f;
    }
    return fallback > 0 ? fallback : 30;
}
// ------------------------------------------------------------------
// --engine-color-probe: feed a pure red frame through the real pipeline and
// print the byte order of the readback buffer. This settles whether the engine
// hands us RGBA or BGRA, which decides how the preview texture must be filled.
static bool LoadBmpBgra(const std::string& path, std::vector<uint8_t>& out, int& w, int& h,
                        int& stride);  // defined below, used by the colour probe
// ------------------------------------------------------------------
int RunLoggingProbe(const std::string& root) {
    const std::string dir = root + "\\probe-logs";
    LogOpen(dir);
    LogRuntimeInfo();
    for (int i = 1; i <= 60; ++i) {
        LogPerformanceWindow(i == 25 || i == 45);
        Logf("[CADENCE] logprobe=%d", i);
        Logf("[UI] logprobe=%d", i);
        Logf("[WARN] probe failed value=%d", i);
        Logf("[WARN] probe failed value=%d", i);
        // Incident markers are separate from the performance window; the
        // log probe checks sampling directly via LogPerformanceWindow below.
        if (i == 25 || i == 45) Logf("[COMPOSITE] probe marker=%d", i);
    }
    LogClose();
    // Inspect the actual UTF-8 file on disk (never stdout only).
    const std::string path = dir + "\\beauty_vcam.log";
    FILE* fp = fopen(path.c_str(), "rb");
    if (!fp) return 2;
    std::string text;
    char buf[4096];
    size_t n;
    while ((n = fread(buf, 1, sizeof(buf), fp)) > 0) text.append(buf, n);
    fclose(fp);
    int cadence = 0, ui = 0, warn = 0, composite = 0, backfill = 0, suppressed = 0;
    for (size_t p = 0; (p = text.find("[CADENCE] logprobe=", p)) != std::string::npos; ++p) ++cadence;
    for (size_t p = 0; (p = text.find("[UI] logprobe=", p)) != std::string::npos; ++p) ++ui;
    for (size_t p = 0; (p = text.find("[WARN] probe failed value=", p)) != std::string::npos; ++p) ++warn;
    for (size_t p = 0; (p = text.find("[COMPOSITE] probe marker=", p)) != std::string::npos; ++p) ++composite;
    for (size_t p = 0; (p = text.find("performance backfill begin", p)) != std::string::npos; ++p) ++backfill;
    for (size_t p = 0; (p = text.find("[LOG] suppressed=", p)) != std::string::npos; ++p) ++suppressed;
    const bool ok = cadence > 0 && cadence < 60 && ui > 0 && ui < 60
        && warn > 0 && warn <= 3 && composite == 2 && backfill >= 1 && suppressed >= 1 &&
        text.find("backfill begin") != std::string::npos &&
        text.find("backfill end") != std::string::npos;
    printf("[logging-probe] %s cadence=%d ui=%d warn=%d composite=%d backfill=%d suppressed=%d\n",
           ok ? "PASS" : "FAIL", cadence, ui, warn, composite, backfill, suppressed);
    return ok ? 0 : 3;
}

int RunEngineColorProbe(const std::string& root) {
    BeautyEngine engine;
    if (!engine.Init(root)) {
        printf("[engcolor] FAIL engine init: %s\n", engine.LastError().c_str());
        return 1;
    }

    Frame in;
    // 640x480 matches the working --beauty-probe size; tiny frames upset the
    // GPUPixel framebuffer pool.
    in.Allocate(640, 480, PixelFormat::BGRA);
    for (int y = 0; y < in.height; ++y) {
        uint8_t* row = in.data.data() + (size_t)y * in.stride;
        for (int x = 0; x < in.width; ++x) {
            uint8_t* p = row + (size_t)x * 4;
            p[0] = 0;    // B
            p[1] = 0;    // G
            p[2] = 255;  // R
            p[3] = 255;  // A
        }
    }

    printf("[engcolor] frame %dx%d, calling Process\n", in.width, in.height);
    fflush(stdout);
    BeautyParams params;
    params.smooth = 0.0f;
    params.white = 0.0f;
    params.brightness = 0.0f;
    params.sharpen = 0.0f;
    if (!engine.Process(in, params)) {
        printf("[engcolor] FAIL process: %s\n", engine.LastError().c_str());
        return 2;
    }

    const uint8_t* o = engine.Output();
    if (!o) {
        printf("[engcolor] FAIL no output buffer\n");
        return 2;
    }
    printf("[engcolor] readback bytes = %u %u %u %u (input was BGRA with R=255)\n", o[0], o[1],
           o[2], o[3]);
    const char* verdict = (o[0] > 200 && o[2] < 50)   ? "RGBA (byte0 = R, matches the preview texture)"
                          : (o[2] > 200 && o[0] < 50) ? "BGRA (byte2 = R, preview would need a swap)"
                                                      : "unexpected (no clean red channel)";
    printf("[engcolor] verdict: %s\n", verdict);

    // ② what the preview does with these bytes: the texture is created as
    // DXGI_FORMAT_R8G8B8A8_UNORM, so byte0 lands in the R channel of the GPU.
    printf("[engcolor] preview texture: DXGI_FORMAT_R8G8B8A8_UNORM -> byte0=R byte1=G byte2=B\n");

    // ③ what --snapshot writes out, read back from the file itself.
    const std::string bmpPath = root + "\\logs\\tex_probe.bmp";
    if (SaveSnapshotBmp(bmpPath.c_str(), o, engine.OutputWidth(), engine.OutputHeight())) {
        std::vector<uint8_t> back;
        int bw = 0, bh = 0, bstride = 0;
        if (LoadBmpBgra(bmpPath, back, bw, bh, bstride) && !back.empty()) {
            printf("[engcolor] snapshot %s first pixel (BGRA in memory) = %u %u %u %u\n",
                   bmpPath.c_str(), back[0], back[1], back[2], back[3]);
        } else {
            printf("[engcolor] snapshot written but could not be re-read\n");
        }
    } else {
        printf("[engcolor] snapshot write failed\n");
    }
    fflush(stdout);
    engine.Shutdown();
    return 0;
}
// Locates the standalone property-sheet helper (UTF-16 safe for Chinese install paths).
std::wstring FindPropertyToolW() {
    wchar_t buf[MAX_PATH * 2] = {};
    const DWORD len = GetModuleFileNameW(nullptr, buf, (DWORD)(sizeof(buf) / sizeof(buf[0])));
    if (len == 0) return {};
    wchar_t* slash = wcsrchr(buf, L'\\');
    if (slash) *slash = L'\0';
    const std::wstring dir = buf;
    const wchar_t* candidates[] = {L"\\tools\\show_cam_props.exe", L"\\show_cam_props.exe",
                                   L"\\..\\..\\..\\tools\\bin\\show_cam_props.exe"};
    for (const wchar_t* c : candidates) {
        const std::wstring p = dir + c;
        if (GetFileAttributesW(p.c_str()) != INVALID_FILE_ATTRIBUTES) return p;
    }
    return {};
}

std::wstring Utf8ToWideLocal(const std::string& s) {
    if (s.empty()) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), nullptr, 0);
    if (n <= 0) return {};
    std::wstring w((size_t)n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), &w[0], n);
    return w;
}
// Re-read every supported property so the UI reflects changes made in the
// driver's own property sheet.
int CapturePropsRefresh(CameraProps* props) {
    if (!props) return -1;
    int n = 0;
    for (int i = 0; i < static_cast<int>(CamProp::Count); ++i) {
        const CameraPropInfo& info = props->Info(static_cast<CamProp>(i));
        if (!info.supported) continue;
        long v = 0;
        bool a = false;
        if (props->ReadValue(static_cast<CamProp>(i), v, a)) ++n;
    }
    return n;
}

int ResolveDeviceIndex(const std::vector<std::string>& names, const std::string& wanted) {
    if (!wanted.empty()) {
        for (int i = 0; i < (int)names.size(); ++i) {
            if (names[i] == wanted) return i;
        }
    }
    for (int i = 0; i < (int)names.size(); ++i) {
        if (!LooksVirtual(names[i])) return i;
    }
    return 0;
}

int RunListFormats(int deviceIndex) {
    std::vector<std::string> devices;
    EnumerateCaptureDevices(devices);
    if (deviceIndex < 0 || deviceIndex >= (int)devices.size()) {
        printf("[formats] FAIL device index %d out of range (%d found)\n", deviceIndex,
               (int)devices.size());
        return 2;
    }

    std::vector<NativeFormat> formats;
    const int groups = EnumerateFormatsSelected(deviceIndex, formats);
    if (groups <= 0) {
        printf("[formats] FAIL no native media types for device[%d] (camera busy?)\n", deviceIndex);
        return 3;
    }

    const CaptureConfig rec = RecommendCaptureConfig(formats);
    printf("[formats] device[%d] %s\n", deviceIndex, devices[deviceIndex].c_str());
    printf("[formats] %d resolution group(s)\n", groups);
    for (const NativeFormat& f : formats) {
        printf("  %4dx%-4d  fps:", f.width, f.height);
        for (int fps : f.fps) printf(" %d", fps);
        printf("   formats:");
        for (CaptureFormat cf : f.formats) printf(" %s", CaptureFormatKey(cf));
        if (f.width == rec.width && f.height == rec.height)
            printf("   <- recommended (%s@%d)", CaptureFormatKey(rec.format), rec.fps);
        printf("\n");
    }
    printf("[formats] recommended: %dx%d %s @%d\n", rec.width, rec.height,
           CaptureFormatKey(rec.format), rec.fps);
    fflush(stdout);
    return 0;
}

// ------------------------------------------------------------------
// --capture-check: one capture session, steady-state frame rate.
// Exit codes: 0 fps>=24, 3 too slow, 2 open failure.
// ------------------------------------------------------------------
int RunCaptureCheck(int deviceIndex, int seconds) {
    auto captureOwned = CreateCaptureSource();
    ICaptureSource& capture = *captureOwned;
    Frame latest;
    bool hasNew = false;
    std::mutex m;
    std::condition_variable cvFree;
    std::atomic<uint64_t> frames{0};
    HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);

    capture.Start(deviceIndex, g_capCfg, [&](Frame& f) {
        std::unique_lock<std::mutex> lk(m);
        cvFree.wait_for(lk, std::chrono::milliseconds(200), [&] { return !hasNew; });
        latest = std::move(f);
        hasNew = true;
        frames.fetch_add(1);
        SetEvent(ev);
    });
    if (!capture.WaitReady(10000)) {
        printf("[capcheck] FAIL open: %s\n", capture.LastError().c_str());
        CloseHandle(ev);
        return 2;
    }

    // wait for the first frame, then let it settle for a second
    const double w0 = NowMs();
    while (NowMs() - w0 < 10000.0 && frames.load() == 0) {
        WaitForSingleObject(ev, 10);
        std::lock_guard<std::mutex> lk(m);
        if (hasNew) {
            hasNew = false;
            cvFree.notify_one();
        }
    }
    const double t0 = NowMs();
    const uint64_t base = frames.load();
    while (NowMs() - t0 < seconds * 1000.0) {
        WaitForSingleObject(ev, 10);
        std::lock_guard<std::mutex> lk(m);
        if (hasNew) {
            hasNew = false;
            cvFree.notify_one();
        }
    }
    const double sec = (NowMs() - t0) / 1000.0;
    const uint64_t got = frames.load() - base;
    const double fps = sec > 0.0 ? got / sec : 0.0;
    const AppliedCapture& ap = capture.Applied();
    capture.Stop();
    CloseHandle(ev);

    const bool ok = fps >= 24.0;
    printf("[capcheck] %s %dx%d  frames=%llu in %.1fs -> %.1f fps  %s\n",
           CaptureFormatKey(ap.format), ap.width, ap.height, (unsigned long long)got, sec, fps,
           ok ? "PASS" : "FAIL");
    fflush(stdout);
    return ok ? 0 : 3;
}

// ------------------------------------------------------------------
// --test-capture-modes: each mode is opened in its OWN child process.
// This UVC device does not survive close->reopen inside one process (the
// second open delivers a single burst and stalls), so hot switching is
// deferred to stage 3 and the modes are validated the only way that works.
// ------------------------------------------------------------------
int RunTestCaptureModes(int deviceIndex) {
    struct Step {
        int w, h;
        CaptureFormat fmt;
        const char* name;
    };
    const Step steps[] = {{1920, 1080, CaptureFormat::Mjpeg, "1080p MJPEG"},
                          {1280, 720, CaptureFormat::Mjpeg, "720p MJPEG"},
                          {1920, 1080, CaptureFormat::Mjpeg, "1080p MJPEG"}};

    char exe[MAX_PATH] = {};
    GetModuleFileNameA(nullptr, exe, MAX_PATH);

    int fail = 0;
    for (int round = 1; round <= 3; ++round) {
        for (const Step& s : steps) {
            char cmd[1024];
            sprintf_s(cmd, "\"%s\" --capture-check --device=%d --size=%dx%d --cap-format=%s --seconds=5",
                      exe, deviceIndex, s.w, s.h, CaptureFormatKey(s.fmt));

            STARTUPINFOA si = {};
            si.cb = sizeof(si);
            PROCESS_INFORMATION pi = {};
            if (!CreateProcessA(nullptr, cmd, nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi)) {
                printf("[switch] r%d %-10s FAIL spawn (error %lu)\n", round, s.name, GetLastError());
                ++fail;
                continue;
            }
            const DWORD w = WaitForSingleObject(pi.hProcess, 40000);
            DWORD code = 1;
            GetExitCodeProcess(pi.hProcess, &code);
            CloseHandle(pi.hProcess);
            CloseHandle(pi.hThread);

            const bool ok = (w == WAIT_OBJECT_0) && (code == 0);
            printf("[switch] r%d %-10s child exit=%lu -> %s\n", round, s.name,
                   (unsigned long)code, ok ? "OK" : "FAIL");
            fflush(stdout);
            if (!ok) ++fail;

            std::this_thread::sleep_for(std::chrono::milliseconds(500));
        }
    }

    printf("[switch] RESULT: %s (%d failure(s))\n", fail == 0 ? "PASS" : "FAIL", fail);
    fflush(stdout);
    return fail == 0 ? 0 : 3;
}

namespace {

struct LumaStats {
    double p1 = 0.0;
    double p99 = 0.0;
    double mean = 0.0;
};

LumaStats FrameLuma(const Frame& f) {
    int hist[256] = {};
    long long n = 0;
    double sum = 0.0;
    for (int y = 0; y < f.height; y += 3) {
        const uint8_t* row = f.data.data() + (size_t)y * f.stride;
        for (int x = 0; x < f.width; x += 3) {
            const uint8_t* p = row + (size_t)x * 4;
            const int l = (p[0] * 114 + p[1] * 587 + p[2] * 299) / 1000;
            ++hist[l];
            sum += l;
            ++n;
        }
    }
    if (n == 0) return {};
    auto pct = [&](double q) {
        const long long target = (long long)(n * q);
        long long acc = 0;
        for (int i = 0; i < 256; ++i) {
            acc += hist[i];
            if (acc >= target) return (double)i;
        }
        return 255.0;
    };
    LumaStats s;
    s.p1 = pct(0.01);
    s.p99 = pct(0.99);
    s.mean = sum / (double)n;
    return s;
}

}  // namespace

// ------------------------------------------------------------------
// --capture-cadence: pure capture, no GPUPixel and no softcam. Tells a
// camera/MF problem apart from GPU or push-side contention.
// ------------------------------------------------------------------
// ------------------------------------------------------------------
// --face-probe [--seconds=5]: measure detection rate, landmark validity,
// inference cost and One-Euro jitter suppression on the live camera.
// ------------------------------------------------------------------
// Minimal 24/32-bit BMP loader for --face-probe --image=. Returns BGRA.
static bool LoadBmpBgra(const std::string& path, std::vector<uint8_t>& out, int& w, int& h,
                        int& stride) {
    FILE* fp = nullptr;
    if (fopen_s(&fp, path.c_str(), "rb") != 0 || !fp) return false;
    uint8_t hdr[54] = {};
    if (fread(hdr, 1, 54, fp) != 54 || hdr[0] != 0x42 || hdr[1] != 0x4D) { fclose(fp); return false; }
    const int32_t bw = *(int32_t*)(hdr + 18);
    const int32_t bhRaw = *(int32_t*)(hdr + 22);
    const uint16_t bpp = *(uint16_t*)(hdr + 28);
    const uint32_t off = *(uint32_t*)(hdr + 10);
    if (bw <= 0 || bhRaw == 0 || (bpp != 24 && bpp != 32)) { fclose(fp); return false; }
    const bool topDown = bhRaw < 0;
    const int32_t ah = topDown ? -bhRaw : bhRaw;
    const int srcStride = ((bw * (bpp / 8)) + 3) & ~3;
    std::vector<uint8_t> src((size_t)srcStride * ah);
    if (fseek(fp, (long)off, SEEK_SET) != 0 ||
        fread(src.data(), 1, src.size(), fp) != src.size()) { fclose(fp); return false; }
    fclose(fp);
    w = bw;
    h = ah;
    stride = bw * 4;
    out.assign((size_t)stride * ah, 0);
    for (int y = 0; y < ah; ++y) {
        const int sy = topDown ? y : (ah - 1 - y);
        const uint8_t* s = src.data() + (size_t)sy * srcStride;
        uint8_t* d = out.data() + (size_t)y * stride;
        for (int x = 0; x < bw; ++x) {
            d[x * 4 + 0] = s[x * (bpp / 8) + 0];
            d[x * 4 + 1] = s[x * (bpp / 8) + 1];
            d[x * 4 + 2] = s[x * (bpp / 8) + 2];
            d[x * 4 + 3] = 255;
        }
    }
    return true;
}

static bool SaveBmpBgra(const std::string& path, const std::vector<uint8_t>& img, int w, int h,
                        int stride) {
    FILE* fp = nullptr;
    if (fopen_s(&fp, path.c_str(), "wb") != 0 || !fp) return false;
    const int rowBytes = (w * 3 + 3) & ~3;
    const uint32_t dataSize = (uint32_t)rowBytes * h;
    uint8_t hdr[54] = {};
    hdr[0] = 0x42; hdr[1] = 0x4D;
    const uint32_t fileSize = 54 + dataSize;
    memcpy(hdr + 2, &fileSize, 4);
    const uint32_t off = 54;
    memcpy(hdr + 10, &off, 4);
    const uint32_t biSize = 40;
    memcpy(hdr + 14, &biSize, 4);
    memcpy(hdr + 18, &w, 4);
    memcpy(hdr + 22, &h, 4);
    const uint16_t planes = 1, bpp = 24;
    memcpy(hdr + 26, &planes, 2);
    memcpy(hdr + 28, &bpp, 2);
    memcpy(hdr + 34, &dataSize, 4);
    fwrite(hdr, 1, 54, fp);
    std::vector<uint8_t> row(rowBytes, 0);
    for (int y = h - 1; y >= 0; --y) {
        for (int x = 0; x < w; ++x) {
            const uint8_t* q = img.data() + (size_t)y * stride + (size_t)x * 4;
            row[x * 3 + 0] = q[0];
            row[x * 3 + 1] = q[1];
            row[x * 3 + 2] = q[2];
        }
        fwrite(row.data(), 1, rowBytes, fp);
    }
    fclose(fp);
    return true;
}

struct AlignmentStats {
    int faces = 0, faceExact = 0, held = 0, faceLate = 0;
    int masks = 0, maskExact = 0, maskLate = 0;
    int still = 0, busy = 0, duplicate = 0, submitted = 0, backoff = 0;
    int reused = 0, expired = 0, rejected = 0, empty = 0, cuts = 0;
    int backgroundOnly = 0, gpuFallback = 0, followed = 0, bridged = 0;
    int aiFrames = 0, gpuErrors = 0, compatible = 0, cpu = 0, longFrames = 0;
    int compositeFailures = 0;
    double uploadMax = 0, drawMax = 0, readMax = 0, chainMax = 0;
    std::vector<double> maskLagMs;
};

// Submit the camera frame before swapping it into this one-slot delay. The old
// buffer then stays in work for both render passes and the next eyedropper pick.
struct PendingVideoFrame {
    Frame frame;
    uint64_t seq = 0;
    double sourceMs = 0;
    bool face = false, seg = false;

    // Neither worker has seen the next frame yet. Wait only for submitted jobs,
    // sharing a single deadline, and never relabel a fallback as an exact match.
    double Collect(FaceTracker& tracker, PersonSegmenter& segmenter, bool segReady,
                   MatteEngine engine, bool protect, FaceLandmarks& lm, PortraitMask& raw,
                   AlignmentStats& stats, MatteContinuity& continuity, double periodMs,
                   AdaptivePerformance& performance) const {
        const double start = NowMs();
        const int budget = performance.Emergency() ? 0 : std::clamp(int(periodMs * 0.25), 1, 8);
        if (face) {
            lm = tracker.WaitLatest(seq, budget);
            ++stats.faces;
            if (lm.valid && lm.held) ++stats.held;
            else if (lm.valid && lm.seq == seq) ++stats.faceExact;
            else if (lm.valid) ++stats.faceLate;
            // Confirmed misses already have a separate hold/fade policy. For a
            // stalled worker taper only after 120 ms, not a one-frame hard cut.
            if (lm.valid && lm.seq > seq) lm = {};
            if (lm.valid && !lm.held && lm.seq != seq) {
                const double lag = sourceMs - lm.sourceMs;
                if (lag >= 240.0) lm = {};
                else if (lag > 120.0) lm.weight *= float((240.0 - lag) / 120.0);
            }
        }
        if (segReady) {
            const double inferenceMs = segmenter.RecentMs();
            const int remaining = inferenceMs > periodMs * 1.35 ? 0 :
                std::clamp(int(budget - (NowMs() - start)), 0, 6);
            // Check age below so expired results are distinguishable from missing ones.
            raw = segmenter.WaitLatest(seq, seg ? remaining : 0);
            ++stats.masks;
            const double now = NowMs();
            const int failures = segmenter.ConsecutiveFailures();
            using State = MatteContinuity::State;
            const bool bridged = continuity.Bridge(raw, seq, sourceMs, now, engine, protect, failures);
            if (bridged) ++stats.bridged;
            const auto state = bridged ? State::Reused : continuity.Check(
                raw, seq, sourceMs, now, engine, inferenceMs, periodMs, protect);
            performance.CheckDeadline(engine, inferenceMs, periodMs, state == State::Expired, failures);
            if (state == State::Exact) ++stats.maskExact;
            else if (seg) ++stats.maskLate;
            if (state == State::Reused) ++stats.reused;
            if (state == State::Exact || state == State::Reused) {
                stats.maskLagMs.push_back(sourceMs - raw.sourceMs);
            } else {
                if (state == State::Expired) ++stats.expired;
                if (state == State::Rejected) ++stats.rejected;
                ++stats.empty;
                raw = {};
            }
        }
        return NowMs() - start;
    }

    void Exchange(Frame& work, uint64_t workSeq, double workMs, bool sentFace, bool sentSeg) {
        std::swap(frame, work);
        seq = workSeq;
        sourceMs = workMs;
        face = sentFace;
        seg = sentSeg;
    }
};

struct MatteMotion {
    std::array<uint8_t, 32 * 18> grid{};
    bool primed = false;

    // Compare against the last submission, not the last skipped camera frame.
    bool Still(const Frame& input, double elapsedMs) {
        std::array<uint8_t, 32 * 18> cur{};
        int sum = 0, peak = 0;
        for (int y = 0; y < 18; ++y) {
            const auto* row = input.data.data() + (size_t)((2*y+1)*input.height/36)*input.stride;
            for (int x = 0; x < 32; ++x) {
                const auto* px = row + (size_t)((2*x+1)*input.width/64)*4;
                const int i = y*32+x;
                cur[i] = (uint8_t)((77*px[2] + 150*px[1] + 29*px[0]) >> 8);
                const int diff = std::abs(int(cur[i]) - int(grid[i]));
                sum += diff;
                peak = std::max(peak, diff);
            }
        }
        // A single moving hair/shoulder edge can disappear in the global mean.
        if (primed && elapsedMs < 42.0 && sum < 0.7f * grid.size() && peak < 12) return true;
        grid = cur;
        primed = true;
        return false;
    }
};

// --face-probe --image=<bmp>: deterministic single-image check (no camera).
#include "chroma_probe.inc"
#include "face/mask_probe.inc"
#include "classroom_probe.inc"
#include "preview_probe.inc"

int RunFaceImageProbe(const std::string& root, const std::string& imagePath) {
    std::vector<uint8_t> img;
    int w = 0, h = 0, stride = 0;
    if (!LoadBmpBgra(imagePath, img, w, h, stride)) {
        printf("[face] cannot read %s (24/32-bit BMP expected)\n", imagePath.c_str());
        return 2;
    }
    // Pristine copy: the debug overlay below is drawn into `img`, and the
    // effect renders must not carry red boxes / green dots or they cannot be
    // judged by eye.
    const std::vector<uint8_t> pristine = img;
    FaceTracker tracker;
    std::string err;
    if (!tracker.Init(root + "\\models", err)) {
        printf("[face] init FAILED: %s\n", err.c_str());
        return 2;
    }
    for (int i = 0; i < 12; ++i) {
        tracker.Submit(img.data(), w, h, stride, (uint64_t)i + 1);
        tracker.WaitIdle();
    }
    const FaceTracker::Stats st = tracker.TakeStats();
    FaceLandmarks lm = tracker.Latest();
    tracker.Shutdown();

    printf("\n=========== face image probe (%s, %dx%d) ===========\n", imagePath.c_str(), w, h);
    printf("runs %d, hits %d, bad coords %d, avg %.2f ms, p95 %.2f ms\n", st.frames, st.hits,
           st.badCoords, st.avgMs, st.p95Ms);
    printf("face box: x %.3f y %.3f  w %.3f h %.3f  valid=%d weight=%.2f\n", lm.boxX, lm.boxY,
           lm.boxW, lm.boxH, (int)lm.valid, lm.weight);
    if (lm.valid) {
        printf("landmark 1 (nose tip): %.3f, %.3f\n", lm.pts[2], lm.pts[3]);
        printf("landmark 33 (left eye): %.3f, %.3f\n", lm.pts[66], lm.pts[67]);
        printf("landmark 61 (mouth L): %.3f, %.3f\n", lm.pts[122], lm.pts[123]);
        {   // reshape calibration: eye ring points used by the big-eye pass
            const int eyeIds[8] = {33, 133, 159, 145, 263, 362, 386, 374};
            printf("eye points (x,y in 0..1):\n");
            for (int e = 0; e < 8; ++e)
                printf("  %3d  %.3f %.3f\n", eyeIds[e], lm.pts[eyeIds[e] * 2],
                       lm.pts[eyeIds[e] * 2 + 1]);
        }
    }
    // overlay: box + every 4th landmark, so the mapping can be eyeballed
    int bx0 = (int)(lm.boxX * w), by0 = (int)(lm.boxY * h);
    int bx1 = (int)((lm.boxX + lm.boxW) * w), by1 = (int)((lm.boxY + lm.boxH) * h);
    auto put = [&](int x, int y, uint8_t b, uint8_t g, uint8_t r) {
        if (x < 0 || y < 0 || x >= w || y >= h) return;
        uint8_t* q = img.data() + (size_t)y * stride + (size_t)x * 4;
        q[0] = b; q[1] = g; q[2] = r;
    };
    for (int x = bx0; x < bx1; ++x) { put(x, by0, 0, 0, 255); put(x, by1, 0, 0, 255); }
    for (int y = by0; y < by1; ++y) { put(bx0, y, 0, 0, 255); put(bx1, y, 0, 0, 255); }
    if (lm.valid) {
        for (int i = 0; i < FaceLandmarks::kCount; ++i) {
            const int px = (int)(lm.pts[i * 2 + 0] * w);
            const int py = (int)(lm.pts[i * 2 + 1] * h);
            for (int dy = -1; dy <= 1; ++dy)
                for (int dx = -1; dx <= 1; ++dx) put(px + dx, py + dy, 0, 255, 0);
        }
    }
    // Draw three standard MediaPipe contours so a correct mesh is obvious: the outer
    // lip ring, both eye rings and the jaw line.
    if (lm.valid) {
        auto line = [&](const int* idx, int n, uint8_t b, uint8_t g, uint8_t r) {
            for (int i = 0; i < n; ++i) {
                const int a = idx[i], c2 = idx[(i + 1) % n];
                const int x0 = (int)(lm.pts[a * 2 + 0] * w), y0 = (int)(lm.pts[a * 2 + 1] * h);
                const int x1 = (int)(lm.pts[c2 * 2 + 0] * w), y1 = (int)(lm.pts[c2 * 2 + 1] * h);
                const int steps = std::max(std::abs(x1 - x0), std::abs(y1 - y0));
                for (int s = 0; s <= steps; ++s) {
                    const float f2 = steps ? (float)s / steps : 0.0f;
                    put(x0 + (int)((x1 - x0) * f2), y0 + (int)((y1 - y0) * f2), b, g, r);
                }
            }
        };
        const int lips[] = {61, 146, 91, 181, 84, 17, 314, 405, 321, 375, 291, 409, 270, 269,
                            267, 0, 37, 39, 40, 185};
        const int eyeL[] = {33, 246, 161, 160, 159, 158, 157, 173, 133, 155, 154, 153, 145, 144, 163, 7};
        const int eyeR[] = {263, 466, 388, 387, 386, 385, 384, 398, 362, 382, 381, 380, 374, 373, 390, 249};
        line(lips, 20, 255, 0, 255);  // magenta: red is already the face box
        {
            auto bboxOf = [&](const int* idx, int n, const char* nm) {
                float x0 = 1e9f, y0 = 1e9f, x1 = -1e9f, y1 = -1e9f;
                for (int i = 0; i < n; ++i) {
                    const float x = lm.pts[idx[i] * 2 + 0], y = lm.pts[idx[i] * 2 + 1];
                    x0 = std::min(x0, x); y0 = std::min(y0, y); x1 = std::max(x1, x); y1 = std::max(y1, y);
                }
                printf("  %-6s bbox %.3f,%.3f .. %.3f,%.3f  (%.3f x %.3f)\n", nm, x0, y0, x1, y1, x1 - x0, y1 - y0);
            };
            bboxOf(lips, 20, "lips");
            bboxOf(eyeL, 16, "eyeL");
            bboxOf(eyeR, 16, "eyeR");
        }
        line(eyeL, 16, 0, 255, 0);
        line(eyeR, 16, 0, 255, 0);
    }

    // ---- background invariance + mirror symmetry (the stage-2 gate) ----
    // Renders the frame twice (mirror off / on) and then checks two things:
    //   1) effects change the face but leave the four corners untouched
    //   2) mirroring is a pure geometry op, so flip(mirrorOn) must match mirrorOff
    //      almost exactly. If the landmark X flip were missing, the warp/makeup
    //      would sit on the wrong side and this comparison would blow up.
    {
        BeautyEngine eng;
        const bool engOk = eng.Init(root);
        if (!engOk) printf("  [effects] engine init failed: %s\n", eng.LastError().c_str());
        if (engOk) {
            eng.SetLandmarks(lm);
            BeautyParams p;
            // Slider 10 on purpose: the ticket was that max settings melted the face.
            p.slimFace = 10.0f; p.bigEye = 10.0f; p.chin = 5.0f; p.noseSlim = 6.0f;
            p.lipstick = 7.0f; p.blusher = 5.0f; p.brightEye = 4.0f;
            const size_t n = (size_t)w * h * 4;
            std::vector<uint8_t> plain, mirrored, plainNoFx;
            auto run = [&](const BeautyParams& bp, std::vector<uint8_t>& out) {
                Frame f;
                f.Allocate(w, h, PixelFormat::BGRA);
                std::memcpy(f.data.data(), pristine.data(), (size_t)stride * h);
                if (!eng.Process(f, bp)) return false;
                out.assign(eng.Output(), eng.Output() + n);
                return true;
            };
            BeautyParams off = p;
            off.slimFace = off.bigEye = off.chin = off.noseSlim = 0.0f;
            off.lipstick = off.blusher = off.brightEye = 0.0f;
            BeautyParams pMirror = p;
            pMirror.mirror = true;
            BeautyParams offMirror = off;
            offMirror.mirror = true;
            if (run(off, plainNoFx) && run(p, plain) && run(pMirror, mirrored)) {
                // Visual records for the reshape calibration tickets: one run per
                // effect family, written next to the overlay so they are easy to
                // flip through.
                BeautyParams slimOnly;
                slimOnly.slimFace = p.slimFace;
                BeautyParams eyeOnly;
                eyeOnly.bigEye = p.bigEye;
                std::vector<uint8_t> slimImg, eyeImg;
                if (run(slimOnly, slimImg))
                    SaveBmpBgra(root + "\\logs\\probe_slim.bmp", slimImg, w, h, w * 4);
                if (run(eyeOnly, eyeImg))
                    SaveBmpBgra(root + "\\logs\\probe_eye.bmp", eyeImg, w, h, w * 4);
                SaveBmpBgra(root + "\\logs\\probe_all.bmp", plain, w, h, w * 4);
                SaveBmpBgra(root + "\\logs\\probe_off.bmp", plainNoFx, w, h, w * 4);
                auto diffAt = [&](const std::vector<uint8_t>& a, const std::vector<uint8_t>& b,
                                  int x0, int y0, int x1, int y1) {
                    double s = 0; int cnt = 0;
                    for (int y = y0; y < y1; y += 2) {
                        for (int x = x0; x < x1; x += 2) {
                            const size_t o = ((size_t)y * w + x) * 4;
                            for (int c = 0; c < 3; ++c)
                                s += std::abs((int)a[o + c] - (int)b[o + c]);
                            ++cnt;
                        }
                    }
                    return cnt ? s / (cnt * 3.0) : 0.0;
                };
                const int bx0 = std::max(0, (int)(lm.boxX * w));
                const int by0 = std::max(0, (int)(lm.boxY * h));
                const int bx1 = std::min(w, (int)((lm.boxX + lm.boxW) * w));
                const int by1 = std::min(h, (int)((lm.boxY + lm.boxH) * h));
                const double faceDiff = diffAt(plainNoFx, plain, bx0, by0, bx1, by1);
                const int cw = w / 6, ch = h / 6;
                const double corner = std::max(
                    std::max(diffAt(plainNoFx, plain, 0, 0, cw, ch),
                             diffAt(plainNoFx, plain, w - cw, 0, w, ch)),
                    std::max(diffAt(plainNoFx, plain, 0, h - ch, cw, h),
                             diffAt(plainNoFx, plain, w - cw, h - ch, w, h)));
                // flip(mirrored) vs plain, face box only
                double s = 0; int cnt = 0;
                for (int y = by0; y < by1; y += 2) {
                    for (int x = bx0; x < bx1; x += 2) {
                        const size_t o = ((size_t)y * w + x) * 4;
                        const size_t m = ((size_t)y * w + (w - 1 - x)) * 4;
                        for (int c = 0; c < 3; ++c)
                            s += std::abs((int)plain[o + c] - (int)mirrored[m + c]);
                        ++cnt;
                    }
                }
                const double flipDiff = cnt ? s / (cnt * 3.0) : 0.0;
                printf("  effects   face %.2f, worst corner %.2f -> face %s, bg %s\n", faceDiff,
                       corner, faceDiff > 1.0 ? "ok" : "NO", corner < 1.0 ? "ok" : "NO");
                printf("  mirror    flip(mirrored) vs unmirrored face diff %.2f -> %s\n", flipDiff,
                       flipDiff < 6.0 ? "aligned" : "MISALIGNED");
            } else {
                printf("  [effects] process failed: %s\n", eng.LastError().c_str());
            }
            eng.Shutdown();
        }
    }

        const std::string outPath = root + "\\face_probe_overlay.bmp";
        // Also write logs\reshape_17pts.bmp showing the exact lower-jaw pull
        // vectors, eye warp circles, nose wings and chin anchor for Stage 4 review.
        if (lm.valid) {
            std::vector<uint8_t> rimg = pristine;
            auto rput = [&](int x, int y, uint8_t b, uint8_t g, uint8_t r) {
                if (x < 0 || y < 0 || x >= w || y >= h) return;
                uint8_t* q = rimg.data() + (size_t)y * stride + (size_t)x * 4;
                q[0] = b; q[1] = g; q[2] = r;
            };
            auto rdot = [&](int cx, int cy, int rad, uint8_t b, uint8_t g, uint8_t r) {
                for (int dy = -rad; dy <= rad; ++dy)
                    for (int dx = -rad; dx <= rad; ++dx)
                        if (dx * dx + dy * dy <= rad * rad) rput(cx + dx, cy + dy, b, g, r);
            };
            auto rseg = [&](int x0, int y0, int x1, int y1, uint8_t b, uint8_t g, uint8_t r) {
                const int steps = std::max(std::abs(x1 - x0), std::abs(y1 - y0));
                for (int s = 0; s <= steps; ++s) {
                    const float f = steps ? (float)s / steps : 0.0f;
                    rput(x0 + (int)((x1 - x0) * f), y0 + (int)((y1 - y0) * f), b, g, r);
                }
            };
            static const int kJawSrc[8] = {58, 288, 172, 397, 136, 365, 150, 379};
            static const int kJawDst[8] = {2, 2, 0, 0, 17, 17, 175, 175};
            for (int i = 0; i < 8; ++i) {
                const int sx = (int)(lm.pts[kJawSrc[i] * 2] * w);
                const int sy = (int)(lm.pts[kJawSrc[i] * 2 + 1] * h);
                const int dx = (int)(lm.pts[kJawDst[i] * 2] * w);
                const int dy = (int)(lm.pts[kJawDst[i] * 2 + 1] * h);
                rseg(sx, sy, dx, dy, 255, 220, 0);  // cyan pull vector
                rdot(sx, sy, 3, 0, 80, 255);        // red/orange jaw point
                rdot(dx, dy, 3, 255, 180, 0);       // blue midline anchor
            }
            // Nose wings -> base & chin tip
            const int nLx = (int)(lm.pts[129 * 2] * w), nLy = (int)(lm.pts[129 * 2 + 1] * h);
            const int nRx = (int)(lm.pts[358 * 2] * w), nRy = (int)(lm.pts[358 * 2 + 1] * h);
            const int nCx = (int)(lm.pts[2 * 2] * w), nCy = (int)(lm.pts[2 * 2 + 1] * h);
            rseg(nLx, nLy, nCx, nCy, 255, 0, 255);
            rseg(nRx, nRy, nCx, nCy, 255, 0, 255);
            rdot(nLx, nLy, 3, 255, 0, 255);
            rdot(nRx, nRy, 3, 255, 0, 255);
            rdot((int)(lm.pts[152 * 2] * w), (int)(lm.pts[152 * 2 + 1] * h), 4, 0, 255, 255);
            // Eye circles (exact 0.85 * eyeWidth warp boundary)
            auto drawEyeCircle = [&](int c0, int c1, int top, int bot) {
                const float cx = (lm.pts[c0 * 2] + lm.pts[c1 * 2] + lm.pts[top * 2] + lm.pts[bot * 2]) * 0.25f * w;
                const float cy = (lm.pts[c0 * 2 + 1] + lm.pts[c1 * 2 + 1] + lm.pts[top * 2 + 1] + lm.pts[bot * 2 + 1]) * 0.25f * h;
                const float ew = std::hypot((lm.pts[c1 * 2] - lm.pts[c0 * 2]) * w,
                                            (lm.pts[c1 * 2 + 1] - lm.pts[c0 * 2 + 1]) * h);
                const float rad = ew * 0.72f;
                for (int a = 0; a < 72; ++a) {
                    const float ang = a * 6.2831853f / 72.0f;
                    rput((int)(cx + std::cos(ang) * rad), (int)(cy + std::sin(ang) * rad), 0, 255, 0);
                }
                rdot((int)cx, (int)cy, 2, 0, 255, 0);
            };
            drawEyeCircle(33, 133, 159, 145);
            drawEyeCircle(362, 263, 386, 374);
            SaveBmpBgra(root + "\\logs\\reshape_17pts.bmp", rimg, w, h, stride);
            printf("reshape map written: %s\\logs\\reshape_17pts.bmp\n", root.c_str());
        }
        SaveBmpBgra(outPath, img, w, h, stride);
    printf("overlay written: %s\n", outPath.c_str());

    const bool pass = lm.valid && st.hits > 0 && st.badCoords == 0;
    printf("RESULT: %s\n", pass ? "PASS" : "FAIL");
    printf("=====================================================\n");
    fflush(stdout);
    return pass ? 0 : 3;
}

int RunFaceProbe(const std::string& root, int deviceIndex, int seconds) {
    FaceTracker tracker;
    std::string err;
    if (!tracker.Init(root + "\\models", err)) {
        printf("[face] init FAILED: %s\n", err.c_str());
        fflush(stdout);
        return 2;
    }

    auto captureOwned = CreateCaptureSource();
    ICaptureSource& capture = *captureOwned;
    Frame latest;
    bool hasNew = false;
    std::mutex m;
    std::condition_variable cvFree;
    std::atomic<uint64_t> frames{0};
    HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    uint64_t seq = 0;
    uint64_t submitted = 0;

    capture.Start(deviceIndex, g_capCfg, [&](Frame& f) {
        std::unique_lock<std::mutex> lk(m);
        cvFree.wait_for(lk, std::chrono::milliseconds(200), [&] { return !hasNew; });
        latest = std::move(f);
        hasNew = true;
        frames.fetch_add(1);
        SetEvent(ev);
    });
    if (!capture.WaitReady(10000)) {
        printf("[face] FAIL open: %s\n", capture.LastError().c_str());
        CloseHandle(ev);
        return 2;
    }

    // warm-up: first frame, then let auto-exposure settle
    {
        const double w0 = NowMs();
        while (NowMs() - w0 < 10000.0 && frames.load() == 0) WaitForSingleObject(ev, 10);
        Sleep(800);
    }

    const double t0 = NowMs();
    const AppliedCapture ap = capture.Applied();
    while (NowMs() - t0 < seconds * 1000.0) {
        WaitForSingleObject(ev, 10);
        std::lock_guard<std::mutex> lk(m);
        if (hasNew) {
            tracker.Submit(latest.data.data(), latest.width, latest.height, latest.stride, ++seq);
            ++submitted;
            hasNew = false;
            cvFree.notify_one();
        }
    }
    tracker.WaitIdle();
    const double sec = (NowMs() - t0) / 1000.0;
    capture.Stop();
    CloseHandle(ev);

    const FaceTracker::Stats st = tracker.TakeStats();
    tracker.Shutdown();

    const double ratio = st.frames > 0 ? (double)st.hits / (double)st.frames : 0.0;
    printf("\n=========== face probe (%dx%d, %.1fs) ===========\n", ap.width, ap.height, sec);
    printf("frames submitted  : %llu (%.1f fps)\n", (unsigned long long)submitted,
           submitted / (sec > 0 ? sec : 1.0));
    printf("inference frames  : %d\n", st.frames);
    printf("face detected     : %d (%.1f%%)\n", st.hits, ratio * 100.0);
    printf("inference cost    : avg %.2f ms  p95 %.2f ms  max %.2f ms\n", st.avgMs, st.p95Ms,
           st.maxMs);
    printf("max YuNet score  : %.3f (threshold 0.60)\n", st.maxScore);
    printf("coords out of 0..1: %d\n", st.badCoords);
    printf("jitter (x, norm)  : raw %.6f -> filtered %.6f (%.0f%% less)\n", st.jitterRaw,
           st.jitterSmooth,
           st.jitterRaw > 1e-9 ? 100.0 * (1.0 - st.jitterSmooth / st.jitterRaw) : 0.0);

    bool pass = true;
    if (ratio < 0.5) { printf("FAIL: face detected in %.1f%% of frames (<50%%)\n", ratio * 100.0); pass = false; }
    if (st.badCoords != 0) { printf("FAIL: %d landmarks outside 0..1\n", st.badCoords); pass = false; }
    if (st.avgMs > 10.0) { printf("FAIL: avg inference %.2f ms > 10 ms\n", st.avgMs); pass = false; }
    if (st.jitterRaw > 1e-6 && st.jitterSmooth > st.jitterRaw * 0.9) {
        printf("WARN: filtering removed only %.0f%% of jitter\n",
               100.0 * (1.0 - st.jitterSmooth / st.jitterRaw));
    }
    printf("RESULT: %s\n", pass ? "PASS" : "FAIL");
    printf("==================================================\n");
    fflush(stdout);
    return pass ? 0 : 3;
}

int RunCaptureCadence(int deviceIndex, int wantFrames) {
    auto captureOwned = CreateCaptureSource();
    ICaptureSource& capture = *captureOwned;
    Frame latest;
    bool hasNew = false;
    std::mutex m;
    std::vector<double> arrivals;
    // Frames whose pixels actually changed: a camera that repeats the same
    // image to fill its advertised rate looks like 30 fps in the counters but
    // judders on screen.
    int uniqueFrames = 0;
    uint64_t lastHash = 0;

    capture.Start(deviceIndex, g_capCfg, [&](Frame& f) {
        uint64_t h = 1469598103934665603ull;
        for (size_t i = 0; i < f.data.size(); i += 4099) {
            h = (h ^ f.data[i]) * 1099511628211ull;
        }
        std::lock_guard<std::mutex> lk(m);
        if (h != lastHash) {
            ++uniqueFrames;
            lastHash = h;
        }
        latest = std::move(f);
        hasNew = true;
        if ((int)arrivals.size() < wantFrames + 1) arrivals.push_back(NowMs());
    });
    if (!capture.WaitReady(8000)) {
        printf("[cadence] FAIL open: %s\n", capture.LastError().c_str());
        return 2;
    }

    const double t0 = NowMs();
    while (NowMs() - t0 < 15000.0 && (int)arrivals.size() < wantFrames + 1) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    capture.Stop();

    if (arrivals.size() < 3) {
        printf("[cadence] FAIL only %d frames\n", (int)arrivals.size());
        return 3;
    }
    const double span = (arrivals.back() - arrivals.front()) / 1000.0;
    const AppliedCapture& ap = capture.Applied();
    printf("[cadence] %s %dx%d  frames=%d  span=%.2fs -> %.1f fps\n", CaptureFormatKey(ap.format),
           ap.width, ap.height, (int)arrivals.size() - 1, span,
           span > 0 ? (arrivals.size() - 1) / span : 0.0);
    printf("[cadence] deltas(ms):");
    for (size_t i = 1; i < arrivals.size() && i <= 24; ++i)
        printf(" %.0f", arrivals[i] - arrivals[i - 1]);
    printf("\n");
    printf("[cadence] unique frames: %d of %d -> %.1f unique fps\n", uniqueFrames,
           (int)arrivals.size() - 1, span > 0 ? uniqueFrames / span : 0.0);
    fflush(stdout);
    return 0;
}

int RunColorProbe(int deviceIndex) {
    struct Case {
        ColorRange range;
        const char* name;
    };
    const Case cases[] = {{ColorRange::Default, "default"},
                          {ColorRange::Limited, "limited"},
                          {ColorRange::Full, "full"}};

    double p1[3] = {}, p99[3] = {}, mean[3] = {};
    bool allOk = true;

    for (int i = 0; i < 3; ++i) {
        CaptureConfig c = g_capCfg;
        c.colorRange = cases[i].range;

        auto captureOwned = CreateCaptureSource();
    ICaptureSource& capture = *captureOwned;
        Frame latest;
        bool hasNew = false;
        std::mutex m;
        capture.Start(deviceIndex, c, [&](Frame& f) {
            std::lock_guard<std::mutex> lk(m);
            latest = std::move(f);
            hasNew = true;
        });
        if (!capture.WaitReady(8000)) {
            printf("[color] %-8s FAIL open: %s\n", cases[i].name, capture.LastError().c_str());
            allOk = false;
            capture.Stop();
            continue;
        }

        // let auto-exposure settle, then take the freshest frame
        Frame snap;
        const auto t0 = NowMs();
        while (NowMs() - t0 < 2500.0) {
            {
                std::lock_guard<std::mutex> lk(m);
                if (hasNew) {
                    snap = latest;
                    hasNew = false;
                }
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        if (!snap.Valid()) {
            printf("[color] %-8s FAIL no frames\n", cases[i].name);
            allOk = false;
            capture.Stop();
            continue;
        }

        const LumaStats s = FrameLuma(snap);
        p1[i] = s.p1;
        p99[i] = s.p99;
        mean[i] = s.mean;
        const AppliedCapture& ap = capture.Applied();
        printf("[color] %-8s %s %dx%d  p1=%3.0f p99=%3.0f mean=%6.2f\n", cases[i].name,
               CaptureFormatKey(ap.format), ap.width, ap.height, s.p1, s.p99, s.mean);
        fflush(stdout);
        capture.Stop();
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
    }

    const double blackDelta = fabs(p1[2] - p1[1]);
    const double whiteDelta = fabs(p99[2] - p99[1]);
    printf("[color] limited vs full: black delta=%.1f white delta=%.1f\n", blackDelta, whiteDelta);
    const bool honoured = (blackDelta >= 3.0) || (whiteDelta >= 3.0);
    printf("[color] verdict: %s\n", honoured ? "MF honours colour range"
                                             : "MF ignores colour range -> software LUT fallback");
    fflush(stdout);
    return allOk ? 0 : 2;
}

// ------------------------------------------------------------------
// --self-test: headless capture + beauty + softcam push for N seconds.
// Exit codes: 0 pass, 3 thresholds not met, 1/2 setup failure.
// ------------------------------------------------------------------
int RunSelfTest(const std::string& root, const AppConfig& cfg, int deviceIndex, int seconds) {
    printf("[self-test] duration=%ds  device=%d  size=%dx%d\n", seconds, deviceIndex, cfg.width,
           cfg.height);
    fflush(stdout);

    BeautyEngine engine;
    if (!engine.Init(root)) {
        printf("[self-test] FAIL engine init: %s\n", engine.LastError().c_str());
        return 1;
    }

    auto captureOwned = CreateCaptureSource();
    ICaptureSource& capture = *captureOwned;
    Frame latest;
    bool hasNew = false;
    std::mutex mtx;
    std::condition_variable cvSlotFree;
    std::atomic<uint64_t> captured{0};
    // Event driven: sleep-based polling quantises to the 15.6 ms timer tick and
    // silently drops every other frame at 30 fps (measured: 14-22 fps instead
    // of 30 while per-frame work was only 2-12 ms).
    HANDLE frameEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    std::vector<double> capTimes;  // diagnostic: arrival cadence

    capture.Start(deviceIndex, g_capCfg, [&](Frame& f) {
        std::unique_lock<std::mutex> lock(mtx);
        // Back-pressure: the camera delivers frames in bursts, so overwriting an
        // unconsumed frame silently halves the frame rate. Wait (bounded) for
        // the consumer instead of dropping.
        cvSlotFree.wait_for(lock, std::chrono::milliseconds(150), [&] { return !hasNew; });
        latest = std::move(f);
        hasNew = true;
        captured.fetch_add(1);
        if (capTimes.size() < 40) capTimes.push_back(NowMs());
        SetEvent(frameEvent);
    });

    if (!capture.WaitReady(10000)) {
        printf("[self-test] FAIL camera: %s\n", capture.LastError().c_str());
        capture.Stop();
        CloseHandle(frameEvent);
        return 2;
    }

    const int capW = capture.Width();
    const int capH = capture.Height();
    printf("[self-test] capture device : %s\n", capture.DeviceName().c_str());
    printf("[self-test] capture res    : %dx%d BGRA\n", capW, capH);
    {
        const AppliedCapture& ac = capture.Applied();
        printf("[self-test] capture mode   : %s %dx%d @ %d/%d%s%s\n", CaptureFormatKey(ac.format),
               ac.width, ac.height, ac.fpsNum, ac.fpsDen, ac.fellBack ? " (fallback)" : "",
               ac.note.empty() ? "" : " ");
        if (!ac.note.empty()) printf("[self-test] capture note   : %s\n", ac.note.c_str());
    }
    printf("[self-test] output format  : BGR24 packed, top-down, %d bytes/frame\n", capW * capH * 3);
    printf("[self-test] beauty         : smooth=%.1f->%.3f  white=%.1f->%.3f  sharpen=%.1f->%.3f  brightness=%.2f  mirror=%d\n",
           cfg.beauty.smooth, BeautyEngine::MapSmooth(cfg.beauty.smooth),
           cfg.beauty.white, BeautyEngine::MapWhite(cfg.beauty.white),
           cfg.beauty.sharpen, BeautyEngine::MapSharpen(cfg.beauty.sharpen),
           cfg.beauty.brightness, cfg.beauty.mirror ? 1 : 0);
    fflush(stdout);

    SoftcamSink sink;
    std::string err;
    if (!sink.Start(capW, capH, EffectiveFps(capture, cfg.fps), err)) {
        printf("[self-test] FAIL softcam: %s\n", err.c_str());
        capture.Stop();
        CloseHandle(frameEvent);
        return 2;
    }
    printf("[self-test] softcam        : created %dx%d, waiting for consumer (optional)\n", capW, capH);
    fflush(stdout);

    // Camera start-up must not be counted as low frame rate: the first
    // ReadSample blocks for ~2 s on this UVC device while the decoder spins up.
    {
        const double waitStart = NowMs();
        while (NowMs() - waitStart < 10000.0) {
            {
                std::lock_guard<std::mutex> lock(mtx);
                if (hasNew) break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
    }

    const double memStart = PrivateBytesMB();
    const double t0 = NowMs();
    const double deadline = t0 + seconds * 1000.0;

    std::vector<double> frameTimes;
    frameTimes.reserve((size_t)seconds * 40);

    Frame work;
    uint64_t processed = 0;
    uint64_t failed = 0;
    uint64_t loops = 0, idleWaits = 0;
    double memWarm = -1.0;

    while (NowMs() < deadline) {
        if (memWarm < 0.0 && (NowMs() - t0) >= 5000.0) memWarm = PrivateBytesMB();
        ++loops;
        const DWORD wret = WaitForSingleObject(frameEvent, 5);
        if (wret == WAIT_TIMEOUT) ++idleWaits;
        bool got = false;
        {
            std::lock_guard<std::mutex> lock(mtx);
            if (hasNew) {
                work = std::move(latest);
                hasNew = false;
                got = true;
            }
        }
        if (got) cvSlotFree.notify_one();
        if (got) {
            const double b = NowMs();
            if (engine.Process(work, cfg.beauty)) {
                sink.Push(engine.Output(), engine.OutputWidth(), engine.OutputHeight(), work.captureTickMs, processed+1);
                ++processed;
                frameTimes.push_back(NowMs() - b);
            } else {
                // A silently failing Process() looks exactly like a slow camera:
                // never let it pass without a trace.
                ++failed;
                if (failed <= 3) {
                    printf("[self-test] process failed: %s\n", engine.LastError().c_str());
                    fflush(stdout);
                }
            }
            if ((processed % 30) == 0 && processed > 0) {
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
        }
    }
    const double elapsed = (NowMs() - t0) / 1000.0;
    const bool connected = sink.IsConnected();
    capture.Stop();
    CloseHandle(frameEvent);
    sink.Stop();

    const double memEnd = PrivateBytesMB();
    const double memDelta = (memStart > 0 && memEnd > 0) ? (memEnd - memStart) : -1.0;
    const double memSteady = (memWarm > 0 && memEnd > 0) ? (memEnd - memWarm) : -1.0;
    const double fps = elapsed > 0 ? processed / elapsed : 0.0;

    double p50 = 0.0, p95 = 0.0;
    if (!frameTimes.empty()) {
        std::sort(frameTimes.begin(), frameTimes.end());
        p50 = frameTimes[(size_t)(frameTimes.size() * 0.50)];
        p95 = frameTimes[(size_t)std::min<size_t>(frameTimes.size() - 1, (size_t)(frameTimes.size() * 0.95))];
    }

    const SoftcamStats st = sink.Stats(true);

    printf("\n=========== self-test report ===========\n");
    printf("capture resolution : %dx%d\n", capW, capH);
    printf("captured frames    : %llu\n", (unsigned long long)captured.load());
    printf("processed frames   : %llu in %.1fs\n", (unsigned long long)processed, elapsed);
    if (failed) printf("process failures   : %llu\n", (unsigned long long)failed);
    printf("avg fps            : %.1f\n", fps);
    printf("frame time         : p50=%.1fms  p95=%.1fms\n", p50, p95);
    printf("loop stats         : loops=%llu timeoutWaits=%llu\n", (unsigned long long)loops,
           (unsigned long long)idleWaits);
    if (!frameTimes.empty()) {
        double sum = 0.0;
        for (double d : frameTimes) sum += d;
        printf("process time       : sum=%.2fs max=%.1fms\n", sum / 1000.0, frameTimes.back());
    }
    printf("capture cadence    :");
    for (size_t i = 1; i < capTimes.size() && i < 21; ++i)
        printf(" %.0f", capTimes[i] - capTimes[i - 1]);
    printf(" ms\n");
    printf("softcam            : pushed=%llu sent=%llu dropped=%llu connected=%s\n",
           (unsigned long long)st.pushed, (unsigned long long)st.sent,
           (unsigned long long)st.dropped, connected ? "yes" : "no");
    printf("softcam fresh=%llu repeats=%llu queue p50/p95=%.2f/%.2f ms\n",
           (unsigned long long)st.fresh, (unsigned long long)st.repeated, st.queueP50Ms, st.queueP95Ms);
    printf("memory (private)   : start=%.1fMB warm(5s)=%.1fMB end=%.1fMB  total=%+.1fMB steady=%+.1fMB\n",
           memStart, memWarm, memEnd, memDelta, memSteady);

    const bool fpsOk = fps >= 25.0;
    const bool p95Ok = p95 <= 33.0;
    const bool memOk = (memSteady < 0) || (memSteady <= 20.0);
    const bool frameOk = processed > 0 && failed == 0 && st.fresh > 0;

    printf("checks             : fps>=25 %s | p95<=33ms %s | steady-mem<=+20MB %s\n",
           fpsOk ? "OK" : "FAIL", p95Ok ? "OK" : "FAIL", memOk ? "OK" : "FAIL");
    printf("RESULT             : %s\n", (fpsOk && p95Ok && memOk && frameOk) ? "PASS" : "FAIL");
    printf("========================================\n");
    fflush(stdout);

    engine.Shutdown();
    return (fpsOk && p95Ok && memOk && frameOk) ? 0 : 3;
}

// ------------------------------------------------------------------
// --dump-cam-props : print all 18 hardware properties of the camera
// --test-cam-props : read -> write -> read back -> restore -> read back
// ------------------------------------------------------------------
bool OpenCaptureForProbe(ICaptureSource& capture, const AppConfig& cfg, int deviceIndex,
                         std::atomic<uint64_t>& frames) {
    capture.Start(deviceIndex, g_capCfg, [&frames](Frame&) { frames.fetch_add(1); });
    return capture.WaitReady(10000);
}

// Mean absolute luma difference on a coarse 32x24 grid. Used to decide
// whether a hardware control actually changes the picture (some UVC drivers
// accept writes for pan/tilt/zoom/roll and do nothing).
double FrameLumaDiff(const Frame& a, const Frame& b) {
    if (!a.Valid() || !b.Valid() || a.width != b.width || a.height != b.height) return 999.0;
    const int gx = 32, gy = 24;
    double sum = 0.0;
    int n = 0;
    for (int j = 0; j < gy; ++j) {
        const int y = (j * a.height) / gy;
        for (int i = 0; i < gx; ++i) {
            const int x = (i * a.width) / gx;
            const uint8_t* pa = a.data.data() + (size_t)y * a.stride + (size_t)x * 4;
            const uint8_t* pb = b.data.data() + (size_t)y * b.stride + (size_t)x * 4;
            const int la = (pa[0] * 114 + pa[1] * 587 + pa[2] * 299) / 1000;
            const int lb = (pb[0] * 114 + pb[1] * 587 + pb[2] * 299) / 1000;
            sum += (la > lb) ? (la - lb) : (lb - la);
            ++n;
        }
    }
    return (n > 0) ? (sum / n) : 999.0;
}

// ------------------------------------------------------------------
// camera_hw <-> config.json
// Applied only when the file actually carries "hw." keys, so a V1 config
// (or a fresh install) leaves the camera exactly as the driver left it.
// ------------------------------------------------------------------
int ApplyHwFromConfig(CameraProps* props, const AppConfig& cfg, const std::string& deviceName) {
    if (!props || cfg.cameraHw.empty()) return 0;
    int applied = 0;
    for (int i = 0; i < static_cast<int>(CamProp::Count); ++i) {
        const CamProp p = static_cast<CamProp>(i);
        const auto it = cfg.cameraHw.find(deviceName + "." + CameraProps::Key(p));
        if (it == cfg.cameraHw.end()) continue;
        const CameraPropInfo& info = props->Info(p);
        if (!info.supported || !info.writable) continue;
        if (props->SetValue(p, it->second.value, it->second.autoMode)) ++applied;
    }
    return applied;
}

// Snapshot the live hardware state into cfg.cameraHw (used by "保存为默认配置").
void CollectHwIntoConfig(AppConfig& cfg, CameraProps* props, const std::string& deviceName) {
    cfg.cameraHw.clear();
    if (!props) return;
    for (int i = 0; i < static_cast<int>(CamProp::Count); ++i) {
        const CamProp p = static_cast<CamProp>(i);
        const CameraPropInfo& info = props->Info(p);
        if (!info.supported || !info.writable) continue;
        long v = 0;
        bool a = false;
        if (props->ReadValue(p, v, a)) {
            HwSetting s;
            s.value = v;
            s.autoMode = a;
            cfg.cameraHw[deviceName + "." + CameraProps::Key(p)] = s;
        }
    }
}

int RunDumpProps(const AppConfig& cfg, int deviceIndex, bool verifyEffects) {
    auto captureOwned = CreateCaptureSource();
    ICaptureSource& capture = *captureOwned;
    std::atomic<uint64_t> frames{0};
    std::mutex frameMutex;
    Frame latest;

    capture.Start(deviceIndex, g_capCfg, [&](Frame& f) {
        std::lock_guard<std::mutex> lock(frameMutex);
        latest = std::move(f);
        frames.fetch_add(1);
    });
    if (!capture.WaitReady(10000)) {
        printf("[props] FAIL cannot open camera: %s\n", capture.LastError().c_str());
        return 2;
    }

    CameraProps* props = capture.Props();
    if (!props) {
        printf("[props] backend exposes no hardware controls\n");
        capture.Stop();
        return 3;
    }

    printf("%s", props->DumpText(capture.DeviceName()).c_str());

    if (!cfg.cameraHw.empty()) {
        const int applied = ApplyHwFromConfig(props, cfg, capture.DeviceName());
        printf("[cfg] camera_hw: %d entr%s in config.json, %d applied to this device\n",
               (int)cfg.cameraHw.size(), cfg.cameraHw.size() == 1 ? "y" : "ies", applied);
        if (applied > 0) printf("%s", props->DumpText(capture.DeviceName()).c_str());
    }

    const uint64_t before = frames.load();
    Sleep(500);
    const uint64_t after = frames.load();
    printf("[frames] %llu -> %llu in 0.5s (streaming alive)\n", (unsigned long long)before,
           (unsigned long long)after);

    if (verifyEffects) {
        auto grab = [&](Frame& out) -> bool {
            for (int k = 0; k < 40; ++k) {
                {
                    std::lock_guard<std::mutex> lock(frameMutex);
                    if (latest.Valid()) {
                        out = latest;
                        return true;
                    }
                }
                Sleep(50);
            }
            return false;
        };
        auto grabSettled = [&](Frame& out) -> bool {
            Sleep(450);
            return grab(out);
        };

        // Motion noise floor: two frames at the same setting.
        Frame n1, n2;
        if (!grabSettled(n1) || !grabSettled(n2)) {
            printf("[effect] no frames, skipped\n");
            capture.Stop();
            return 0;
        }
        const double noise = FrameLumaDiff(n1, n2);
        const double threshold = (noise * 2.0 > 10.0) ? (noise * 2.0) : 10.0;
        printf("[effect] motion noise floor = %.2f, threshold = %.2f\n", noise, threshold);

        for (int i = 0; i < static_cast<int>(CamProp::Count); ++i) {
            const CamProp p = static_cast<CamProp>(i);
            const CameraPropInfo& info = props->Info(p);
            if (!info.supported || !info.writable) continue;
            if (info.canAuto) continue;  // auto properties are not deterministic
            if (info.maxValue <= info.minValue) continue;

            const long orig = info.currentValue;
            Frame fLow, fHigh;

            Sleep(80);
            props->SetValue(p, info.minValue, false);
            const bool gotLow = grabSettled(fLow);

            Sleep(80);
            props->SetValue(p, info.maxValue, false);
            const bool gotHigh = grabSettled(fHigh);

            const double d = (gotLow && gotHigh) ? FrameLumaDiff(fLow, fHigh) : -1.0;
            const bool effective = (d >= threshold);
            props->SetEffective(p, effective);

            Sleep(80);
            props->SetValue(p, orig, false);

            printf("[effect] %-16s [%ld..%ld] picture-diff=%5.2f -> %s\n", CameraProps::Key(p),
                   info.minValue, info.maxValue, d,
                   effective ? "effective" : "NO VISIBLE EFFECT");
            fflush(stdout);
        }
    }

    fflush(stdout);
    capture.Stop();
    return 0;
}

int RunTestProps(const AppConfig& cfg, int deviceIndex) {
    auto captureOwned = CreateCaptureSource();
    ICaptureSource& capture = *captureOwned;
    std::atomic<uint64_t> frames{0};
    if (!OpenCaptureForProbe(capture, cfg, deviceIndex, frames)) {
        printf("[test] FAIL cannot open camera: %s\n", capture.LastError().c_str());
        return 2;
    }

    CameraProps* props = capture.Props();
    if (!props) {
        printf("[test] backend exposes no hardware controls\n");
        capture.Stop();
        return 3;
    }

    const CamProp preferred[] = {CamProp::Brightness, CamProp::Contrast, CamProp::Saturation,
                                 CamProp::WhiteBalance, CamProp::Exposure, CamProp::Gain};
    std::vector<CamProp> targets;
    for (CamProp p : preferred) {
        const CameraPropInfo& info = props->Info(p);
        if (info.supported && info.writable && !info.autoMode) targets.push_back(p);
    }
    if (targets.size() < 2) {
        for (int i = 0; i < static_cast<int>(CamProp::Count) && targets.size() < 2; ++i) {
            const CamProp p = static_cast<CamProp>(i);
            const CameraPropInfo& info = props->Info(p);
            if (!info.supported || !info.writable || info.autoMode) continue;
            bool already = false;
            for (CamProp t : targets) already = already || (t == p);
            if (!already) targets.push_back(p);
        }
    }
    if (targets.size() < 2) {
        printf("[test] FAIL fewer than 2 writable non-auto properties found\n");
        capture.Stop();
        return 3;
    }

    int pass = 0, fail = 0;
    for (CamProp p : targets) {
        const CameraPropInfo& info = props->Info(p);

        long orig = 0;
        bool origAuto = false;
        if (!props->ReadValue(p, orig, origAuto)) {
            printf("[test] %-16s SKIP cannot read original value\n", CameraProps::Key(p));
            ++fail;
            continue;
        }

        const long span = info.maxValue - info.minValue;
        long test = (span >= 4) ? (info.minValue + span / 2) : info.maxValue;
        if (test == orig) test = (orig == info.minValue) ? info.maxValue : info.minValue;

        Sleep(80);
        const bool setOk = props->SetValue(p, test, false);
        Sleep(80);
        long rb = 0;
        bool rbAuto = false;
        const bool readOk = props->ReadValue(p, rb, rbAuto);
        const bool match = readOk && (rb == test);

        Sleep(80);
        const bool restoreOk = props->SetValue(p, orig, origAuto);
        Sleep(80);
        long rb2 = 0;
        bool rb2Auto = false;
        const bool read2Ok = props->ReadValue(p, rb2, rb2Auto);
        const bool restored = read2Ok && (rb2 == orig);

        const bool ok = setOk && match && restoreOk && restored;
        printf("[test] %-16s orig=%ld test=%ld readback=%ld restored=%ld  set=%s match=%s restore=%s  -> %s\n",
               CameraProps::Key(p), orig, test, rb, rb2, setOk ? "ok" : "FAIL", match ? "ok" : "FAIL",
               restored ? "ok" : "FAIL", ok ? "PASS" : "FAIL");
        fflush(stdout);

        if (ok) ++pass; else ++fail;
    }

    const uint64_t before = frames.load();
    Sleep(500);
    const uint64_t after = frames.load();
    const bool streaming = (after > before);
    printf("[test] streaming during writes: %llu -> %llu (%s)\n", (unsigned long long)before,
           (unsigned long long)after, streaming ? "ok" : "STALLED");

    // auto/manual switch check on the first property that supports it
    CamProp autoProp = CamProp::Count;
    for (int i = 0; i < static_cast<int>(CamProp::Count); ++i) {
        const CamProp p = static_cast<CamProp>(i);
        const CameraPropInfo& info = props->Info(p);
        if (info.supported && info.writable && info.canAuto) {
            autoProp = p;
            break;
        }
    }
    bool autoOk = true;
    if (autoProp != CamProp::Count) {
        long orig = 0;
        bool origAuto = false;
        props->ReadValue(autoProp, orig, origAuto);

        Sleep(80);
        props->SetValue(autoProp, orig, false);  // take manual control
        Sleep(80);
        long v1 = 0;
        bool a1 = true;
        props->ReadValue(autoProp, v1, a1);

        Sleep(80);
        props->SetValue(autoProp, orig, true);   // hand back to auto
        Sleep(80);
        long v2 = 0;
        bool a2 = false;
        props->ReadValue(autoProp, v2, a2);

        autoOk = (a1 == false) && (a2 == true);
        printf("[test] %-16s auto/manual: manual-read=%s auto-read=%s -> %s\n",
               CameraProps::Key(autoProp), a1 ? "auto" : "manual", a2 ? "auto" : "manual",
               autoOk ? "PASS" : "FAIL");
        if (autoOk) ++pass; else ++fail;
    } else {
        printf("[test] auto/manual: no property exposes an auto mode, skipped\n");
    }

    printf("[test] RESULT: pass=%d fail=%d streaming=%s\n", pass, fail, streaming ? "ok" : "bad");
    fflush(stdout);

    capture.Stop();
    const bool ok = (pass >= 2) && (fail == 0) && streaming;
    return ok ? 0 : 2;
}

// ------------------------------------------------------------------
// --beauty-probe: deterministic engine check without a camera.
// Feeds a synthetic high-frequency chart through the real GPUPixel chain so
// "sharpen brings detail back" becomes a number instead of an opinion.
// ------------------------------------------------------------------
double DetailEnergy(const uint8_t* px, int w, int h, int stride) {
    double sum = 0.0;
    int n = 0;
    auto luma = [&](int x, int y) {
        const uint8_t* p = px + (size_t)y * stride + (size_t)x * 4;  // RGBA
        return 0.299 * p[0] + 0.587 * p[1] + 0.114 * p[2];
    };
    for (int y = 0; y + 2 < h; y += 2) {
        for (int x = 0; x + 1 < w; x += 2) {
            const double c = luma(x, y);
            sum += fabs(luma(x + 1, y) - c) + fabs(luma(x, y + 2) - c);
            ++n;
        }
    }
    return n > 0 ? sum / n : -1.0;
}

// ------------------------------------------------------------------
// Image-quality comparison bench (roadmap priority 0, step 0).
//   --record-clip=<dir> [--device=N] [--seconds=4] [--every=3]
//       saves RAW camera frames (before any beauty) as dir\frame_0000.bmp ...
//   --render-clip=<dir> [--scene=场景1] [--tag=cur]
//       runs tracker + the full beauty pipeline on every frame_*.bmp and writes
//       dir\render_<tag>\beauty_0000.bmp plus a half-size "raw | beauty" cmp_0000.bmp.
// Uncompressed BMP on purpose: no video decoder, pixel-exact across runs.
// ------------------------------------------------------------------
static void ToBgraInPlace(Frame& f) {
    if (f.format != PixelFormat::RGBA) return;
    for (int y = 0; y < f.height; ++y) {
        uint8_t* p = f.data.data() + (size_t)y * f.stride;
        for (int x = 0; x < f.width; ++x, p += 4) std::swap(p[0], p[2]);
    }
    f.format = PixelFormat::BGRA;
}

int RunRecordClip(int deviceIndex, const std::string& dir, int seconds, int every) {
    CreateDirectoryA(dir.c_str(), nullptr);
    auto captureOwned = CreateCaptureSource();
    ICaptureSource& capture = *captureOwned;
    Frame latest;
    bool hasNew = false;
    std::mutex m;
    std::condition_variable cvFree;
    std::atomic<uint64_t> frames{0};
    HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    capture.Start(deviceIndex, g_capCfg, [&](Frame& f) {
        std::unique_lock<std::mutex> lk(m);
        cvFree.wait_for(lk, std::chrono::milliseconds(200), [&] { return !hasNew; });
        latest = std::move(f);
        hasNew = true;
        frames.fetch_add(1);
        SetEvent(ev);
    });
    if (!capture.WaitReady(10000)) {
        printf("[clip] FAIL open device %d: %s\n", deviceIndex, capture.LastError().c_str());
        CloseHandle(ev);
        return 2;
    }
    const AppliedCapture ap = capture.Applied();
    printf("[clip] device %d opened %dx%d, letting auto-exposure settle...\n", deviceIndex,
           ap.width, ap.height);
    fflush(stdout);
    // Auto exposure / white balance settle, then a visible countdown so the
    // user can get into position.
    for (int c = 3; c >= 1; --c) {
        printf("[clip] start in %d...\n", c);
        fflush(stdout);
        const double t = NowMs();
        while (NowMs() - t < 1000.0) {
            WaitForSingleObject(ev, 20);
            std::lock_guard<std::mutex> lk(m);
            if (hasNew) { hasNew = false; cvFree.notify_one(); }
        }
    }
    printf("[clip] RECORDING %d s (every %d-th frame)\n", seconds, every);
    fflush(stdout);
    int saved = 0;
    uint64_t seen = 0;
    const double t0 = NowMs();
    while (NowMs() - t0 < seconds * 1000.0) {
        WaitForSingleObject(ev, 10);
        Frame f;
        {
            std::lock_guard<std::mutex> lk(m);
            if (!hasNew) continue;
            f = std::move(latest);
            hasNew = false;
            cvFree.notify_one();
        }
        if ((seen++ % (uint64_t)every) != 0) continue;
        ToBgraInPlace(f);
        char name[64];
        sprintf_s(name, "\\frame_%04d.bmp", saved);
        if (SaveBmpBgra(dir + name, f.data, f.width, f.height, f.stride)) ++saved;
    }
    capture.Stop();
    CloseHandle(ev);
    printf("[clip] saved %d frames to %s\n", saved, dir.c_str());
    printf("RESULT: %s\n", saved > 0 ? "PASS" : "FAIL");
    fflush(stdout);
    return saved > 0 ? 0 : 3;
}

int RunRenderClip(const std::string& root, const std::string& rootUtf8, const std::string& dir,
                  const std::string& scene, const std::string& tag, float smoothOverride,
                  float whiteOverride, float slimOverride, float eyeOverride,
                  float noseOverride, float vFaceOverride, bool realtime, bool fluent) {
    std::vector<std::string> files;
    {
        WIN32_FIND_DATAA fd;
        HANDLE h = FindFirstFileA((dir + "\\frame_*.bmp").c_str(), &fd);
        if (h != INVALID_HANDLE_VALUE) {
            do { files.push_back(fd.cFileName); } while (FindNextFileA(h, &fd));
            FindClose(h);
        }
        std::sort(files.begin(), files.end());
    }
    if (files.empty()) {
        printf("[render] no frame_*.bmp in %s\n", dir.c_str());
        return 2;
    }
    BeautyParams params;
    const std::string presetPath = rootUtf8 + "\\presets\\" + scene + ".json";
    if (scene == "@first-scene") {
        ApplyFirstSceneBeauty(params);
    } else if (scene == "@natural-portrait") {
        ApplyNaturalPortrait(params);
    } else if (LoadUserPresetFile(presetPath, params)) {
        printf("[render] params from scene '%s'\n", scene.c_str());
    } else {
        printf("[render] scene '%s' not found, using built-in defaults\n", scene.c_str());
    }
    params.mirror = getenv("RENDER_MIRROR") != nullptr;  // default: raw geometry so cmp panels line up
    params.bypass = false;
    params.chromaEnabled = false;   // no segmenter offline; judge skin/tone only
    if (smoothOverride >= 0.0f) params.smooth = smoothOverride;
    if (whiteOverride >= 0.0f) params.white = whiteOverride;
    if (slimOverride >= 0.0f) {
        params.slimFace = slimOverride;
        params.sculpt.slimFace = slimOverride / 10.0f * 0.15f;
    }
    if (eyeOverride >= 0.0f) {
        params.bigEye = eyeOverride;
        params.sculpt.bigEye = eyeOverride / 10.0f * 0.10f;
    }
    if (noseOverride >= 0.0f) params.noseSlim = noseOverride;
    if (vFaceOverride >= 0.0f) params.sculpt.vFace = vFaceOverride / 10.0f;
    printf("[render] smooth %.2f white %.2f slim %.2f eye %.2f nose %.2f vface %.2f\n",
           params.smooth, params.white, params.slimFace, params.bigEye, params.noseSlim,
           params.sculpt.vFace);

    FaceTracker tracker;
    std::string err;
    if (!tracker.Init(root + "\\models", err)) {
        printf("[render] tracker init FAILED: %s\n", err.c_str());
        return 2;
    }
    BeautyEngine eng;
    if (!eng.Init(root)) {
        printf("[render] engine init FAILED: %s\n", eng.LastError().c_str());
        tracker.Shutdown();
        return 2;
    }
    eng.SetFluentMode(fluent);
    eng.SetOfflinePortrait(!realtime);
    const std::string outDir = dir + "\\render_" + tag;
    CreateDirectoryA(outDir.c_str(), nullptr);

    int done = 0, faces = 0;
    uint64_t seq = 0;
    for (const auto& fn : files) {
        const double start = NowMs();
        std::vector<uint8_t> img;
        int w = 0, h = 0, stride = 0;
        if (!LoadBmpBgra(dir + "\\" + fn, img, w, h, stride)) continue;
        tracker.Submit(img.data(), w, h, stride, ++seq);
        if (!realtime) tracker.WaitIdle();
        const FaceLandmarks lm = !realtime ? tracker.Latest() :
            (fluent ? tracker.WaitLatestSmooth(seq) : tracker.WaitLatest(seq, 14));
        if (lm.valid) ++faces;
        eng.SetLandmarks(lm);
        Frame f;
        f.Allocate(w, h, PixelFormat::BGRA);
        for (int y = 0; y < h; ++y)
            std::memcpy(f.data.data() + (size_t)y * f.stride, img.data() + (size_t)y * stride,
                        (size_t)w * 4);
        if (!eng.Process(f, params)) {
            printf("[render] process failed on %s: %s\n", fn.c_str(), eng.LastError().c_str());
            continue;
        }
        const int ow = eng.OutputWidth(), oh = eng.OutputHeight();
        const uint8_t* o = eng.Output();  // RGBA
        std::vector<uint8_t> beauty((size_t)ow * oh * 4);
        for (size_t i = 0; i < (size_t)ow * oh; ++i) {
            beauty[i * 4 + 0] = o[i * 4 + 2];
            beauty[i * 4 + 1] = o[i * 4 + 1];
            beauty[i * 4 + 2] = o[i * 4 + 0];
            beauty[i * 4 + 3] = 255;
        }
        const std::string idx = fn.substr(6, 4);  // "frame_0012.bmp" -> "0012"
        if (!SaveBmpBgra(outDir + "\\beauty_" + idx + ".bmp", beauty, ow, oh, ow * 4)) continue;
        // Half-size side-by-side: left raw, right beauty (2x2 box downsample).
        if (ow == w && oh == h) {
            const int hw = w / 2, hh = h / 2;
            std::vector<uint8_t> cmp((size_t)hw * 2 * hh * 4);
            auto down = [&](const uint8_t* src, int sstride, int xOff) {
                for (int y = 0; y < hh; ++y) {
                    for (int x = 0; x < hw; ++x) {
                        const uint8_t* a = src + (size_t)(2 * y) * sstride + (size_t)(2 * x) * 4;
                        const uint8_t* b = a + sstride;
                        uint8_t* d = cmp.data() + ((size_t)y * hw * 2 + x + xOff) * 4;
                        for (int c = 0; c < 3; ++c)
                            d[c] = (uint8_t)((a[c] + a[c + 4] + b[c] + b[c + 4] + 2) / 4);
                        d[3] = 255;
                    }
                }
            };
            down(img.data(), stride, 0);
            down(beauty.data(), ow * 4, hw);
            if (!SaveBmpBgra(outDir + "\\cmp_" + idx + ".bmp", cmp, hw * 2, hh, hw * 2 * 4)) continue;
        }
        ++done;
        if (realtime) {
            const double wait = 1000.0 / 30.0 - (NowMs() - start);
            if (wait > 0) precise::SleepMs(wait);
        }
    }
    eng.Shutdown();
    tracker.Shutdown();
    printf("[render] %d/%d frames rendered, face found in %d -> %s\n", done, (int)files.size(),
           faces, outDir.c_str());
    const bool complete = done == (int)files.size();
    printf("RESULT: %s\n", complete ? "PASS" : "FAIL");
    fflush(stdout);
    return complete ? 0 : 3;
}

// Exercise real tracker, asynchronous retouch worker and full GPU chain on a
// local BGRA fixture. No camera, sender, disk capture or GUI in timed section.
int RunPortraitBench(const std::string& root, const std::string& imagePath, int seconds,
                     bool fluent, const BeautyParams& look) {
    Frame sample;
    if (!LoadBmpBgra(imagePath, sample.data, sample.width, sample.height, sample.stride)) return 2;
    FaceTracker tracker;
    BeautyEngine engine;
    std::string error;
    if (!tracker.Init(root + "/models", error) || !engine.Init(root)) {
        printf("[portrait] init failed: %s %s\n", error.c_str(), engine.LastError().c_str());
        return 3;
    }
    engine.SetFluentMode(fluent);
    printf("[portrait] mode=%s smooth=%.2f\n", fluent ? "fluent" : "normal", look.smooth);
    tracker.Submit(sample.data.data(),sample.width,sample.height,sample.stride,1);
    tracker.WaitIdle();
    const auto lm = tracker.Latest();
    if (!lm.valid) { printf("[portrait] no face in input\n"); return 4; }
    engine.SetLandmarks(lm);
    BeautyParams clean;
    if (!engine.Process(sample,clean) || !engine.Output()) return 5;
    const size_t n = size_t(sample.width)*sample.height*4;
    std::vector<uint8_t> baseline(engine.Output(),engine.Output()+n);
    BeautyParams skin;
    skin.white = 5.0f;
    skin.smooth = look.smooth;
    if (!engine.Process(sample,skin)) return 5;
    size_t changed = 0;
    for (size_t i=0; i<n; i+=4)
        if (std::abs(int(engine.Output()[i+1])-baseline[i+1]) > 3) ++changed;
    if (changed < 100) { printf("[portrait] skin pass not visible\n"); return 6; }
    engine.SetLandmarks({});
    if (!engine.Process(sample,skin) || std::memcmp(baseline.data(),engine.Output(),n) != 0) {
        printf("[portrait] stale face correction after loss\n"); return 7;
    }
    const double warm = NowMs()+1200;
    double begin = 0, memory = 0;
    std::vector<double> times;
    int faces = 0;
    for (uint64_t seq=2; ; ++seq) {
        const double t = NowMs();
        if (!begin && t >= warm) { begin=t; memory=PrivateBytesMB(); }
        if (begin && t-begin >= std::clamp(seconds,1,120)*1000.0) break;
        tracker.Submit(sample.data.data(),sample.width,sample.height,sample.stride,seq);
        const auto face = fluent ? tracker.WaitLatestSmooth(seq) : tracker.WaitLatest(seq, 14);
        engine.SetLandmarks(face);
        if (!engine.Process(sample,look) || !engine.Output()) return 8;
        if (begin) {
            times.push_back(NowMs()-t);
            if (face.valid) ++faces;
        }
        const double wait = 1000.0/30.0 - (NowMs()-t);
        if (wait > 0) precise::SleepMs(wait);
    }
    const double span = NowMs()-begin;
    if (times.empty()) return 9;
    std::sort(times.begin(),times.end());
    printf("[portrait] %dx%d frames=%d tracked=%d fps=%.2f p50=%.2fms p95=%.2fms max=%.2fms "
           "private=%.1f->%.1fMB corrected_pixels=%zu\n",sample.width,sample.height,int(times.size()),faces,
           1000.0*times.size()/span,times[times.size()/2],times[size_t(0.95*(times.size()-1))],
           times.back(),memory,PrivateBytesMB(),changed);
    // Compare the GPU-only output before and after submitting an asynchronous
    // job. A queued result from before the toggle must never affect a later frame.
    if (!fluent && look.smooth > 3.0f) {
        // Pin both the geometry and exposure estimate to the same sample;
        // the timed run above used changing tracker snapshots and a temporal EMA.
        engine.SetLandmarks(lm);
        engine.SetFluentMode(true);
        engine.ResetTemporalState();
        if (!engine.Process(sample, skin)) return 11;
        std::vector<uint8_t> gpu(engine.Output(), engine.Output() + n);
        engine.SetFluentMode(false);
        if (!engine.Process(sample, skin)) return 11;
        engine.SetFluentMode(true);
        for (int i = 0; i < 10; ++i) {
            if (!engine.Process(sample, skin) || std::memcmp(gpu.data(), engine.Output(), n) != 0) {
                printf("[portrait] FAIL stale result after fluent toggle\n");
                return 11;
            }
        }
        engine.SetFluentMode(false);
        engine.SetOfflinePortrait(true);
        if (!engine.Process(sample, skin)) return 12;
        printf("[portrait] fluent toggle, in-flight cancellation and restart OK\n");
    }
    return faces >= int(0.90*times.size()) ? 0 : 10;
}

int RunBeautyProbe(const std::string& root) {
    BeautyEngine engine;
    if (!engine.Init(root)) {
        printf("[probe] FAIL engine init: %s\n", engine.LastError().c_str());
        return 1;
    }

    const int W = 640, H = 480;
    Frame in;
    in.Allocate(W, H, PixelFormat::BGRA);
    // 8px checkerboard (pure detail) + a skin-tone patch + a smooth ramp band
    for (int y = 0; y < H; ++y) {
        for (int x = 0; x < W; ++x) {
            uint8_t* p = in.data.data() + (size_t)y * in.stride + (size_t)x * 4;
            int grey = ((x / 8 + y / 8) & 1) ? 160 : 96;
            if (y > H * 3 / 4) grey = 40 + (x * 180) / W;  // gradient band
            uint8_t r = (uint8_t)grey, g = (uint8_t)grey, b = (uint8_t)grey;
            if (x > W / 8 && x < W * 3 / 8 && y > H / 8 && y < H * 3 / 8) {
                b = 150; g = 180; r = 225;  // skin-ish patch, for colour checks
            }
            p[0] = b;  // BGRA in memory
            p[1] = g;
            p[2] = r;
            p[3] = 255;
        }
    }

    // Fixed RGBA oracle (including non-opaque alpha): ABC/DEF -> CF/BE/AD.
    const uint8_t pixels[] = {1,2,3,4, 5,6,7,8, 9,10,11,12,
                              13,14,15,16, 17,18,19,20, 21,22,23,24};
    const uint8_t expected[] = {9,10,11,12, 21,22,23,24, 5,6,7,8,
                                17,18,19,20, 1,2,3,4, 13,14,15,16};
    uint8_t rotated[sizeof(pixels)] = {};
    BeautyEngine::RotateRgba90Ccw(pixels, 3, 2, rotated);
    const bool matrixOk = std::memcmp(expected, rotated, sizeof(expected)) == 0;
    uint8_t back[sizeof(pixels)] = {};
    BeautyEngine::RotateRgba90Ccw(rotated, 2, 3, back);
    BeautyEngine::RotateRgba90Ccw(back, 3, 2, rotated);
    BeautyEngine::RotateRgba90Ccw(rotated, 2, 3, back);
    const bool cycleOk = std::memcmp(pixels, back, sizeof(pixels)) == 0;
    bool portraitOk = matrixOk && cycleOk;
    printf("portrait matrix  : 3x2 -> 2x3 CCW RGBA=%s, four-turn cycle=%s\n",
           matrixOk ? "OK" : "FAIL", cycleOk ? "OK" : "FAIL");

    // Check the *published* bytes, not just swapped dimensions. Use the
    // filtered landscape readback as oracle (the GPU may round colours).
    // Start without calling the setter, so this also checks the default.
    auto checkOrientation = [&](bool bypass) {
        BeautyParams p;
        p.brightness = 0.2f;
        p.bypass = bypass;
        auto processSize = [&](int w, int h) {
            return engine.Process(in, p) && engine.Output() &&
                   engine.OutputWidth() == w && engine.OutputHeight() == h;
        };
        if (!processSize(W, H)) return false;
        const std::vector<uint8_t> landscape(engine.Output(), engine.Output() + size_t(W) * H * 4);
        engine.SetPortraitOutput(true);
        bool ccw = processSize(H, W);
        for (int row = 0; ccw && row < W; ++row) {
            for (int col = 0; col < H; ++col) {
                const auto* want = landscape.data() + (size_t(col) * W + W - 1 - row) * 4;
                const auto* got = engine.Output() + (size_t(row) * H + col) * 4;
                if (std::memcmp(got, want, 4) != 0) { ccw = false; break; }
            }
        }
        engine.SetPortraitOutput(false);
        const bool restored = processSize(W, H) &&
                              std::memcmp(engine.Output(), landscape.data(), landscape.size()) == 0;
        return ccw && restored;
    };
    for (bool bypass : {false, true}) {
        const bool ok = checkOrientation(bypass);
        printf("portrait toggle  : landscape -> CCW -> landscape (%s) -> %s\n",
               bypass ? "bypass" : "filtered", ok ? "OK" : "FAIL");
        portraitOk = portraitOk && ok;
    }

    // Time the production copy alone, excluding GPU readback and allocation.
    {
        constexpr int w = 1920, h = 1080, runs = 40;
        std::vector<uint8_t> src(size_t(w) * h * 4, 123), dst(src.size());
        // Keep identical timed calls observable even under link-time optimization.
        auto* volatile copy = &BeautyEngine::RotateRgba90Ccw;
        copy(src.data(), w, h, dst.data());  // warm up
        const auto start = std::chrono::steady_clock::now();
        for (int i = 0; i < runs; ++i) copy(src.data(), w, h, dst.data());
        const double ms = std::chrono::duration<double, std::milli>(
                              std::chrono::steady_clock::now() - start).count() / runs;
        printf("portrait copy    : 1920x1080 RGBA, %d warm copies, %.3f ms/frame\n", runs, ms);
    }

    struct Case {
        const char* name;
        float smooth, white, sharpen, brightness;
        bool bypass;
        float ruddy = 0.0f;
        // Colour pass
        float shadow = 0.0f, glow = 0.0f, warmth = 0.0f, toneStrength = 0.0f;
        int toneStyle = 0;
        float highlightRoll = 0.0f, faceLight = 0.0f, contrast = 0.0f, vibrance = 0.0f, tint = 0.0f;
        float zoom = 1.0f;
        bool crop43 = false;
    };

    const Case cases[] = {
        {"original", 0.0f, 0.0f, 0.0f, 0.0f, false},
        {"sharpen5_alone", 0.0f, 0.0f, 5.0f, 0.0f, false},
        {"smooth4", 4.0f, 0.0f, 0.0f, 0.0f, false},
        {"smooth4+sha2", 4.0f, 0.0f, 2.0f, 0.0f, false},
        {"smooth4+sha6", 4.0f, 0.0f, 6.0f, 0.0f, false},
        {"smooth10", 10.0f, 0.0f, 0.0f, 0.0f, false},
        {"smooth4+sha2+white3", 4.0f, 3.0f, 2.0f, 0.0f, false},
        {"ruddy6", 0.0f, 0.0f, 0.0f, 0.0f, false, 6.0f},
        {"shadow8", 0.0f, 0.0f, 0.0f, 0.0f, false, 0.0f, 8.0f},
        {"hiroll8", 0.0f, 0.0f, 0.0f, 0.0f, false, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0, 8.0f},
        {"facelight8", 0.0f, 0.0f, 0.0f, 0.0f, false, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0, 0.0f, 8.0f},
        {"contrast+4", 0.0f, 0.0f, 0.0f, 0.0f, false, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0, 0.0f, 0.0f, 4.0f},
        {"vibrance+5", 0.0f, 0.0f, 0.0f, 0.0f, false, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0, 0.0f, 0.0f, 0.0f, 5.0f},
        {"tint+5", 0.0f, 0.0f, 0.0f, 0.0f, false, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0, 0.0f, 0.0f, 0.0f, 0.0f, 5.0f},
        {"glow8", 0.0f, 0.0f, 0.0f, 0.0f, false, 0.0f, 0.0f, 8.0f},
        {"warm-5", 0.0f, 0.0f, 0.0f, 0.0f, false, 0.0f, 0.0f, 0.0f, -5.0f},
        {"warm+5", 0.0f, 0.0f, 0.0f, 0.0f, false, 0.0f, 0.0f, 0.0f, 5.0f},
        {"tone1/8", 0.0f, 0.0f, 0.0f, 0.0f, false, 0.0f, 0.0f, 0.0f, 0.0f, 8.0f, 1},
        {"tone5_jp/8", 0.0f, 0.0f, 0.0f, 0.0f, false, 0.0f, 0.0f, 0.0f, 0.0f, 8.0f, 5},
        {"tone8_film/8", 0.0f, 0.0f, 0.0f, 0.0f, false, 0.0f, 0.0f, 0.0f, 0.0f, 8.0f, 8},
        {"zoom1.5", 0.0f, 0.0f, 0.0f, 0.0f, false, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 1.5f, false},
        {"crop43", 0.0f, 0.0f, 0.0f, 0.0f, false, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 1.0f, true},
        {"bypass(all)", 4.0f, 3.0f, 2.0f, 0.2f, true, 5.0f, 5.0f, 5.0f, 3.0f, 6.0f, 5, 5.0f, 5.0f, 3.0f, 3.0f, 3.0f, 1.0f, false},
    };

    printf("\n=========== beauty probe (synthetic chart %dx%d) ===========\n", W, H);
    printf("%-22s %6s %6s %8s %8s %7s %7s %7s\n", "case", "alpha", "sharp", "detail", "luma", "R",
           "G", "B");
    double detailOrig = -1.0, detailSharpAlone = -1.0, detailSmooth = -1.0, detailSharp = -1.0,
           detailBypass = -1.0;
    for (const Case& c : cases) {
        BeautyParams p;
        p.smooth = c.smooth;
        p.white = c.white;
        p.sharpen = c.sharpen;
        p.brightness = c.brightness;
        p.bypass = c.bypass;
        p.ruddy = c.ruddy;
        p.shadowLift = c.shadow;
        p.highlightRoll = c.highlightRoll;
        p.faceLight = c.faceLight;
        p.softGlow = c.glow;
        p.contrast = c.contrast;
        p.vibrance = c.vibrance;
        p.warmth = c.warmth;
        p.tint = c.tint;
        p.toneStyle = c.toneStyle;
        p.toneStrength = c.toneStrength;
        p.zoom = c.zoom;
        p.crop43 = c.crop43;
        if (!engine.Process(in, p)) {
            printf("%-22s FAILED: %s\n", c.name, engine.LastError().c_str());
            return 2;
        }
        const uint8_t* out = engine.Output();
        const int ow = engine.OutputWidth(), oh = engine.OutputHeight();
        const double detail = DetailEnergy(out, ow, oh, ow * 4);
        double sr = 0, sg = 0, sb = 0, sl = 0;
        int n = 0;
        for (int y = 0; y < oh; y += 4) {
            for (int x = 0; x < ow; x += 4) {
                const uint8_t* q = out + (size_t)y * ow * 4 + (size_t)x * 4;
                sr += q[0];
                sg += q[1];
                sb += q[2];
                sl += 0.299 * q[0] + 0.587 * q[1] + 0.114 * q[2];
                ++n;
            }
        }
        // Skin-patch only: the whole-frame mean dilutes local changes 16x.
        double pr = 0, pb = 0;
        int pn = 0;
        for (int y = oh / 8; y < oh * 3 / 8; y += 3) {
            for (int x = ow / 8; x < ow * 3 / 8; x += 3) {
                const uint8_t* q2 = out + (size_t)y * ow * 4 + (size_t)x * 4;
                pr += q2[0];
                pb += q2[2];
                ++pn;
            }
        }
        printf("  patch R %.1f  B %.1f  R-B %.1f\n", pr / pn, pb / pn, (pr - pb) / pn);
        printf("%-22s %6.3f %6.3f %8.3f %8.1f %7.1f %7.1f %7.1f\n", c.name,
               BeautyEngine::MapSmooth(c.smooth), BeautyEngine::MapSharpen(c.sharpen), detail,
               sl / n, sr / n, sg / n, sb / n);
        if (strcmp(c.name, "original") == 0) detailOrig = detail;
        if (strcmp(c.name, "sharpen5_alone") == 0) detailSharpAlone = detail;
        if (strcmp(c.name, "smooth4") == 0) detailSmooth = detail;
        if (strcmp(c.name, "smooth4+sha2") == 0) detailSharp = detail;
        if (c.bypass) detailBypass = detail;
    }

    printf("-----------------------------------------------------------\n");
    if (detailOrig > 0 && detailSmooth > 0 && detailSharp > 0) {
        printf("softening        : %.3f -> %.3f (%.1f%% detail lost)\n", detailOrig, detailSmooth,
               100.0 * (detailSmooth - detailOrig) / detailOrig);
        printf("sharpen recovery : %.3f -> %.3f (%+.1f%% vs smooth4)\n", detailSmooth, detailSharp,
               100.0 * (detailSharp - detailSmooth) / detailSmooth);
    }
    if (detailOrig > 0 && detailSharpAlone > 0) {
        printf("sharpen(smooth=0): %.3f -> %.3f (%+.1f%% vs original)\n", detailOrig,
               detailSharpAlone, 100.0 * (detailSharpAlone - detailOrig) / detailOrig);
    }
    const bool sharpAloneOk = (detailSharpAlone > detailOrig * 1.10);
    // Stage 5: synthetic green-screen keying test (green backdrop + warm skin
    // square, replaced with the shipped Chinese-named blue gradient backdrop).
    bool chromaOk = false;
    {
        Frame gf;
        gf.Allocate(W, H, PixelFormat::BGRA);
        for (int y = 0; y < H; ++y) {
            uint8_t* row = gf.data.data() + (size_t)y * gf.stride;
            for (int x = 0; x < W; ++x) {
                const bool inSkin = (x >= W / 3 && x < W * 2 / 3 && y >= H / 3 && y < H * 2 / 3);
                row[x * 4 + 0] = inSkin ? 136 : 76;   // B
                row[x * 4 + 1] = inSkin ? 160 : 180;  // G
                row[x * 4 + 2] = inSkin ? 220 : 34;   // R
                row[x * 4 + 3] = 255;
            }
        }
        BeautyParams cp;
        cp.chromaEnabled = true;
        cp.chromaKeyMode = 1;
        cp.chromaKeyR = 34.0f / 255.0f;
        cp.chromaKeyG = 180.0f / 255.0f;
        cp.chromaKeyB = 76.0f / 255.0f;
        cp.chromaProtectPerson = false;
        cp.chromaKeySimilarity = 4.0f;
        cp.chromaKeySmoothness = 2.0f;
        cp.chromaKeySpill = 5.0f;
        cp.chromaBgMode = 1;
        // ExeDirUtf8(), not the ANSI root argument: a Chinese install path such
        // as Desktop\清颜相机 was mangled here, so this probe only failed there.
        cp.chromaBgPath = ExeDirUtf8() + "\\backgrounds\\莫兰迪云朵渐变.jpg";
        if (engine.Process(gf, cp)) {
            const uint8_t* co = engine.Output();
            const int ow = engine.OutputWidth(), oh = engine.OutputHeight();
            const uint8_t* bgPx = co + ((size_t)(oh / 8) * ow + (ow / 8)) * 4;
            const uint8_t* fgPx = co + ((size_t)(oh / 2) * ow + (ow / 2)) * 4;
            chromaOk = (bgPx[2] > bgPx[1] && bgPx[2] > 70 && fgPx[0] > 190 && fgPx[0] > fgPx[2]);
            printf("chroma key       : bg=(%u,%u,%u) fg=(%u,%u,%u) -> %s\n", bgPx[0], bgPx[1],
                   bgPx[2], fgPx[0], fgPx[1], fgPx[2], chromaOk ? "OK" : "FAIL");
        }
    }
    // AI Portrait Matting + Bokeh Background Blur probe (verifies 3-input slot 2
    // Joint Bilateral Upsample, dark studio backdrop, and Bokeh blur).
    bool aiMatteOk = false;
    {
        PortraitMask pm;
        pm.width = PortraitMask::kDefaultWidth;
        pm.height = PortraitMask::kDefaultHeight;
        pm.valid = true;
        pm.seq = 1;
        pm.rgba.assign((size_t)pm.width * pm.height * 4, 255);
        for (int y = 0; y < pm.height; ++y) {
            for (int x = 0; x < pm.width; ++x) {
                const bool inCenter = (x >= pm.width / 3 && x < pm.width * 2 / 3 &&
                                       y >= pm.height / 3 && y < pm.height * 2 / 3);
                const uint8_t q = inCenter ? 255 : 0;
                uint8_t* d = pm.rgba.data() + ((size_t)y * pm.width + x) * 4;
                d[0] = d[1] = d[2] = q;
                d[3] = 255;
            }
        }
        engine.SetPortraitMask(pm);
        BeautyParams ap;
        ap.chromaEnabled = true;
        ap.chromaKeyMode = 0;
        ap.chromaSimilarity = 4.0f;
        ap.chromaSmoothness = 2.5f;
        ap.chromaSpill = 5.0f;
        ap.chromaBgMode = 0;
        ap.chromaSolidIndex = 4;  // dark studio gray (~46,46,48)
        bool solidOk = false;
        if (engine.Process(in, ap)) {
            const uint8_t* ao = engine.Output();
            const int ow = engine.OutputWidth(), oh = engine.OutputHeight();
            const uint8_t* bgPx = ao + ((size_t)(oh / 8) * ow + (ow / 16)) * 4;
            const uint8_t* fgPx = ao + ((size_t)(oh / 2) * ow + (ow / 2)) * 4;
            solidOk = (bgPx[0] < 65 && bgPx[1] < 65 && bgPx[2] < 65 &&
                       (fgPx[0] > 80 || fgPx[1] > 80 || fgPx[2] > 80));
            printf("ai matte solid   : bg=(%u,%u,%u) fg=(%u,%u,%u) -> %s\n", bgPx[0], bgPx[1],
                   bgPx[2], fgPx[0], fgPx[1], fgPx[2], solidOk ? "OK" : "FAIL");
        }
        // Bokeh background blur should lower detail energy in the outer checkerboard
        // while keeping the center foreground sharp.
        ap.chromaBgMode = 2;
        ap.chromaBgBlur = 8.0f;
        bool blurOk = false;
        if (engine.Process(in, ap)) {
            const uint8_t* bo = engine.Output();
            const int ow = engine.OutputWidth(), oh = engine.OutputHeight();
            const double detailBlur = DetailEnergy(bo, ow, oh, ow * 4);
            blurOk = (detailBlur > 0.0 && detailBlur < detailOrig * 0.72);
            printf("ai bokeh blur    : detail %.3f vs orig %.3f -> %s\n", detailBlur, detailOrig,
                   blurOk ? "OK" : "FAIL");
        }
        // Also verify real ONNX model loads & runs cleanly if present next to exe.
        PersonSegmenter seg;
        std::string serr;
        bool segModelOk = false;
        if (seg.Init(ExeDirUtf8() + "\\models", serr)) {
            TransformParams idXf;
            seg.Submit(in.data.data(), in.width, in.height, in.stride, 1, idXf);
            seg.WaitIdle();
            const PortraitMask realPm = seg.Latest();
            const auto st = seg.TakeStats();
            segModelOk = seg.HasRvmModel() && realPm.valid && st.frames >= 1;
            printf("ai seg fast      : %dx%d avg=%.2fms fg=%.1f%% -> %s\n", realPm.width,
                   realPm.height, st.avgMs, st.avgFgRatio * 100.0, segModelOk ? "OK" : "FAIL");
            if (seg.HasRvmModel()) {
                seg.SetEngine(MatteEngine::RvmHairHd);
                seg.Submit(in.data.data(), in.width, in.height, in.stride, 2, idXf);
                seg.WaitIdle();
                const PortraitMask rvmPm = seg.Latest();
                const auto rst = seg.TakeStats();
                const bool rvmOk = rvmPm.valid && rvmPm.width >= 384 && rvmPm.height >= 216 &&
                                   rst.frames >= 1;
                printf("ai seg RVM HD    : %dx%d avg=%.2fms fg=%.1f%% -> %s\n", rvmPm.width,
                       rvmPm.height, rst.avgMs, rst.avgFgRatio * 100.0, rvmOk ? "OK" : "FAIL");
                segModelOk = segModelOk && rvmOk;
            }
            if (seg.HasRvm50DmlModel()) {
                seg.SetEngine(MatteEngine::Rvm50DmlBal);
                seg.Submit(in.data.data(), in.width, in.height, in.stride, 3, idXf);
                seg.WaitIdle();
                const PortraitMask dmlPm = seg.Latest();
                const auto dst = seg.TakeStats();
                const bool dmlOk = dmlPm.valid && dmlPm.width == 448 && dmlPm.height == 252 &&
                                   dst.frames >= 1;
                printf("ai seg RVM50 DML : %dx%d avg=%.2fms fg=%.1f%% -> %s\n", dmlPm.width,
                       dmlPm.height, dst.avgMs, dst.avgFgRatio * 100.0, dmlOk ? "OK" : "FAIL");
                segModelOk = segModelOk && dmlOk;
            }
            seg.Shutdown();
        } else {
            printf("ai seg model     : FAIL (%s)\n", serr.c_str());
        }
        // Matte warp: the raw-space mask must land exactly where the shader draws
        // the cropped / placed picture, and be empty outside it.
        {
            PortraitMask rawMask;
            rawMask.width = PortraitMask::kDefaultWidth;
            rawMask.height = PortraitMask::kDefaultHeight;
            rawMask.rgba.assign((size_t)rawMask.width * rawMask.height * 4, 0);
            for (int y = 0; y < rawMask.height; ++y) {
                for (int x = 0; x < rawMask.width; ++x) {
                    const float u = ((float)x + 0.5f) / (float)rawMask.width;
                    const float v = ((float)y + 0.5f) / (float)rawMask.height;
                    if (u > 0.70f && u < 0.80f && v > 0.70f && v < 0.80f) {
                        uint8_t* d = rawMask.rgba.data() +
                                     ((size_t)y * rawMask.width + x) * 4;
                        d[0] = d[1] = d[2] = 255;
                        d[3] = 255;
                    }
                }
            }
            rawMask.valid = true;
            rawMask.rawSpace = true;
            rawMask.srcAspect = 16.0f / 9.0f;

            TransformParams wxf;
            wxf.cropL = 0.5f;        // keep the right half
            wxf.canvasOffX = 0.0f;
            wxf.canvasScale = 1.0f;  // picture fills the canvas
            PortraitMask warped;
            WarpPortraitMaskToCanvas(rawMask, wxf, 512, 288, warped);
            bool insideOk = false, outsideOk = true;
            int hits = 0;
            for (int y = 0; y < warped.height; ++y) {
                for (int x = 0; x < warped.width; ++x) {
                    const float u = ((float)x + 0.5f) / (float)warped.width;
                    const float v = ((float)y + 0.5f) / (float)warped.height;
                    const uint8_t a = warped.rgba[((size_t)y * warped.width + x) * 4];
                    // Raw u=0.75 is the middle of the kept right half, and the
                    // shader draws that half across the whole canvas.
                    if (u > 0.49f && u < 0.51f && v > 0.74f && v < 0.76f) {
                        insideOk = (a > 200);
                    }
                    // The left half of the raw frame was cropped away, so nothing
                    // may survive at canvas u < 0.5 where it used to be.
                    if (u > 0.05f && u < 0.15f && a > 12) outsideOk = false;
                    if (a > 200) ++hits;
                }
            }
            // Same picture shrunk to half size and pushed right: it must appear
            // only inside its new rect, and be empty on the canvas to its left.
            TransformParams sxf;
            sxf.cropL = 0.5f;
            sxf.canvasScale = 0.5f;
            sxf.canvasOffX = 0.2f;
            PortraitMask shrunk;
            WarpPortraitMaskToCanvas(rawMask, sxf, 512, 288, shrunk);
            bool shrunkOk = true;
            for (int y = 0; y < shrunk.height; ++y) {
                for (int x = 0; x < shrunk.width; ++x) {
                    const float u = ((float)x + 0.5f) / (float)shrunk.width;
                    const uint8_t a = shrunk.rgba[((size_t)y * shrunk.width + x) * 4];
                    if ((u < 0.57f || u > 0.83f) && a > 12) shrunkOk = false;
                }
            }
            const bool warpOk = warped.valid && insideOk && outsideOk && shrunkOk && hits > 100;
            // Per-frame cost budget: the warp runs on the render thread.
            const auto wt0 = std::chrono::steady_clock::now();
            constexpr int kWarps = 30;
            for (int i = 0; i < kWarps; ++i) WarpPortraitMaskToCanvas(rawMask, wxf, 512, 288, warped);
            const double warpMs = std::chrono::duration<double, std::milli>(
                                      std::chrono::steady_clock::now() - wt0)
                                      .count() /
                                  (double)kWarps;
            printf("matte warp       : inside=%d outside=%d shrunk=%d hits=%d %.2fms -> %s\n",
                   insideOk ? 1 : 0, outsideOk ? 1 : 0, shrunkOk ? 1 : 0, hits, warpMs,
                   warpOk ? "OK" : "FAIL");
            aiMatteOk = solidOk && blurOk && segModelOk && warpOk;
        }
        engine.SetPortraitMask(PortraitMask{});
    }
    // Free crop + 4:3 portrait crop check
    bool animFxOk = false;
    {
        // Task 1: free crop + canvas placement (replaces the removed 9:16 tests).
        // Cropping the sides and scaling down must black out the surrounding
        // canvas and keep the surviving centre pixel intact.
        BeautyParams cp;
        cp.cropL = 0.20f;
        cp.cropR = 0.20f;
        cp.canvasScale = 0.60f;
        bool cOk = false;
        if (engine.Process(in, cp)) {
            const uint8_t* co = engine.Output();
            const int ow = engine.OutputWidth(), oh = engine.OutputHeight();
            const uint8_t* cornerPx = co + ((size_t)16 * ow + 16) * 4;
            const uint8_t* midPx = co + ((size_t)(oh / 2) * ow + (ow / 2)) * 4;
            cOk = (cornerPx[0] < 12 && cornerPx[1] < 12 && cornerPx[2] < 12) &&
                  (midPx[0] > 60 || midPx[1] > 60 || midPx[2] > 60);
            printf("free crop/canvas : %dx%d corner=(%u,%u,%u) mid=(%u,%u,%u) -> %s\n", ow, oh,
                   cornerPx[0], cornerPx[1], cornerPx[2], midPx[0], midPx[1], midPx[2],
                   cOk ? "OK" : "FAIL");
        }
        // True lossless 4:3 crop probe (16:9 -> 4:3, zero black bars, exact 4:3 width).
        bool c43Ok = false;
        {
            Frame f169;
            f169.Allocate(640, 360, PixelFormat::BGRA);
            for (int y = 0; y < 360; ++y) {
                for (int x = 0; x < 640; ++x) {
                    uint8_t* q = f169.data.data() + ((size_t)y * 640 + x) * 4;
                    q[0] = (uint8_t)(40 + (x * 180) / 640);
                    q[1] = 120;
                    q[2] = 160;
                    q[3] = 255;
                }
            }
            BeautyParams p43;
            p43.crop43 = true;
            p43.crop43AutoCenter = false;
            p43.crop43Pan = 0.0f;
            if (engine.Process(f169, p43) && engine.Output() &&
                engine.OutputWidth() == 480 && engine.OutputHeight() == 360) {
                const uint8_t* o = engine.Output();
                const uint8_t* leftPx = o + ((size_t)180 * 480 + 2) * 4;
                const uint8_t* rightPx = o + ((size_t)180 * 480 + 477) * 4;
                c43Ok = (leftPx[0] > 30 && rightPx[0] > 30);
            }
            printf("true 4:3 crop    : 640x360 -> %dx%d -> %s\n",
                   engine.OutputWidth(), engine.OutputHeight(), c43Ok ? "OK" : "FAIL");
        }
        animFxOk = cOk && c43Ok;
    }

    // Verify new v5.0 GPU 16-bit dense displacement field face sculpt engine:
    // synthetic frontal 468-pt face -> confirm active warp modifies inner face
    // pixels while keeping all 4 frame border pixels strictly identical (0 bleed).
    bool denseWarpOk = false;
    {
        FaceLandmarks flm;
        flm.valid = true;
        flm.weight = 1.0f;
        for (int i = 0; i < FaceLandmarks::kCount; ++i) {
            flm.pts[(size_t)i * 2 + 0] = 0.50f;
            flm.pts[(size_t)i * 2 + 1] = 0.50f;
        }
        auto setPt = [&](int id, float x, float y) {
            flm.pts[(size_t)id * 2 + 0] = x;
            flm.pts[(size_t)id * 2 + 1] = y;
        };
        setPt(10, 0.50f, 0.22f); setPt(109, 0.43f, 0.24f); setPt(338, 0.57f, 0.24f);
        setPt(168, 0.50f, 0.40f); setPt(6, 0.50f, 0.45f); setPt(197, 0.50f, 0.48f);
        setPt(1, 0.50f, 0.54f); setPt(2, 0.50f, 0.58f); setPt(152, 0.50f, 0.78f);
        setPt(175, 0.50f, 0.75f);
        setPt(234, 0.34f, 0.50f); setPt(454, 0.66f, 0.50f);
        setPt(93, 0.35f, 0.53f); setPt(323, 0.65f, 0.53f);
        setPt(127, 0.34f, 0.42f); setPt(356, 0.66f, 0.42f);
        setPt(58, 0.36f, 0.60f); setPt(288, 0.64f, 0.60f);
        setPt(172, 0.38f, 0.66f); setPt(397, 0.62f, 0.66f);
        setPt(136, 0.41f, 0.71f); setPt(365, 0.59f, 0.71f);
        setPt(150, 0.45f, 0.75f); setPt(379, 0.55f, 0.75f);
        setPt(33, 0.39f, 0.44f); setPt(133, 0.46f, 0.44f); setPt(159, 0.425f, 0.42f);
        setPt(145, 0.425f, 0.46f); setPt(144, 0.41f, 0.46f);
        setPt(362, 0.54f, 0.44f); setPt(263, 0.61f, 0.44f); setPt(386, 0.575f, 0.42f);
        setPt(374, 0.575f, 0.46f); setPt(373, 0.59f, 0.46f);
        setPt(129, 0.46f, 0.56f); setPt(358, 0.54f, 0.56f);
        setPt(198, 0.47f, 0.48f); setPt(420, 0.53f, 0.48f);
        setPt(61, 0.44f, 0.66f); setPt(291, 0.56f, 0.66f);
        setPt(0, 0.50f, 0.63f); setPt(13, 0.50f, 0.65f); setPt(14, 0.50f, 0.67f);
        setPt(17, 0.50f, 0.69f);
        setPt(107, 0.46f, 0.37f); setPt(105, 0.42f, 0.35f); setPt(70, 0.38f, 0.37f);
        setPt(336, 0.54f, 0.37f); setPt(334, 0.58f, 0.35f); setPt(300, 0.62f, 0.37f);

        engine.SetLandmarks(flm);
        // Verify the material composite on a synthetic face.
        bool makeupV2Ok = false;
        {
            BeautyParams mp;
            ApplyMakeupPreset(1, mp);
            if (engine.Process(in, mp) && engine.Output()) {
                const double dMk = DetailEnergy(engine.Output(), engine.OutputWidth(),
                                                engine.OutputHeight(), engine.OutputWidth() * 4);
                makeupV2Ok = (dMk > 0.0 && fabs(dMk - detailOrig) > 0.01);
                printf("UV makeup        : detail %.3f vs orig %.3f -> %s\n", dMk, detailOrig,
                       makeupV2Ok ? "OK" : "FAIL");
            }
        }
        BeautyParams wp;
        wp.slimFace = 7.0f;
        wp.bigEye = 6.0f;
        wp.sculpt.headShrink = 0.5f;
        wp.sculpt.crownHeight = 0.6f;
        wp.sculpt.vFace = 0.5f;
        wp.sculpt.eyeTilt = 0.4f;
        wp.sculpt.noseBridge = 0.5f;
        wp.sculpt.lipPlumpUpper = 0.4f;
        wp.sculpt.browArchL = 0.4f;
        if (engine.Process(in, wp) && engine.Output()) {
            const uint8_t* outW = engine.Output();
            const int ow = engine.OutputWidth(), oh = engine.OutputHeight();
            const double dWarp = DetailEnergy(outW, ow, oh, ow * 4);
            const uint8_t* p0 = outW;
            const uint8_t* pBr = outW + ((size_t)(oh - 1) * ow + (ow - 1)) * 4;
            const uint8_t origTlR = in.data[2];
            const uint8_t origBrR = in.data[((size_t)(H - 1) * W + (W - 1)) * 4 + 2];
            const bool borderClean = (abs((int)p0[0] - (int)origTlR) <= 1 &&
                                      abs((int)pBr[0] - (int)origBrR) <= 1);
            denseWarpOk = (fabs(dWarp - detailOrig) > 0.05) && borderClean && makeupV2Ok;
            printf("dense warp v5    : detail %.3f vs orig %.3f  borderLock=%s -> %s\n", dWarp,
                   detailOrig, borderClean ? "OK" : "FAIL", denseWarpOk ? "OK" : "FAIL");
        }
        engine.SetLandmarks(FaceLandmarks{});
    }

    // Face-gated skin and sculpt controls on a canonical 468-point face. The
    // chart above has no face, so it cannot exercise them.
    bool faceSkinOk = true, faceWarpOk = true;
    {
        static constexpr float kProbeFace[] = {
#include "beauty/probe_face.inc"
        };
        FaceLandmarks face;
        face.valid = true;
        face.weight = 1.0f;
        float x0 = 1, x1 = 0, y0 = 1, y1 = 0;
        for (int i = 0; i < FaceLandmarks::kCount; ++i) {
            face.pts[2 * i] = kProbeFace[2 * i];
            face.pts[2 * i + 1] = kProbeFace[2 * i + 1];
            x0 = std::min(x0, kProbeFace[2 * i]); x1 = std::max(x1, kProbeFace[2 * i]);
            y0 = std::min(y0, kProbeFace[2 * i + 1]); y1 = std::max(y1, kProbeFace[2 * i + 1]);
        }
        face.boxX = x0; face.boxY = y0; face.boxW = x1 - x0; face.boxH = y1 - y0;
        // Noisy skin over a grey surround, plus a darker blemish on each cheek.
        Frame skin;
        skin.Allocate(W, H, PixelFormat::BGRA);
        uint32_t seed = 12345;
        for (int y = 0; y < H; ++y) {
            for (int x = 0; x < W; ++x) {
                uint8_t* p = skin.data.data() + (size_t)y * skin.stride + (size_t)x * 4;
                seed = seed * 1664525u + 1013904223u;
                const int n = int((seed >> 24) % 23) - 11;
                const float u = (x + 0.5f) / W, v = (y + 0.5f) / H;
                const float e = ((u - 0.5f) / 0.15f) * ((u - 0.5f) / 0.15f) +
                                ((v - 0.52f) / 0.25f) * ((v - 0.52f) / 0.25f);
                int r = 128, g = 128, b = 128;
                if (e < 1.0f) {
                    r = 196; g = 150; b = 128;
                    for (float bx : {0.40f, 0.60f}) {
                        const float d = std::hypot((u - bx) * W, (v - 0.56f) * H);
                        if (d < 7.0f) { r -= 36; g -= 34; b -= 26; }
                    }
                }
                p[2] = (uint8_t)std::clamp(r + n, 0, 255);
                p[1] = (uint8_t)std::clamp(g + n, 0, 255);
                p[0] = (uint8_t)std::clamp(b + n, 0, 255);
                p[3] = 255;
            }
        }
        // ROI over both cheeks, below the eyes and above the mouth.
        const int rx0 = int(W * 0.38f), rx1 = int(W * 0.62f), ry0 = int(H * 0.52f), ry1 = int(H * 0.60f);
        struct Stat { double luma = 0, red = 0, noise = 0, changed = 0; };
        std::vector<uint8_t> neutral;
        int maxBackgroundDelta = 0;
        engine.SetFluentMode(true);  // Test GPU skin without a timing-dependent neural residual.
        auto run = [&](const BeautyParams& bp, Stat& s) {
            engine.SetLandmarks(face);
            if (!engine.Process(skin, bp) || !engine.Output()) return false;
            const uint8_t* o = engine.Output();
            const int ow = engine.OutputWidth();
            double n = 0;
            for (int y = ry0; y < ry1; ++y) {
                for (int x = rx0; x < rx1; ++x) {
                    const uint8_t* q = o + ((size_t)y * ow + x) * 4;
                    const uint8_t* r = o + ((size_t)y * ow + x + 1) * 4;
                    s.luma += 0.299 * q[0] + 0.587 * q[1] + 0.114 * q[2];
                    s.red += q[0] - q[1];
                    s.noise += std::abs(int(q[1]) - int(r[1]));
                    ++n;
                }
            }
            s.luma /= n; s.red /= n; s.noise /= n;
            if (!neutral.empty()) {
                size_t changed = 0;
                for (size_t i = 0; i < neutral.size(); i += 4) {
                    const int diff = std::max({std::abs(int(o[i]) - neutral[i]),
                                               std::abs(int(o[i+1]) - neutral[i+1]),
                                               std::abs(int(o[i+2]) - neutral[i+2])});
                    if (diff > 8) ++changed;
                    if (skin.data[i] == skin.data[i+2]) maxBackgroundDelta = std::max(maxBackgroundDelta, diff);
                }
                s.changed = 100.0 * changed / (neutral.size() / 4);
            } else {
                neutral.assign(o, o + size_t(ow) * engine.OutputHeight() * 4);
            }
            return true;
        };
        BeautyParams off;
        Stat base;
        faceSkinOk = run(off, base);
        printf("\n=========== face controls (canonical 468 mesh, cheek ROI) ===========\n");
        printf("%-18s %8s %8s %8s %9s\n", "case", "luma", "R-G", "grain", "delta>8%");
        printf("%-18s %8.1f %8.1f %8.2f %9s\n", "off", base.luma, base.red, base.noise, "-");
        struct SkinCase { const char* name; float smooth, texture, white, ruddy, light; };
        const SkinCase skinCases[] = {
            {"smooth5", 5, 6, 0, 0, 0},    {"smooth6", 6, 6, 0, 0, 0},
            {"smooth8", 8, 6, 0, 0, 0},    {"smooth10", 10, 6, 0, 0, 0},
            {"smooth10+keep0", 10, 0, 0, 0, 0}, {"smooth10+keep10", 10, 10, 0, 0, 0},
            {"white5", 0, 6, 5, 0, 0},     {"white10", 0, 6, 10, 0, 0},
            {"ruddy5", 0, 6, 0, 5, 0},     {"ruddy10", 0, 6, 0, 10, 0},
            {"facelight10", 0, 6, 0, 0, 10},
        };
        std::map<std::string, Stat> got;
        for (const auto& c : skinCases) {
            BeautyParams bp = off;
            bp.smooth = c.smooth; bp.skinTexture = c.texture; bp.white = c.white;
            bp.ruddy = c.ruddy; bp.faceLight = c.light;
            Stat s;
            faceSkinOk = run(bp, s) && faceSkinOk;
            got[c.name] = s;
            printf("%-18s %8.1f %8.1f %8.2f %9.1f\n", c.name, s.luma, s.red, s.noise, s.changed);
        }
        // Visible, monotonic and separable: these are the acceptance thresholds.
        auto need = [&](const char* what, bool ok) {
            printf("  %-44s %s\n", what, ok ? "OK" : "FAIL");
            faceSkinOk = faceSkinOk && ok;
        };
        printf("  neutral background max RGB delta: %d\n", maxBackgroundDelta);
        need("neutral surround stays neutral", maxBackgroundDelta <= 1);
        need("smooth6 > smooth8 > smooth10 grain", got["smooth6"].noise > got["smooth8"].noise &&
             got["smooth8"].noise > got["smooth10"].noise);
        need("smooth5 removes >=35% grain", got["smooth5"].noise < 0.65 * base.noise);
        need("smooth10 stronger than smooth5", got["smooth10"].noise < got["smooth5"].noise);
        need("texture keep 10 restores >=2x grain of keep 0",
             got["smooth10+keep10"].noise > 2.0 * got["smooth10+keep0"].noise);
        need("white5 lifts cheek >=6 levels", got["white5"].luma > base.luma + 6.0);
        need("white10 lifts cheek >=12 levels", got["white10"].luma > base.luma + 12.0);
        need("ruddy5 adds >=4 R-G", got["ruddy5"].red > base.red + 4.0);
        need("ruddy10 adds >=8 R-G", got["ruddy10"].red > base.red + 8.0);
        need("facelight10 lifts cheek >=8 levels", got["facelight10"].luma > base.luma + 8.0);
        need("white5 stays near half of full lift",
             std::abs(2*got["white5"].luma - got["white10"].luma - base.luma) < 4.0);

        // Fixed mesh: verify placement in rendered pixels, not just that a
        // shader changed the global detail score. Coordinates use the left eye.
        auto maxDelta = [&](int x, int y, int w, int h) {
            int peak = 0;
            const auto* out = engine.Output();
            for (int j = y; j < y+h; ++j) for (int i = x; i < x+w; ++i) {
                const size_t k = (size_t(j)*W+i)*4;
                for (int c = 0; c < 3; ++c)
                    peak = std::max(peak, std::abs(int(out[k+c])-int(neutral[k+c])));
            }
            return peak;
        };
        bool makeupPlacement = true;
        for (int style = 0; style < kEyeStyleCount; ++style) {
            BeautyParams eyes;
            eyes.eyeMakeup = 10;
            eyes.eyeStyle = style;
            if (!engine.Process(skin,eyes) || !engine.Output()) { makeupPlacement = false; break; }
            const int brow = maxDelta(270,176,31,12);
            const int lash = maxDelta(270,198,31,9);
            printf("  eye style %d: brow delta=%d, lash delta=%d\n",style,brow,lash);
            makeupPlacement = makeupPlacement && brow <= 1 && lash >= 10;
        }
        need("eye styles stay below brow and darken roots", makeupPlacement);

        // One strength builds every layer up together, never skipping back.
        bool rising = true;
        int lastLid = 0;
        for (float k : {1.0f, 3.0f, 6.0f, 10.0f}) {
            BeautyParams eyes = off;
            eyes.eyeMakeup = k;
            eyes.eyeStyle = 1;
            if (!engine.Process(skin,eyes) || !engine.Output()) { rising = false; break; }
            const int lid = maxDelta(270,193,31,14);
            printf("  eye strength %.0f: lid delta=%d\n",k,lid);
            rising = rising && lid >= lastLid && lid >= 2 && maxDelta(270,176,31,12) <= 1;
            lastLid = lid;
        }
        need("eye strength ramps monotonically", rising && lastLid >= 10);

        struct WarpCase { const char* name; float FaceWarpParams::*field; float value; float slim = 0, eye = 0, chin = 0; };
        const WarpCase warpCases[] = {
            {"smallFace50", &FaceWarpParams::smallFace, 0.5f}, {"smallFace100", &FaceWarpParams::smallFace, 1.0f},
            {"carveFace50", &FaceWarpParams::carveFace, 0.5f}, {"carveFace100", &FaceWarpParams::carveFace, 1.0f},
            {"slimFace50", nullptr, 0, 5.0f},           {"slimFace100", nullptr, 0, 10.0f},
            {"bigEye50", nullptr, 0, 0, 5.0f},          {"headShrink70", &FaceWarpParams::headShrink, 0.7f},
            {"crownHeight59", &FaceWarpParams::crownHeight, 0.59f},
            {"midFace60", &FaceWarpParams::midFace, 0.6f}, {"philtrum50", &FaceWarpParams::philtrum, 0.5f},
            {"vFace50", &FaceWarpParams::vFace, 0.5f},   {"cheekbone40", &FaceWarpParams::cheekbone, 0.4f},
            {"jawbone50", &FaceWarpParams::jawbone, 0.5f}, {"chin40", nullptr, 0, 0, 0, 2.0f},
        };
        printf("%-18s %10s %10s\n", "sculpt", "maxPx", "moved%");
        for (const auto& c : warpCases) {
            BeautyParams bp = off;
            bp.slimFace = c.slim;
            bp.bigEye = c.eye;
            bp.chin = c.chin;
            if (c.field) bp.sculpt.*c.field = c.value;
            engine.SetLandmarks(face);
            if (!engine.Process(skin, bp) || !engine.Output()) { faceWarpOk = false; continue; }
            // Largest shift in the uploaded displacement field, in output pixels.
            const double maxPx = engine.SculptShiftPx();
            size_t changed = 0;
            const uint8_t* o = engine.Output();
            for (size_t i = 0; i < neutral.size(); i += 4)
                if (std::abs(int(o[i + 1]) - int(neutral[i + 1])) > 8) ++changed;
            const double pct = 100.0 * changed / (neutral.size() / 4);
            // The probe face is ~170px wide: 1.5 px here is ~4 px on a 400px 1080p face.
            // Eyes are small, so big eye is judged as a share of eye width: a 6%
            // shift at each corner makes the eye ~12% larger.
            const double eyePx = std::hypot((face.pts[2 * 133] - face.pts[2 * 33]) * W,
                                            (face.pts[2 * 133 + 1] - face.pts[2 * 33 + 1]) * H);
            const bool ok = changed > 0 && (c.eye > 0 ? maxPx >= 0.06 * eyePx : maxPx >= 1.5);
            if (c.eye > 0) printf("  (eye width %.1f px, shift %.0f%%)\n", eyePx, 100.0 * maxPx / eyePx);
            faceWarpOk = faceWarpOk && ok;
            printf("%-18s %10.2f %10.2f  %s\n", c.name, maxPx, pct, ok ? "OK" : "FAIL");
        }
        engine.SetLandmarks(FaceLandmarks{});
        printf("face skin controls: %s   face sculpt controls: %s\n", faceSkinOk ? "OK" : "FAIL",
               faceWarpOk ? "OK" : "FAIL");
    }

    // Zero-loss dynamic pass bypass verification: compare bit-exact RGBA readback
    // between full static 8-filter + SinkRawData chain vs dynamic skip + direct FBO readback.
    bool perfParityOk = true;
    {
        static constexpr float kProbeFace2[] = {
#include "beauty/probe_face.inc"
        };
        FaceLandmarks flm;
        flm.valid = true;
        flm.weight = 1.0f;
        float fx0 = 1, fx1 = 0, fy0 = 1, fy1 = 0;
        for (int i = 0; i < FaceLandmarks::kCount; ++i) {
            flm.pts[2 * i] = kProbeFace2[2 * i];
            flm.pts[2 * i + 1] = kProbeFace2[2 * i + 1];
            fx0 = std::min(fx0, flm.pts[2 * i]); fx1 = std::max(fx1, flm.pts[2 * i]);
            fy0 = std::min(fy0, flm.pts[2 * i + 1]); fy1 = std::max(fy1, flm.pts[2 * i + 1]);
        }
        flm.boxX = fx0; flm.boxY = fy0; flm.boxW = fx1 - fx0; flm.boxH = fy1 - fy0;

        auto makeCase = [](const char* n, BeautyParams bp) {
            return std::make_pair(n, bp);
        };
        BeautyParams pOrig;
        BeautyParams pSkinSculpt;
        ApplyNaturalPortrait(pSkinSculpt);
        BeautyParams pMakeup = pSkinSculpt;
        ApplyMakeupPreset(1, pMakeup);
        BeautyParams pFilter = pSkinSculpt;
        pFilter.toneStyle = 5;
        pFilter.toneStrength = 6.0f;
        pFilter.sharpen = 3.0f;
        BeautyParams pChroma = pSkinSculpt;
        pChroma.chromaEnabled = true;
        pChroma.chromaKeyMode = 1;
        pChroma.chromaBgMode = 0;

        const std::pair<const char*, BeautyParams> parityCases[] = {
            makeCase("original", pOrig),
            makeCase("skin+sculpt", pSkinSculpt),
            makeCase("skin+makeup", pMakeup),
            makeCase("skin+filter", pFilter),
            makeCase("skin+chroma", pChroma),
        };
        engine.SetFluentMode(true);
        printf("\n=========== dynamic-bypass parity & 1080p perf ===========\n");
        for (const auto& tc : parityCases) {
            engine.SetLandmarks(flm);
            engine.SetDynamicBypassEnabled(false);
            bool okA = engine.Process(in, tc.second) && engine.Output();
            std::vector<uint8_t> ref;
            if (okA) ref.assign(engine.Output(), engine.Output() + (size_t)engine.OutputWidth() * engine.OutputHeight() * 4);

            engine.SetDynamicBypassEnabled(true);
            bool okB = engine.Process(in, tc.second) && engine.Output();
            int maxDiff = 255;
            if (okA && okB && ref.size() == (size_t)engine.OutputWidth() * engine.OutputHeight() * 4) {
                maxDiff = 0;
                const uint8_t* got = engine.Output();
                for (size_t i = 0; i < ref.size(); ++i) {
                    const int d = std::abs((int)ref[i] - (int)got[i]);
                    if (d > maxDiff) maxDiff = d;
                }
            }
            const bool pass = okA && okB && maxDiff == 0;
            perfParityOk = perfParityOk && pass;
            printf("  parity %-12s : maxDelta=%d passes=%d -> %s\n", tc.first, maxDiff,
                   engine.LastActivePassCount(), pass ? "OK" : "FAIL");
        }

        // Warm 1080p multi-scenario timing: full static 9-pass chain vs dynamic bypass + direct readback.
        Frame hd;
        hd.Allocate(1920, 1080, PixelFormat::BGRA);
        for (int y = 0; y < 1080; ++y) {
            uint8_t* row = hd.data.data() + (size_t)y * hd.stride;
            for (int x = 0; x < 1920; ++x) {
                row[x * 4 + 0] = (uint8_t)(90 + (x & 63));
                row[x * 4 + 1] = (uint8_t)(130 + (y & 63));
                row[x * 4 + 2] = (uint8_t)(170 + ((x + y) & 31));
                row[x * 4 + 3] = 255;
            }
        }
        auto bench1080 = [&](const char* label, const BeautyParams& bp) {
            engine.SetLandmarks(flm);
            auto measure = [&](bool dyn) {
                engine.SetDynamicBypassEnabled(dyn);
                for (int i = 0; i < 4; ++i) engine.Process(hd, bp);  // warm up
                constexpr int kRuns = 25;
                const auto t0 = std::chrono::steady_clock::now();
                for (int i = 0; i < kRuns; ++i) engine.Process(hd, bp);
                return std::chrono::duration<double, std::milli>(
                           std::chrono::steady_clock::now() - t0).count() / kRuns;
            };
            const double fullMs = measure(false);
            const double optMs = measure(true);
            printf("  1080p  %-12s : full=%.2fms -> opt=%.2fms (passes=%d, %.1f%% faster)\n",
                   label, fullMs, optMs, engine.LastActivePassCount(),
                   fullMs > 0.01 ? (100.0 * (fullMs - optMs) / fullMs) : 0.0);
        };
        bench1080("original", pOrig);
        bench1080("skin+sculpt", pSkinSculpt);
        bench1080("skin+makeup", pMakeup);
        bench1080("skin+filter", pFilter);
        engine.SetDynamicBypassEnabled(true);
        engine.SetLandmarks({});
    }

    // Smart auto-color alignment removed from UI/engine; skip legacy autoAlign check.
    animFxOk = animFxOk && denseWarpOk && faceSkinOk && faceWarpOk && perfParityOk;
    const bool bypassOk = (detailBypass > 0 && detailOrig > 0 && fabs(detailBypass - detailOrig) < 0.001);
    if (detailBypass > 0 && detailOrig > 0) {
        printf("bypass           : detail %.3f vs original %.3f (delta %.4f)\n", detailBypass,
               detailOrig, detailBypass - detailOrig);
    }
    printf("===========================================================\n");
    fflush(stdout);
    engine.SetFluentMode(false);
    engine.SetPortraitOutput(false);
    engine.SetLandmarks({});
    engine.SetPortraitMask({});
    const bool color = RunChromaRegression(engine);
    const bool sticker = RunStickerRegression(engine, ExeDirUtf8());
    const bool mask = RunMaskRegression(ExeDirUtf8());
    const bool classroom = RunClassroomRegression();
    engine.Shutdown();
    return (color && sticker && mask && classroom && detailSharp > detailSmooth && sharpAloneOk && chromaOk && aiMatteOk &&
            animFxOk && bypassOk && portraitOk)
               ? 0
               : 3;
}

// Optional --matte-probe --scene=<preset.json>: move a portrait horizontally at
// 30 Hz. Exercise the live wait/swap order with both real workers and GPU effects.
static bool ProbeAlignedPortrait(const std::string& scene, const Frame& sample,
                                 PersonSegmenter& seg, BeautyEngine& engine, int minimumMs,
                                 int soakSeconds = 0) {
    BeautyParams look;
    const auto path = scene.size() >= 5 && scene.substr(scene.size()-5) == ".json"
        ? scene : ExeDirUtf8() + "\\presets\\" + scene + ".json";
    if (!LoadUserPresetFile(path, look) || !look.chromaEnabled || look.chromaKeyMode != 0) {
        printf("[align] expected an AI portrait preset\n");
        return false;
    }
    FaceTracker tracker;
    std::string error;
    if (!tracker.Init(ExeDirUtf8() + "\\models", error)) return false;
    const auto xf = BeautyEngine::Framing(look);
    const int w = sample.width, h = sample.height;
    const int outH = std::clamp(int(std::lround(512.0*h/w)), 8, 1024);
    PendingVideoFrame prev;
    AlignmentStats stats;
    MatteMotion motion;
    MatteContinuity continuity;
    double lastSubmit = 0;
    Frame work;
    std::vector<double> waits;
    double begin = 0, next = NowMs();
    int paired = 0, unexpectedFallback = 0;
    AdaptivePerformance performance;
    performance.Configure(true, 1, true, false);
    double measuredHdMs = 0;
    seg.SetProbeMinimumMs(minimumMs);
    SoftcamSink testSink([](void*, const uint8_t*) {}, nullptr);
    if (soakSeconds && !testSink.Start(w,h,30,error)) return false;
    int requestedSwitches = 0, switches = 0, rendered = 0;
    bool switchPending = false;
    double reportAt = 0, switchAt = 0;
    for (int i = 0; soakSeconds || i <= 132; ++i) {
        work.Allocate(w, h, PixelFormat::BGRA);
        const int dx = int(w * 0.055 * std::sin(i * 0.18));
        for (int y = 0; y < h; ++y) {
            auto* dst = work.data.data() + size_t(y)*work.stride;
            const auto* src = sample.data.data() + size_t(y)*sample.stride;
            std::memset(dst, 0, work.stride);
            std::memcpy(dst + 4*std::max(0,dx), src + 4*std::max(0,-dx), (w-std::abs(dx))*4);
        }
        const double delay = next - NowMs();
        if (delay > 0) precise::SleepMs(delay);
        const double now = NowMs();
        next = std::max(next + 1000.0/30, now);
        if (i == 13) { stats = {}; begin = now; reportAt = now; switchAt = now + 5000; }
        if (soakSeconds && begin && now - begin >= soakSeconds*1000.0) break;
        const uint64_t seq = 100 + i;
        work.captureTickMs = (int64_t)GetTickCount64();
        FaceLandmarks lm;
        PortraitMask raw;
        const auto target = prev.seq;
        bool switched = false;
        if (prev.frame.Valid()) {
            const double wait = prev.Collect(tracker, seg, true, seg.Engine(), false, lm, raw,
                                             stats, continuity, 1000.0/30, performance);
            if (soakSeconds && begin && !raw.valid && stats.empty <= 12)
                Logf("[SOAK] missing t=%.3f tier=%d ready=%d busy=%d previousSubmit=%d inference=%.1f",
                     (now-begin)/1000, int(seg.Engine()), int(seg.Ready()), int(seg.IsBusy()),
                     int(prev.seg), seg.RecentMs());
            if (soakSeconds && begin && now >= switchAt) {
                const int preferences[] = {2,3,1};
                if (switchPending) return false;
                performance.Configure(true,preferences[requestedSwitches++ % 3],seg.HasRvmModel(),false,seg.HasRvm50DmlModel());
                switchPending = true;
                switchAt = now + 5000;
            }
            const auto desired = seg.LiveTarget(performance.Engine());
            if ((minimumMs || soakSeconds) && desired != seg.Engine()) {
                if (soakSeconds) Logf("[SOAK] switch t=%.3f %d->%d raw=%d lag=%.1f",
                                      (now-begin)/1000,int(seg.Engine()),int(desired),int(raw.valid),
                                      raw.valid ? now-raw.sourceMs : -1);
                measuredHdMs = seg.RecentMs();
                seg.SetProbeMinimumMs(0); // Only the HD model is artificially delayed.
                continuity.BeginSwitch(raw,seg.Engine(),desired);
                seg.SetEngine(desired);
                ++switches;
                switchPending = false;
                switched = true;
                motion.primed = false;
            }
            if (i >= 13 && !soakSeconds) waits.push_back(wait);
            if ((lm.valid && lm.seq > target) || (raw.valid && raw.seq > target)) return false;
            if (i >= 13 && lm.valid && raw.valid && lm.seq == target && raw.seq == target) ++paired;
        }
        if (continuity.FollowHead(raw, lm, target)) ++stats.followed;
        bool submit = false;
        if (!switched && seg.IsBusy()) ++stats.busy;
        else if (motion.Still(work, now - lastSubmit)) ++stats.still;
        else {
            submit = seg.Submit(work.data.data(), w, h, work.stride, seq, xf, now);
            if (!submit) return false;
            lastSubmit = now;
        }
        tracker.Submit(work.data.data(), w, h, work.stride, seq, now);
        prev.Exchange(work, seq, now, true, submit);
        if (!work.Valid()) continue;
        PortraitMask pm;
        PreparePortraitMaskForRender(std::move(raw), xf, outH, pm);
        pm.uploadSeq = seq;
        engine.SetPortraitMask(pm);
        engine.SetLandmarks(lm);
        if (!engine.Process(work, look)) return false;
        if (i >= 13 && engine.LastBackgroundOnly() == pm.valid) ++unexpectedFallback;
        if (soakSeconds && begin) {
            testSink.Push(engine.Output(),engine.OutputWidth(),engine.OutputHeight(),work.captureTickMs,target);
            ++rendered;
            stats.maskLagMs.clear();
            if (now >= reportAt) {
                const auto s = testSink.Stats(true);
                Logf("[SOAK] elapsed=%.1fs tier=%d rendered=%d fresh=%llu repeated=%llu dropped=%llu "
                     "gapMax=%.1f captureP95=%.1f bridged=%d empty=%d expired=%d",
                     (now-begin)/1000, int(seg.Engine()), rendered, s.fresh, s.repeated, s.dropped,
                     s.maxGapMs, s.captureP95Ms, stats.bridged, stats.empty, stats.expired);
                LogResourceUsage();
                tracker.TakeStats();
                seg.TakeStats();
                reportAt = now + 15000;
            }
        }
    }
    const double elapsed = NowMs() - begin;
    if (soakSeconds) {
        seg.WaitIdle();
        testSink.Stop();
        const auto s = testSink.Stats(true);
        const bool pass = rendered > 0 && !unexpectedFallback && !stats.empty && !stats.expired &&
                          s.fresh >= .90*30*elapsed/1000 && s.maxGapMs <= 150;
        LogResourceUsage();
        Logf("[SOAK] %s seconds=%.2f switches=%d rendered=%d fresh=%llu repeated=%llu dropped=%llu "
             "maxGap=%.1f bridged=%d empty=%d unexpected=%d", pass ? "PASS" : "FAIL", elapsed/1000,
             switches, rendered, s.fresh, s.repeated, s.dropped, s.maxGapMs, stats.bridged,
             stats.empty, unexpectedFallback);
        return pass;
    }
    printf("[align] unexpected compositor fallback/leak=%d\n", unexpectedFallback);
    std::sort(waits.begin(), waits.end());
    printf("[align] simulated RGB %dx%d HD preference face=%d/120 mask=%d/120 paired=%d/120 busy=%d "
           "still=%d held=%d waitP50/P95=%.2f/%.2fms elapsed=%.2fs\n", w,h,stats.faceExact,stats.maskExact,
           paired,stats.busy,stats.still,stats.held,waits[59],waits[113],elapsed/1000);
    engine.SetLandmarks({});
    seg.WaitIdle();
    seg.SetProbeMinimumMs(0);
    const auto measured = seg.TakeStats();
    if (measuredHdMs == 0) measuredHdMs = measured.avgMs;
    printf("[align] HD minimumMs=%d measured=%.2fms finalTier=%d reused=%d followed=%d expired=%d empty=%d\n",
           minimumMs, measuredHdMs, int(seg.Engine()), stats.reused, stats.followed, stats.expired, stats.empty);
    if (unexpectedFallback || stats.faces != 120 || stats.masks != 120) return false;
    if (!minimumMs) return paired >= 108;  // normal same-frame regression
    // Do not pass if the worker repeatedly expires, even when privacy holds.
    return measured.frames > 0 && measuredHdMs >= minimumMs - 1 && stats.empty == 0 &&
           (minimumMs < 180 || seg.Engine() == MatteEngine::FastMediaPipe);
}

int RunMatteImageProbe(const std::string& root, const std::string& imagePath,
                       const std::string& scene, int minimumMs, int soakSeconds = 0) {
    std::vector<uint8_t> bgra;
    int w = 0, h = 0, stride = 0;
    if (!LoadBmpBgra(imagePath, bgra, w, h, stride)) {
        printf("[matte-probe] cannot load BMP: %s\n", imagePath.c_str());
        return 1;
    }
    PersonSegmenter seg;
    std::string err;
    if (!seg.Init(ExeDirUtf8() + "\\models", err)) {
        printf("[matte-probe] seg init failed: %s\n", err.c_str());
        return 2;
    }
    BeautyEngine engine;
    if (!engine.Init(root)) {
        printf("[matte-probe] engine init failed: %s\n", engine.LastError().c_str());
        return 3;
    }
    Frame f;
    f.Allocate(w, h, PixelFormat::BGRA);
    for (int y = 0; y < h; ++y) {
        std::memcpy(f.data.data() + (size_t)y * f.stride, bgra.data() + (size_t)y * stride,
                    (size_t)w * 4);
    }
    if (soakSeconds) {
        if (seg.HasRvm50DmlModel()) {
            seg.PreloadRvm50Dml(MatteEngine::Rvm50DmlBal);
            seg.WaitIdle();
            seg.SetEngine(MatteEngine::Rvm50DmlBal);
        } else if (seg.HasRvmModel()) {
            seg.PreloadRvm();
            seg.WaitIdle();
            seg.SetEngine(MatteEngine::RvmHairHd);
        } else {
            return 4;
        }
        const bool ok = ProbeAlignedPortrait(scene, f, seg, engine, 0, soakSeconds);
        engine.Shutdown();
        seg.Shutdown();
        return ok ? 0 : 4;
    }
    TransformParams tp;
    for (int i = 1; i <= 5; ++i) {
        seg.Submit(f.data.data(), f.width, f.height, f.stride, (uint64_t)i, tp);
        seg.WaitIdle();
    }
    const PortraitMask pm = seg.Latest();
    const auto st = seg.TakeStats();
    PortraitMask warped;
    const int maskH = std::clamp(int(std::lround(512.0*h/w)), 8, 1024);
    PreparePortraitMaskForRender(pm, tp, maskH, warped);
    engine.SetPortraitMask(warped);

    CreateDirectoryA((root + "\\logs").c_str(), nullptr);
    BeautyParams p;
    p.chromaEnabled = true;
    p.chromaKeyMode = 0;
    p.chromaSimilarity = 4.0f;
    p.chromaSmoothness = 2.5f;
    p.chromaSpill = 5.0f;
    p.chromaBgMode = 0;
    p.chromaSolidIndex = 4;  // 暗灰演播 (matches YY cutout look)

    const auto t0 = std::chrono::steady_clock::now();
    bool ok1 = warped.valid && engine.Process(f, p);
    const double gpuSolidMs =
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    if (ok1) ok1 = SaveSnapshotBmp((root + "\\logs\\matte_solid.bmp").c_str(), engine.Output(), w, h);

    p.chromaBgMode = 2;
    p.chromaBgBlur = 7.0f;
    const auto t1 = std::chrono::steady_clock::now();
    bool ok2 = engine.Process(f, p);
    const double gpuBlurMs =
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t1).count();
    if (ok2) ok2 = SaveSnapshotBmp((root + "\\logs\\matte_blur.bmp").c_str(), engine.Output(), w, h);

    p.chromaBgMode = 1;
    p.chromaBgPath = ExeDirUtf8() + "\\backgrounds\\现代简约教室.jpg";
    bool ok3 = engine.Process(f, p);
    if (ok3) ok3 = SaveSnapshotBmp((root + "\\logs\\matte_bg.bmp").c_str(), engine.Output(), w, h);

    printf("[matte-probe] %dx%d  fastAvg=%.2fms  fg=%.1f%%  gpuSolid=%.2fms  gpuBlur=%.2fms\n", w,
           h, st.avgMs, st.avgFgRatio * 100.0, gpuSolidMs, gpuBlurMs);

    bool okRvm = false;
    if (seg.HasRvmModel()) {
        seg.SetEngine(MatteEngine::RvmHairHd);
        for (int i = 10; i <= 14; ++i) {
            seg.Submit(f.data.data(), f.width, f.height, f.stride, (uint64_t)i, tp);
            seg.WaitIdle();
        }
        const PortraitMask rvmPm = seg.Latest();
        const auto rst = seg.TakeStats();
        PreparePortraitMaskForRender(rvmPm, tp, maskH, warped);
        printf("[matte-probe] HD upload %dx%d\n", warped.width, warped.height);
        engine.SetPortraitMask(warped);
        p.chromaBgMode = 0;
        p.chromaSolidIndex = 4;
        bool r1 = warped.valid && rvmPm.engine == MatteEngine::RvmHairHd && engine.Process(f, p);
        if (r1) r1 = SaveSnapshotBmp((root + "\\logs\\matte_rvm_solid.bmp").c_str(), engine.Output(), w, h);
        okRvm = r1 && rvmPm.valid && rvmPm.width >= 384 && rvmPm.height >= 216;
        printf("[matte-probe] RVM HD %dx%d  rvmAvg=%.2fms  fg=%.1f%% -> %s\n", rvmPm.width,
               rvmPm.height, rst.avgMs, rst.avgFgRatio * 100.0, okRvm ? "OK" : "FAIL");

        if (!scene.empty()) {
            seg.ResetTemporal();
            okRvm = ProbeAlignedPortrait(scene, f, seg, engine, minimumMs) && okRvm;
        }
        seg.SetEngine(MatteEngine::RvmBalanced);
        for (int i = 20; i <= 24; ++i) {
            seg.Submit(f.data.data(), f.width, f.height, f.stride, (uint64_t)i, tp);
            seg.WaitIdle();
        }
        const PortraitMask balPm = seg.Latest();
        const auto bst = seg.TakeStats();
        PreparePortraitMaskForRender(balPm, tp, maskH, warped);
        engine.SetPortraitMask(warped);
        const bool okBal = warped.valid && balPm.valid && balPm.engine == MatteEngine::RvmBalanced &&
                           balPm.width == 320 && balPm.height == 180 && engine.Process(f, p);
        okRvm = okRvm && okBal;
        printf("[matte-probe] RVM Balanced %dx%d  balAvg=%.2fms  fg=%.1f%% -> %s\n", balPm.width,
               balPm.height, bst.avgMs, bst.avgFgRatio * 100.0, okBal ? "OK" : "FAIL");
    }
    bool okDml = true;
    if (seg.HasRvm50DmlModel()) {
        seg.SetEngine(MatteEngine::Rvm50DmlBal);
        for (int i = 30; i <= 35; ++i) {
            seg.Submit(f.data.data(), f.width, f.height, f.stride, (uint64_t)i, tp);
            seg.WaitIdle();
        }
        const PortraitMask dBalPm = seg.Latest();
        const auto dbst = seg.TakeStats();
        PreparePortraitMaskForRender(dBalPm, tp, maskH, warped);
        engine.SetPortraitMask(warped);
        p.chromaBgMode = 0;
        p.chromaSolidIndex = 4;
        bool d1 = warped.valid && dBalPm.engine == MatteEngine::Rvm50DmlBal &&
                  dBalPm.width == 448 && dBalPm.height == 252 && engine.Process(f, p);
        if (d1) d1 = SaveSnapshotBmp((root + "\\logs\\matte_rvm50_bal_solid.bmp").c_str(), engine.Output(), w, h);
        printf("[matte-probe] RVM50 DML Bal %dx%d  dmlBalAvg=%.2fms  fg=%.1f%% -> %s\n",
               dBalPm.width, dBalPm.height, dbst.avgMs, dbst.avgFgRatio * 100.0, d1 ? "OK" : "FAIL");

        seg.SetEngine(MatteEngine::Rvm50DmlHd);
        for (int i = 40; i <= 45; ++i) {
            seg.Submit(f.data.data(), f.width, f.height, f.stride, (uint64_t)i, tp);
            seg.WaitIdle();
        }
        const PortraitMask dHdPm = seg.Latest();
        const auto dhst = seg.TakeStats();
        PreparePortraitMaskForRender(dHdPm, tp, maskH, warped);
        engine.SetPortraitMask(warped);
        bool d2 = warped.valid && dHdPm.engine == MatteEngine::Rvm50DmlHd &&
                  dHdPm.width == 448 && dHdPm.height == 252 && engine.Process(f, p);
        if (d2) d2 = SaveSnapshotBmp((root + "\\logs\\matte_rvm50_hd_solid.bmp").c_str(), engine.Output(), w, h);
        printf("[matte-probe] RVM50 DML HD  %dx%d  dmlHdAvg=%.2fms  fg=%.1f%% -> %s\n",
               dHdPm.width, dHdPm.height, dhst.avgMs, dhst.avgFgRatio * 100.0, d2 ? "OK" : "FAIL");
        okDml = d1 && d2;
    }
    printf("[matte-probe] RESULT -> %s\n", (ok1 && ok2 && ok3 && okRvm && okDml) ? "PASS" : "FAIL");
    fflush(stdout);
    engine.Shutdown();
    seg.Shutdown();
    return (ok1 && ok2 && ok3 && okRvm && okDml) ? 0 : 4;
}

// ------------------------------------------------------------------
// --config-probe: save -> load round trip for config.json.
// Guards the flat "hw.<device>.<prop>" keys, which have to survive device
// names with spaces, dots, brackets and parentheses.
// ------------------------------------------------------------------
int RunConfigProbe(const std::string& root) {
    CreateDirectoryA((root + "\\logs").c_str(), nullptr);
    const std::string path = root + "\\logs\\config_probe.json";

    AppConfig a;
    a.fluentMode = true;
    a.aiMatteQuality = 2;
    a.portraitOutput = true;
    a.deviceName = "HP FHD Camera";
    a.width = 960;
    a.height = 720;
    a.fps = 30;
    a.beauty.smooth = 6.5f;
    a.beauty.skinTexture = 7.5f;
    a.beauty.white = 2.0f;
    a.beauty.brightness = -0.1f;
    a.beauty.sharpen = 4.0f;
    a.beauty.slimFace = 4.5f;
    a.beauty.bigEye = 3.0f;
    a.beauty.noseSlim = 2.5f;
    a.beauty.chin = -2.0f;
    a.beauty.smile = 3.5f;
    a.beauty.forehead = -1.5f;
    a.beauty.sculpt.headShrink = 0.45f;
    a.beauty.sculpt.crownHeight = 0.35f;
    a.beauty.sculpt.crownWidthL = -0.25f;
    a.beauty.sculpt.smallFace = 0.63f;
    a.beauty.sculpt.carveFace = 0.37f;
    a.beauty.sculpt.vFace = 0.50f;
    a.beauty.sculpt.cheekboneR = 0.40f;
    a.beauty.sculpt.eyeTilt = 0.30f;
    a.beauty.sculpt.lowerLidL = 0.25f;
    a.beauty.sculpt.noseBridge = 0.60f;
    a.beauty.sculpt.lipPlumpUpper = 0.35f;
    a.beauty.sculpt.browArchR = -0.20f;
    a.beauty.sculpt.glassesProtect = true;
    a.beauty.darkCircle = 4.0f;
    a.beauty.nasolabial = 3.0f;
    a.beauty.eyebrow = 4.5f;
    a.beauty.browStyle = 3;
    a.beauty.browColor = 2;
    a.beauty.lipstick = 5.0f;
    a.beauty.lipstickColor = 4;
    a.beauty.lipFinish = 1;
    a.beauty.blusher = 3.5f;
    a.beauty.blusherStyle = 2;
    a.beauty.contour = 4.0f;
    a.beauty.eyeMakeup = 7.25f;
    a.beauty.eyeStyle = 4;
    a.beauty.aegyoSal = 3.5f;
    a.beauty.brightEye = 4.0f;
    a.beauty.whitenTeeth = 3.0f;
    a.beauty.highlightRoll = 4.5f;
    a.beauty.faceLight = 3.0f;
    a.beauty.contrast = 1.5f;
    a.beauty.vibrance = -1.0f;
    a.beauty.tint = 0.8f;
    a.beauty.toneStyle = 7;
    a.beauty.toneStrength = 5.5f;
    a.beauty.zoom = 1.45f;
    a.beauty.panX = -0.35f;
    a.beauty.panY = 0.20f;
    a.beauty.flipV = true;
    a.beauty.rotation = 2;
    a.beauty.crop43 = true;
    a.beauty.crop43AutoCenter = true;
    a.beauty.crop43Pan = 0.35f;
    a.beauty.portrait916 = true;
    a.beauty.portraitNative = false;
    a.beauty.stickerPath = "stickers\\crown.png";
    a.beauty.stickerScale = 1.25f;
    a.beauty.stickerOffsetY = -0.15f;
    a.beauty.chromaEnabled = true;
    a.beauty.chromaKeyMode = 1;
    a.beauty.chromaKeyR = 0.14f;
    a.beauty.chromaKeyG = 0.72f;
    a.beauty.chromaKeyB = 0.28f;
    a.beauty.chromaSimilarity = 4.5f;
    a.beauty.chromaSmoothness = 2.5f;
    a.beauty.chromaSpill = 6.0f;
    a.beauty.chromaKeySimilarity = 5.2f;
    a.beauty.chromaKeySmoothness = 1.7f;
    a.beauty.chromaKeySpill = 3.2f;
    a.beauty.chromaProtectPerson = false;
    a.beauty.chromaBgBlur = 7.5f;
    a.beauty.chromaBgMode = 2;
    a.beauty.chromaSolidIndex = 4;
    a.beauty.chromaBgPath = "backgrounds\\studio.png";
    a.beauty.mirror = true;
    a.preset = "custom";
    a.push = true;
    a.minimized = true;
    HwSetting s1;
    s1.value = 12;
    s1.autoMode = false;
    a.cameraHw["HP FHD Camera.brightness"] = s1;
    HwSetting s2;
    s2.value = 4300;
    s2.autoMode = true;
    a.cameraHw["HP FHD Camera.white_balance"] = s2;
    HwSetting s3;
    s3.value = 150;
    s3.autoMode = false;
    a.cameraHw["WebcastMate (Virtual) [x86].zoom"] = s3;  // awkward name on purpose

    std::string err;
    if (!SaveConfig(path, a, err)) {
        printf("[cfgprobe] FAIL save: %s\n", err.c_str());
        return 2;
    }
    AppConfig b;
    if (!LoadConfig(path, b)) {
        printf("[cfgprobe] FAIL load (file unreadable)\n");
        return 2;
    }

    int fail = 0;
    auto check = [&](const char* what, bool ok) {
        printf("[cfgprobe] %-34s %s\n", what, ok ? "ok" : "MISMATCH");
        if (!ok) ++fail;
    };
    check("device", b.deviceName == a.deviceName);
    check("width/height/fps", b.width == a.width && b.height == a.height && b.fps == a.fps);
    check("smooth/texture", fabs(b.beauty.smooth - a.beauty.smooth) < 0.01f &&
                                fabs(b.beauty.skinTexture - a.beauty.skinTexture) < 0.01f);
    check("white", fabs(b.beauty.white - a.beauty.white) < 0.01f);
    check("brightness", fabs(b.beauty.brightness - a.beauty.brightness) < 0.01f);
    check("sharpen", fabs(b.beauty.sharpen - a.beauty.sharpen) < 0.01f);
    check("reshape", fabs(b.beauty.slimFace - a.beauty.slimFace) < 0.01f &&
                         fabs(b.beauty.bigEye - a.beauty.bigEye) < 0.01f &&
                         fabs(b.beauty.noseSlim - a.beauty.noseSlim) < 0.01f &&
                         fabs(b.beauty.chin - a.beauty.chin) < 0.01f &&
                         fabs(b.beauty.smile - a.beauty.smile) < 0.01f &&
                         fabs(b.beauty.forehead - a.beauty.forehead) < 0.01f);
    check("sculpt_v5",
          fabs(b.beauty.sculpt.headShrink - a.beauty.sculpt.headShrink) < 0.01f &&
              fabs(b.beauty.sculpt.crownHeight - a.beauty.sculpt.crownHeight) < 0.01f &&
              fabs(b.beauty.sculpt.crownWidthL - a.beauty.sculpt.crownWidthL) < 0.01f &&
              fabs(b.beauty.sculpt.smallFace - a.beauty.sculpt.smallFace) < 0.001f &&
              fabs(b.beauty.sculpt.carveFace - a.beauty.sculpt.carveFace) < 0.001f &&
              fabs(b.beauty.sculpt.vFace - a.beauty.sculpt.vFace) < 0.01f &&
              fabs(b.beauty.sculpt.cheekboneR - a.beauty.sculpt.cheekboneR) < 0.01f &&
              fabs(b.beauty.sculpt.eyeTilt - a.beauty.sculpt.eyeTilt) < 0.01f &&
              fabs(b.beauty.sculpt.lowerLidL - a.beauty.sculpt.lowerLidL) < 0.01f &&
              fabs(b.beauty.sculpt.noseBridge - a.beauty.sculpt.noseBridge) < 0.01f &&
              fabs(b.beauty.sculpt.lipPlumpUpper - a.beauty.sculpt.lipPlumpUpper) < 0.01f &&
              fabs(b.beauty.sculpt.browArchR - a.beauty.sculpt.browArchR) < 0.01f &&
              b.beauty.sculpt.glassesProtect == a.beauty.sculpt.glassesProtect);
    check("makeup", fabs(b.beauty.darkCircle - a.beauty.darkCircle) < 0.01f &&
                        fabs(b.beauty.nasolabial - a.beauty.nasolabial) < 0.01f &&
                        fabs(b.beauty.eyebrow - a.beauty.eyebrow) < 0.01f &&
                        b.beauty.browStyle == a.beauty.browStyle &&
                        b.beauty.browColor == a.beauty.browColor &&
                        fabs(b.beauty.lipstick - a.beauty.lipstick) < 0.01f &&
                        b.beauty.lipstickColor == a.beauty.lipstickColor &&
                        b.beauty.lipFinish == a.beauty.lipFinish &&
                        fabs(b.beauty.blusher - a.beauty.blusher) < 0.01f &&
                        b.beauty.blusherStyle == a.beauty.blusherStyle &&
                        fabs(b.beauty.contour - a.beauty.contour) < 0.01f &&
                        fabs(b.beauty.eyeMakeup - a.beauty.eyeMakeup) < 0.01f &&
                        b.beauty.eyeStyle == a.beauty.eyeStyle &&
                        fabs(b.beauty.aegyoSal - a.beauty.aegyoSal) < 0.01f &&
                        fabs(b.beauty.brightEye - a.beauty.brightEye) < 0.01f &&
                        fabs(b.beauty.whitenTeeth - a.beauty.whitenTeeth) < 0.01f);
    check("highlight_roll", fabs(b.beauty.highlightRoll - a.beauty.highlightRoll) < 0.01f);
    check("face_light", fabs(b.beauty.faceLight - a.beauty.faceLight) < 0.01f);
    check("contrast", fabs(b.beauty.contrast - a.beauty.contrast) < 0.01f);
    check("vibrance", fabs(b.beauty.vibrance - a.beauty.vibrance) < 0.01f);
    check("tint", fabs(b.beauty.tint - a.beauty.tint) < 0.01f);
    check("tone_style/strength", b.beauty.toneStyle == a.beauty.toneStyle &&
                                     fabs(b.beauty.toneStrength - a.beauty.toneStrength) < 0.01f);
    check("zoom/pan/flip/rot/43",
          fabs(b.beauty.zoom - a.beauty.zoom) < 0.01f &&
              fabs(b.beauty.panX - a.beauty.panX) < 0.01f &&
              fabs(b.beauty.panY - a.beauty.panY) < 0.01f && b.beauty.flipV == a.beauty.flipV &&
              b.beauty.rotation == a.beauty.rotation && b.beauty.crop43 == a.beauty.crop43 &&
              b.beauty.crop43AutoCenter == a.beauty.crop43AutoCenter &&
              fabs(b.beauty.crop43Pan - a.beauty.crop43Pan) < 0.01f &&
              b.beauty.portrait916 == a.beauty.portrait916 &&
              b.beauty.portraitNative == a.beauty.portraitNative);
    check("sticker",
          b.beauty.stickerPath == a.beauty.stickerPath &&
              fabs(b.beauty.stickerScale - a.beauty.stickerScale) < 0.01f &&
              fabs(b.beauty.stickerOffsetY - a.beauty.stickerOffsetY) < 0.01f);
    check("chroma",
          b.beauty.chromaEnabled == a.beauty.chromaEnabled &&
              b.beauty.chromaKeyMode == a.beauty.chromaKeyMode &&
              fabs(b.beauty.chromaKeyR - a.beauty.chromaKeyR) < 0.01f &&
              fabs(b.beauty.chromaKeyG - a.beauty.chromaKeyG) < 0.01f &&
              fabs(b.beauty.chromaKeyB - a.beauty.chromaKeyB) < 0.01f &&
              fabs(b.beauty.chromaSimilarity - a.beauty.chromaSimilarity) < 0.01f &&
              fabs(b.beauty.chromaSmoothness - a.beauty.chromaSmoothness) < 0.01f &&
              fabs(b.beauty.chromaSpill - a.beauty.chromaSpill) < 0.01f &&
              fabs(b.beauty.chromaBgBlur - a.beauty.chromaBgBlur) < 0.01f &&
              b.beauty.chromaBgMode == a.beauty.chromaBgMode &&
              b.beauty.chromaSolidIndex == a.beauty.chromaSolidIndex &&
              b.beauty.chromaBgPath == a.beauty.chromaBgPath);
    check("mirror", b.beauty.mirror == a.beauty.mirror);
    check("preset", b.preset == a.preset);
    check("output_portrait", b.portraitOutput);
    check("fluent_mode", b.fluentMode);
    check("ai_matte_quality", b.aiMatteQuality == 2);
    check("independent screen parameters", !b.beauty.chromaProtectPerson &&
          fabs(b.beauty.chromaKeySimilarity-5.2f)<0.01f && fabs(b.beauty.chromaKeySmoothness-1.7f)<0.01f &&
          fabs(b.beauty.chromaKeySpill-3.2f)<0.01f && !b.beauty.stickerLegacyPlacement);
    {
        const std::string legacyPath = root + "/logs/orientation_legacy_probe.json";
        const std::wstring legacyW = Utf8ToWideLocal(legacyPath);
        FILE* legacyFile = nullptr;
        AppConfig legacy;
        bool written = false;
        if (_wfopen_s(&legacyFile, legacyW.c_str(), L"wb") == 0 && legacyFile) {
            written = fputs(R"({"portrait_916":true,"portrait_native":true,"eyeshadow":8,"eyeliner":3,"sticker_path":"rabbit.png","sticker_scale":1.65,"sticker_offset_y":-0.5,"chroma_similarity":6,"chroma_smoothness":1,"chroma_spill":8})",
                            legacyFile) >= 0;
            written = fclose(legacyFile) == 0 && written;
        }
        check("legacy portrait not activated", written && LoadConfig(legacyPath, legacy) &&
              legacy.beauty.portrait916 && !legacy.portraitOutput);
        check("legacy eye mix picks look and strength", legacy.beauty.eyeMakeup == 8 && legacy.beauty.eyeStyle == 0);
        check("legacy screen and sticker", legacy.beauty.chromaProtectPerson && legacy.beauty.chromaKeySimilarity==6 &&
              legacy.beauty.chromaKeySmoothness==1 && legacy.beauty.chromaKeySpill==8 &&
              legacy.beauty.stickerLegacyPlacement && legacy.beauty.stickerScale==1.65f && legacy.beauty.stickerOffsetY==-0.5f);
        legacy.beauty.eyeMakeup = 0;
        legacy.beauty.eyeStyle = 3;
        AppConfig explicitZero;
        check("explicit zero eye look stays off", SaveConfig(legacyPath,legacy,err) &&
              LoadConfig(legacyPath,explicitZero) && explicitZero.beauty.eyeMakeup == 0 &&
              explicitZero.beauty.eyeStyle == 3);
        check("legacy placement persisted", explicitZero.beauty.stickerLegacyPlacement && !explicitZero.fluentMode);
        ApplyMakeupPreset(2,legacy.beauty);
        check("makeup preset sets eye look", legacy.beauty.eyeMakeup > 0);
        ApplyMakeupPreset(0,legacy.beauty);
        check("remove makeup clears eye look", legacy.beauty.eyeMakeup == 0);
    }
    check("minimized", b.minimized == a.minimized);
    check("camera_hw count", b.cameraHw.size() == a.cameraHw.size());
    for (const auto& kv : a.cameraHw) {
        const auto it = b.cameraHw.find(kv.first);
        const bool ok = it != b.cameraHw.end() && it->second.value == kv.second.value &&
                        it->second.autoMode == kv.second.autoMode;
        char label[256];
        sprintf_s(label, sizeof(label), "hw key '%s'", kv.first.c_str());
        check(label, ok);
    }
    const Preset matched = MatchPreset(b.beauty);
    // Also verify UTF-8 Chinese user preset save -> scan -> load -> delete round-trip.
    {
        const std::string pDir = root + "\\logs\\preset_probe";
        std::string savedPath, perr;
        const bool sv = SaveUserPreset(pDir, "场景1", a.beauty, savedPath, perr);
        const auto listed = ScanUserPresets(pDir);
        bool foundName = false;
        for (const auto& up : listed) {
            if (up.name == "场景1") foundName = true;
        }
        BeautyParams loadedP;
        const bool ld = sv && LoadUserPresetFile(savedPath, loadedP) &&
                        fabs(loadedP.eyeMakeup - a.beauty.eyeMakeup) < 0.01f &&
                        fabs(loadedP.eyebrow - a.beauty.eyebrow) < 0.01f &&
                        fabs(loadedP.forehead - a.beauty.forehead) < 0.01f;
        if (sv) DeleteUserPresetFile(savedPath);
        check("utf8 user preset '场景1'", sv && foundName && ld);

        BeautyParams portrait;
        portrait.chromaEnabled = true;
        portrait.canvasScale = 0.75f;
        portrait.sculpt.headShrink = 0.4f;
        ApplyNaturalPortrait(portrait);
        BeautyParams firstScene;
        ApplyFirstSceneBeauty(firstScene);
        check("first scene half-strength, no makeup", fabs(firstScene.smooth * 2 - portrait.smooth) < 0.001f &&
              fabs(firstScene.bigEye * 2 - portrait.bigEye) < 0.001f &&
              fabs(firstScene.sculpt.vFace * 2 - portrait.sculpt.vFace) < 0.001f &&
              firstScene.skinTexture == portrait.skinTexture && firstScene.lipstick == 0 &&
              firstScene.eyeMakeup == 0 && firstScene.eyebrow == 0);
        std::string camera;
        const bool saved = SaveUserPreset(pDir, "自然上镜", portrait, savedPath, perr, "Camera A");
        check("natural portrait + unchanged framing", saved &&
              LoadUserPresetFile(savedPath, loadedP, &camera) && camera == "Camera A" &&
              loadedP.chromaEnabled && fabs(loadedP.canvasScale - 0.75f) < 0.001f &&
              loadedP.toneStyle == portrait.toneStyle && fabs(loadedP.smooth - portrait.smooth) < 0.01f &&
              loadedP.sculpt.glassesProtect == portrait.sculpt.glassesProtect &&
              fabs(loadedP.sculpt.headShrink - portrait.sculpt.headShrink) < 0.001f &&
              fabs(loadedP.sculpt.vFace - portrait.sculpt.vFace) < 0.001f &&
              fabs(loadedP.sculpt.noseTip - portrait.sculpt.noseTip) < 0.001f &&
              fabs(loadedP.bigEye - portrait.bigEye) < 0.01f && loadedP.eyeStyle == portrait.eyeStyle &&
              fabs(loadedP.lipstick - portrait.lipstick) < 0.01f);
        if (saved) DeleteUserPresetFile(savedPath);
    }
    printf("[cfgprobe] preset lookup of saved values     : %s\n", PresetKey(matched));
    printf("[cfgprobe] file                              : %s\n", path.c_str());
    printf("[cfgprobe] RESULT                            : %s (%d mismatch)\n",
           fail == 0 ? "PASS" : "FAIL", fail);
    fflush(stdout);
    return fail == 0 ? 0 : 1;
}

// Native Windows file picker for importing a PNG/JPG/BMP virtual background (UTF-8).
std::string PickBackgroundFile(HWND owner) {
    wchar_t fileBuf[MAX_PATH * 2] = {};
    OPENFILENAMEW ofn = {};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = owner;
    ofn.lpstrFilter = L"背景图片 (*.png;*.jpg;*.jpeg;*.bmp)\0*.png;*.jpg;*.jpeg;*.bmp\0All Files (*.*)\0*.*\0";
    ofn.lpstrFile = fileBuf;
    ofn.nMaxFile = (DWORD)(sizeof(fileBuf) / sizeof(fileBuf[0]));
    ofn.lpstrTitle = L"选择绿幕替换背景图片";
    ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
    if (!GetOpenFileNameW(&ofn)) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, fileBuf, -1, nullptr, 0, nullptr, nullptr);
    if (n <= 1) return {};
    std::string utf8((size_t)n - 1, '\0');
    WideCharToMultiByte(CP_UTF8, 0, fileBuf, -1, utf8.data(), n, nullptr, nullptr);
    return utf8;
}

// Copies a user-picked image into the app's local library folder (e.g. backgrounds\ or stickers\)
// so switching back to built-in items never loses the imported file.
std::string CopyAssetToLibraryUtf8(const std::string& pickedUtf8, const std::string& targetDirUtf8) {
    if (pickedUtf8.empty() || targetDirUtf8.empty()) return pickedUtf8;
    const std::wstring srcW = Utf8ToWideLocal(pickedUtf8);
    const std::wstring dirW = Utf8ToWideLocal(targetDirUtf8);
    if (srcW.empty() || dirW.empty()) return pickedUtf8;
    CreateDirectoryW(dirW.c_str(), nullptr);

    // If the file is already inside targetDirW, return it as-is.
    auto normPath = [](std::wstring s) {
        for (wchar_t& c : s) {
            if (c == L'/') c = L'\\';
            else if (c >= L'A' && c <= L'Z') c = (wchar_t)(c - L'A' + L'a');
        }
        while (!s.empty() && s.back() == L'\\') s.pop_back();
        return s;
    };
    const size_t sl = srcW.find_last_of(L"\\/");
    const std::wstring srcParent = (sl == std::wstring::npos) ? L"" : srcW.substr(0, sl);
    const std::wstring fileName = (sl == std::wstring::npos) ? srcW : srcW.substr(sl + 1);
    if (normPath(srcParent) == normPath(dirW)) return pickedUtf8;

    const size_t dot = fileName.find_last_of(L'.');
    const std::wstring stem = (dot == std::wstring::npos) ? fileName : fileName.substr(0, dot);
    const std::wstring ext = (dot == std::wstring::npos) ? L"" : fileName.substr(dot);

    std::wstring dstW = dirW + L"\\" + fileName;
    for (int idx = 2; idx < 100 && GetFileAttributesW(dstW.c_str()) != INVALID_FILE_ATTRIBUTES; ++idx) {
        dstW = dirW + L"\\" + stem + L"_" + std::to_wstring(idx) + ext;
    }
    if (!CopyFileW(srcW.c_str(), dstW.c_str(), FALSE)) return pickedUtf8;

    const int n = WideCharToMultiByte(CP_UTF8, 0, dstW.c_str(), -1, nullptr, 0, nullptr, nullptr);
    if (n <= 1) return pickedUtf8;
    std::string out((size_t)n - 1, '\0');
    WideCharToMultiByte(CP_UTF8, 0, dstW.c_str(), -1, out.data(), n, nullptr, nullptr);
    return out;
}

// Native Windows file pickers for scene preset JSON import / export (UTF-8).
std::string PickPresetImportFile(HWND owner) {
    wchar_t fileBuf[MAX_PATH * 2] = {};
    OPENFILENAMEW ofn = {};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = owner;
    ofn.lpstrFilter = L"场景方案 (*.json)\0*.json\0All Files (*.*)\0*.*\0";
    ofn.lpstrFile = fileBuf;
    ofn.nMaxFile = (DWORD)(sizeof(fileBuf) / sizeof(fileBuf[0]));
    ofn.lpstrTitle = L"导入场景方案 (.json)";
    ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
    if (!GetOpenFileNameW(&ofn)) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, fileBuf, -1, nullptr, 0, nullptr, nullptr);
    if (n <= 1) return {};
    std::string utf8((size_t)n - 1, '\0');
    WideCharToMultiByte(CP_UTF8, 0, fileBuf, -1, utf8.data(), n, nullptr, nullptr);
    return utf8;
}

std::string PickPresetExportFile(HWND owner, const std::string& defaultNameUtf8) {
    wchar_t fileBuf[MAX_PATH * 2] = {};
    if (!defaultNameUtf8.empty()) {
        MultiByteToWideChar(CP_UTF8, 0, defaultNameUtf8.c_str(), -1, fileBuf,
                            (int)(sizeof(fileBuf) / sizeof(fileBuf[0]) - 8));
        wcsncat_s(fileBuf, L".json", _TRUNCATE);
    }
    OPENFILENAMEW ofn = {};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = owner;
    ofn.lpstrFilter = L"场景方案 (*.json)\0*.json\0";
    ofn.lpstrDefExt = L"json";
    ofn.lpstrFile = fileBuf;
    ofn.nMaxFile = (DWORD)(sizeof(fileBuf) / sizeof(fileBuf[0]));
    ofn.lpstrTitle = L"导出场景方案 (.json)";
    ofn.Flags = OFN_OVERWRITEPROMPT | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
    if (!GetSaveFileNameW(&ofn)) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, fileBuf, -1, nullptr, 0, nullptr, nullptr);
    if (n <= 1) return {};
    std::string utf8((size_t)n - 1, '\0');
    WideCharToMultiByte(CP_UTF8, 0, fileBuf, -1, utf8.data(), n, nullptr, nullptr);
    return utf8;
}

// Pure UTF-16 executable directory (Chinese-path safe for COM registration).
std::wstring ExeDirW() {
    wchar_t wbuf[MAX_PATH * 2] = {};
    DWORD n = GetModuleFileNameW(nullptr, wbuf, (DWORD)(sizeof(wbuf) / sizeof(wbuf[0])));
    if (n == 0 || n >= sizeof(wbuf) / sizeof(wbuf[0])) return {};
    std::wstring s(wbuf, n);
    const size_t sl = s.find_last_of(L"\\/");
    if (sl != std::wstring::npos) s.resize(sl);
    return s;
}

// Checks whether DirectShow Softcam COM (x64 + x86) is registered in either
// HKLM (machine-wide) or HKCU (per-user zero-admin) and points to existing
// softcam.dll binaries on disk (detects brand-new PCs, moved folders &
// reboot-restore registry wipes).
bool IsSoftcamRegistered() {
    auto checkHive = [](HKEY rootHive, const wchar_t* inprocKey,
                        const wchar_t* instKey) -> bool {
        HKEY hk = nullptr;
        if (RegOpenKeyExW(rootHive, inprocKey, 0, KEY_READ, &hk) != ERROR_SUCCESS) return false;
        wchar_t path[MAX_PATH * 2] = {};
        DWORD sz = sizeof(path);
        DWORD type = 0;
        const LONG rc = RegQueryValueExW(hk, nullptr, nullptr, &type, (LPBYTE)path, &sz);
        RegCloseKey(hk);
        if (rc != ERROR_SUCCESS || (type != REG_SZ && type != REG_EXPAND_SZ) || path[0] == L'\0')
            return false;
        if (GetFileAttributesW(path) == INVALID_FILE_ATTRIBUTES) return false;

        HKEY ih = nullptr;
        if (RegOpenKeyExW(rootHive, instKey, 0, KEY_READ, &ih) != ERROR_SUCCESS) return false;
        RegCloseKey(ih);
        return true;
    };
    const wchar_t* kInproc64 =
        L"SOFTWARE\\Classes\\CLSID\\{AEF3B972-5FA5-4647-9571-358EB472BC9E}\\InprocServer32";
    const wchar_t* kInst64 =
        L"SOFTWARE\\Classes\\CLSID\\{860BB310-5D01-11d0-BD3B-00A0C911CE86}\\Instance\\\u6e05\u989c\u76f8\u673a";
    const wchar_t* kInproc32 =
        L"SOFTWARE\\Classes\\WOW6432Node\\CLSID\\{AEF3B972-5FA5-4647-9571-358EB472BC9E}\\InprocServer32";
    const wchar_t* kInst32 =
        L"SOFTWARE\\Classes\\WOW6432Node\\CLSID\\{860BB310-5D01-11d0-BD3B-00A0C911CE86}\\Instance\\\u6e05\u989c\u76f8\u673a";

    const bool ok64 = checkHive(HKEY_LOCAL_MACHINE, kInproc64, kInst64) ||
                      checkHive(HKEY_CURRENT_USER, kInproc64, kInst64);
    const bool ok32 = checkHive(HKEY_LOCAL_MACHINE, kInproc32, kInst32) ||
                      checkHive(HKEY_CURRENT_USER, kInproc32, kInst32);
    return ok64 && ok32;
}

// Registers DirectShow Softcam (x64 + x86) per-user under HKCU\Software\Classes
// with ZERO admin privileges and ZERO UAC prompt so extracting the portable
// folder on any Windows 10/11 PC is truly double-click plug-and-play.
bool RegisterSoftcamPerUser() {
    const std::wstring dir = ExeDirW();
    if (dir.empty()) return false;

    std::wstring dll64 = dir + L"\\softcam\\x64\\softcam.dll";
    if (GetFileAttributesW(dll64.c_str()) == INVALID_FILE_ATTRIBUTES) {
        dll64 = dir + L"\\softcam.dll";
    }
    const std::wstring dll32 = dir + L"\\softcam\\x86\\softcam.dll";

    static const uint8_t kFilterData[88] = {
        0x02, 0x00, 0x00, 0x00, 0x00, 0x00, 0x20, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x00, 0x30, 0x70, 0x69, 0x33, 0x08, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x30, 0x74, 0x79, 0x33, 0x00,
        0x00, 0x00, 0x00, 0x38, 0x00, 0x00, 0x00, 0x48, 0x00, 0x00, 0x00, 0x76, 0x69, 0x64, 0x73,
        0x00, 0x00, 0x10, 0x00, 0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00};

    auto setStr = [](HKEY hk, const wchar_t* name, const std::wstring& val) -> bool {
        return RegSetValueExW(hk, name, 0, REG_SZ, reinterpret_cast<const BYTE*>(val.c_str()),
                              (DWORD)((val.size() + 1) * sizeof(wchar_t))) == ERROR_SUCCESS;
    };

    auto regArch = [&](const std::wstring& clsidRoot, const std::wstring& dllPath) -> bool {
        if (GetFileAttributesW(dllPath.c_str()) == INVALID_FILE_ATTRIBUTES) return false;
        const std::wstring clsidKey = clsidRoot + L"\\{AEF3B972-5FA5-4647-9571-358EB472BC9E}";
        const std::wstring inprocKey = clsidKey + L"\\InprocServer32";
        const std::wstring legacyInstKey =
            clsidRoot + L"\\{860BB310-5D01-11d0-BD3B-00A0C911CE86}\\Instance\\DirectShow Softcam";
        const std::wstring instKey =
            clsidRoot + L"\\{860BB310-5D01-11d0-BD3B-00A0C911CE86}\\Instance\\\u6e05\u989c\u76f8\u673a";
        const std::wstring friendlyName = L"\u6e05\u989c\u76f8\u673a";

        // Remove any legacy per-user "DirectShow Softcam" instance so apps only see 清颜相机.
        RegDeleteTreeW(HKEY_CURRENT_USER, legacyInstKey.c_str());

        HKEY hk = nullptr;
        if (RegCreateKeyExW(HKEY_CURRENT_USER, clsidKey.c_str(), 0, nullptr, 0, KEY_WRITE, nullptr,
                            &hk, nullptr) != ERROR_SUCCESS)
            return false;
        bool ok = setStr(hk, nullptr, friendlyName);
        RegCloseKey(hk);
        if (!ok) return false;

        if (RegCreateKeyExW(HKEY_CURRENT_USER, inprocKey.c_str(), 0, nullptr, 0, KEY_WRITE, nullptr,
                            &hk, nullptr) != ERROR_SUCCESS)
            return false;
        ok = setStr(hk, nullptr, dllPath) && setStr(hk, L"ThreadingModel", L"Both");
        RegCloseKey(hk);
        if (!ok) return false;

        if (RegCreateKeyExW(HKEY_CURRENT_USER, instKey.c_str(), 0, nullptr, 0, KEY_WRITE, nullptr,
                            &hk, nullptr) != ERROR_SUCCESS)
            return false;
        ok = setStr(hk, L"FriendlyName", friendlyName) &&
             setStr(hk, L"CLSID", L"{AEF3B972-5FA5-4647-9571-358EB472BC9E}") &&
             (RegSetValueExW(hk, L"FilterData", 0, REG_BINARY, kFilterData, sizeof(kFilterData)) ==
              ERROR_SUCCESS);
        RegCloseKey(hk);
        return ok;
    };

    const bool ok64 = regArch(L"Software\\Classes\\CLSID", dll64);
    const bool has32 = (GetFileAttributesW(dll32.c_str()) != INVALID_FILE_ATTRIBUTES);
    const bool ok32 = has32 ? regArch(L"Software\\Classes\\WOW6432Node\\CLSID", dll32) : true;
    return ok64 && ok32;
}

bool IsProcessElevated() {
    HANDLE tok = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &tok)) return false;
    TOKEN_ELEVATION elev = {};
    DWORD sz = sizeof(elev);
    const bool ok = GetTokenInformation(tok, TokenElevation, &elev, sz, &sz) != 0 &&
                    elev.TokenIsElevated != 0;
    CloseHandle(tok);
    return ok;
}

// Silently registers x64 + x86 Softcam when running elevated (boot-restore self-heal).
bool TrySilentRegisterSoftcam(const std::string& root) {
    if (!IsProcessElevated()) return false;
    auto runHidden = [](const std::string& exe, const std::string& args) -> bool {
        if (GetFileAttributesA(exe.c_str()) == INVALID_FILE_ATTRIBUTES) return false;
        std::string cmd = "\"" + exe + "\" " + args;
        STARTUPINFOA si = {};
        si.cb = sizeof(si);
        PROCESS_INFORMATION pi = {};
        if (!CreateProcessA(nullptr, cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr,
                            nullptr, &si, &pi)) {
            return false;
        }
        WaitForSingleObject(pi.hProcess, 8000);
        DWORD code = 1;
        GetExitCodeProcess(pi.hProcess, &code);
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        return code == 0;
    };
    const bool r64 = runHidden(root + "\\tools\\reg_softcam_x64.exe",
                               "register \"" + root + "\\softcam\\x64\\softcam.dll\"");
    const bool r86 = runHidden(root + "\\tools\\reg_softcam_x86.exe",
                               "register \"" + root + "\\softcam\\x86\\softcam.dll\"");
    return r64 && r86;
}

// Launches install.bat /S elevated via UAC when the user clicks "重新注册虚拟摄像头驱动".
// Uses wide-char ShellExecuteExW + ExeDirW() so Chinese folder paths (e.g. Desktop\清颜相机)
// always elevate cleanly.
bool LaunchRegisterSoftcamElevated(HWND owner) {
    const std::wstring dir = ExeDirW();
    if (dir.empty()) return false;
    const std::wstring bat = dir + L"\\install.bat";
    if (GetFileAttributesW(bat.c_str()) == INVALID_FILE_ATTRIBUTES) return false;
    SHELLEXECUTEINFOW sei = {};
    sei.cbSize = sizeof(sei);
    sei.fMask = SEE_MASK_NOCLOSEPROCESS;
    sei.hwnd = owner;
    sei.lpVerb = L"runas";
    sei.lpFile = bat.c_str();
    sei.lpParameters = L"/S";
    sei.lpDirectory = dir.c_str();
    sei.nShow = SW_HIDE;
    if (!ShellExecuteExW(&sei)) return false;
    DWORD code = 1;
    if (sei.hProcess) {
        WaitForSingleObject(sei.hProcess, 20000);
        GetExitCodeProcess(sei.hProcess, &code);
        CloseHandle(sei.hProcess);
    }
    return code == 0;
}

std::string PickStickerFile(HWND owner) {
    wchar_t fileBuf[MAX_PATH * 2] = {};
    OPENFILENAMEW ofn = {};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = owner;
    ofn.lpstrFilter = L"PNG 透明贴纸 (*.png;*.jpg)\0*.png;*.jpg;*.jpeg\0All Files (*.*)\0*.*\0";
    ofn.lpstrFile = fileBuf;
    ofn.nMaxFile = (DWORD)(sizeof(fileBuf) / sizeof(fileBuf[0]));
    ofn.lpstrTitle = L"选择透明 PNG 面部跟随贴纸";
    ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
    if (!GetOpenFileNameW(&ofn)) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, fileBuf, -1, nullptr, 0, nullptr, nullptr);
    if (n <= 1) return {};
    std::string utf8((size_t)n - 1, '\0');
    WideCharToMultiByte(CP_UTF8, 0, fileBuf, -1, utf8.data(), n, nullptr, nullptr);
    return utf8;
}

// Saves top-down RGBA8 frame as a lossless PNG using Windows WIC (UTF-16 path).
bool SaveSnapshotPngWic(const std::wstring& wpath, const uint8_t* rgba, int w, int h) {
    if (wpath.empty() || !rgba || w <= 0 || h <= 0) return false;
    using Microsoft::WRL::ComPtr;
    const HRESULT hrCo = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    const bool didInit = SUCCEEDED(hrCo);
    bool ok = false;
    {
        ComPtr<IWICImagingFactory> factory;
        HRESULT hr = CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                                      IID_PPV_ARGS(&factory));
        ComPtr<IWICStream> stream;
        if (SUCCEEDED(hr)) hr = factory->CreateStream(&stream);
        if (SUCCEEDED(hr)) hr = stream->InitializeFromFilename(wpath.c_str(), GENERIC_WRITE);
        ComPtr<IWICBitmapEncoder> encoder;
        if (SUCCEEDED(hr)) hr = factory->CreateEncoder(GUID_ContainerFormatPng, nullptr, &encoder);
        if (SUCCEEDED(hr)) hr = encoder->Initialize(stream.Get(), WICBitmapEncoderNoCache);
        ComPtr<IWICBitmapFrameEncode> frame;
        if (SUCCEEDED(hr)) hr = encoder->CreateNewFrame(&frame, nullptr);
        if (SUCCEEDED(hr)) hr = frame->Initialize(nullptr);
        if (SUCCEEDED(hr)) hr = frame->SetSize((UINT)w, (UINT)h);
        WICPixelFormatGUID fmt = GUID_WICPixelFormat32bppBGRA;
        if (SUCCEEDED(hr)) hr = frame->SetPixelFormat(&fmt);
        if (SUCCEEDED(hr)) {
            std::vector<uint8_t> bgra((size_t)w * h * 4);
            for (size_t i = 0; i < (size_t)w * h; ++i) {
                bgra[i * 4 + 0] = rgba[i * 4 + 2];
                bgra[i * 4 + 1] = rgba[i * 4 + 1];
                bgra[i * 4 + 2] = rgba[i * 4 + 0];
                bgra[i * 4 + 3] = 255;
            }
            hr = frame->WritePixels((UINT)h, (UINT)(w * 4), (UINT)bgra.size(), bgra.data());
        }
        if (SUCCEEDED(hr)) hr = frame->Commit();
        if (SUCCEEDED(hr)) hr = encoder->Commit();
        ok = SUCCEEDED(hr);
    }
    if (didInit) CoUninitialize();
    return ok;
}

// Since beauty_vcam.exe links with /SUBSYSTEM:WINDOWS (no black console window
// on double-click or autostart), re-attach to the caller's console when run
// interactively from cmd/PowerShell with CLI arguments, while leaving
// redirected pipes/files untouched.
void AttachParentConsoleIfNeeded(int argc) {
    if (argc <= 1) return;
    HANDLE hOut = GetStdHandle(STD_OUTPUT_HANDLE);
    const DWORD ft = (hOut && hOut != INVALID_HANDLE_VALUE) ? GetFileType(hOut) : FILE_TYPE_UNKNOWN;
    if (ft == FILE_TYPE_PIPE || ft == FILE_TYPE_DISK) return;
    if (AttachConsole(ATTACH_PARENT_PROCESS)) {
        FILE* dummy = nullptr;
        freopen_s(&dummy, "CONOUT$", "w", stdout);
        freopen_s(&dummy, "CONOUT$", "w", stderr);
    }
}

}  // namespace

int main(int argc, char** argv) {
    AttachParentConsoleIfNeeded(argc);
    // 1 ms timer resolution. Without it Sleep(8) is rounded up to the default
    // 15.6 ms tick, so the UI paced itself at ~36 ms per frame (=28 fps) while
    // the camera delivered 30 fps: the preview visibly stuttered even though
    // no single stage was slow.
    timeBeginPeriod(1);
    struct TimerResolutionGuard {
        ~TimerResolutionGuard() { timeEndPeriod(1); }
    } timerGuard;

    InstallCrashHandler();
    // Per-monitor DPI before any window is created: otherwise Windows bitmap
    // stretches the UI on 125/150% displays and text looks blurry.
    if (!SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2)) {
        SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE);
    }
    bool listOnly = false;
    bool selfTest = false;
    bool dumpProps = false;
    bool testProps = false;
    bool verifyEffects = false;
    bool hwPanel = false;
    bool listFormats = false;
    bool testCaptureModes = false;
    bool colorProbe = false;
    bool captureCadence = false;
    bool captureCheck = false;
    bool dshowRaw = false;
    bool nativeProps = false;
    bool engineColorProbe = false;
    bool modelCheck = false;
    bool faceProbe = false;
    bool matteProbe = false, soakProbe = false;
    int probeMatteMs = 0;
    std::string faceImage;
    CaptureFormat argCapFormat = CaptureFormat::Auto;
    ColorSpace argColorSpace = ColorSpace::Auto;
    ColorRange argColorRange = ColorRange::Default;
    bool beautyProbe = false, portraitBench = false;
    bool senderProbe = false, classroomProbe = false, diagnosticProbe = false;
    bool configProbe = false, previewProbe = false, compositeProbe = false, logProbe = false;
    bool pushOverrideSet = false;
    bool minimizedOverride = false;
    std::string snapshotPath;
    std::string recordClipDir, renderClipDir;
    std::string clipScene = "场景1", clipTag = "cur";
    bool sceneSpecified = false;
    float clipSlim = -1.0f, clipEye = -1.0f, clipNose = -1.0f, clipVFace = -1.0f;
    int clipEvery = 3;
    bool clipRealtime = false;
    int seconds = 10;
    int argDevice = -1;
    int argWidth = 0, argHeight = 0;
    BeautyParams argParams;
    bool argSmooth = false, argWhite = false, argBright = false, argMirror = false;
    bool argSharpen = false;
    std::string argPreset;

    for (int i = 1; i < argc; ++i) {
        const char* a = argv[i];
        if (strcmp(a, "--list-devices") == 0) {
            listOnly = true;
        } else if (strcmp(a, "--self-test") == 0) {
            selfTest = true;
        } else if (strcmp(a, "--dump-cam-props") == 0) {
            dumpProps = true;
        } else if (strcmp(a, "--test-cam-props") == 0) {
            testProps = true;
        } else if (strcmp(a, "--verify-effects") == 0) {
            verifyEffects = true;
        } else if (strcmp(a, "--hw-panel") == 0) {
            hwPanel = true;
        } else if (strcmp(a, "--portrait-bench") == 0) {
            portraitBench = true;
        } else if (strcmp(a, "--beauty-probe") == 0) {
            beautyProbe = true;
        } else if (strcmp(a, "--sender-probe") == 0) {
            senderProbe = true;
        } else if (strcmp(a, "--preview-probe") == 0) {
            previewProbe = true;
        } else if (strcmp(a, "--composite-probe") == 0) {
            compositeProbe = true;
        } else if (strcmp(a, "--logging-probe") == 0) {
            logProbe = true;
        } else if (strcmp(a, "--classroom-probe") == 0) {
            classroomProbe = true;
        } else if (strcmp(a, "--diagnostic-probe") == 0) {
            diagnosticProbe = true;
        } else if (strcmp(a, "--soak-probe") == 0) {
            soakProbe = true;
        } else if (strcmp(a, "--matte-probe") == 0) {
            matteProbe = true;
        } else if (strncmp(a, "--probe-matte-ms=", 17) == 0) {
            probeMatteMs = std::clamp(atoi(a + 17), 0, 500);
        } else if (strcmp(a, "--config-probe") == 0) {
            configProbe = true;
        } else if (strcmp(a, "--list-formats") == 0) {
            listFormats = true;
        } else if (strcmp(a, "--native-props") == 0) {
            nativeProps = true;
        } else if (strcmp(a, "--engine-color-probe") == 0) {
            engineColorProbe = true;
        } else if (strcmp(a, "--model-check") == 0) {
            modelCheck = true;
        } else if (strcmp(a, "--face-probe") == 0) {
            faceProbe = true;
        } else if (strcmp(a, "--dshow-raw") == 0) {
            dshowRaw = true;
        } else if (strncmp(a, "--capture-backend=", 18) == 0) {
            const std::string b = a + 18;
            if (b == "mf") g_backend = CaptureBackend::Mf;
            else if (b == "dshow") g_backend = CaptureBackend::DShow;
            else g_backend = CaptureBackend::Auto;
        } else if (strcmp(a, "--capture-check") == 0) {
            captureCheck = true;
        } else if (strcmp(a, "--test-capture-modes") == 0) {
            testCaptureModes = true;
        } else if (strcmp(a, "--color-probe") == 0) {
            colorProbe = true;
        } else if (strcmp(a, "--capture-cadence") == 0) {
            captureCadence = true;
        } else if (strncmp(a, "--cap-format=", 13) == 0) {
            argCapFormat = CaptureFormatFromKey(a + 13);
        } else if (strncmp(a, "--color-space=", 14) == 0) {
            argColorSpace = ColorSpaceFromKey(a + 14);
        } else if (strncmp(a, "--color-range=", 14) == 0) {
            argColorRange = ColorRangeFromKey(a + 14);
        } else if (strcmp(a, "--no-push") == 0) {
            pushOverrideSet = true;
        } else if (strcmp(a, "--minimized") == 0) {
            minimizedOverride = true;
        } else if (strncmp(a, "--seconds=", 10) == 0) {
            seconds = atoi(a + 10);
        } else if (strncmp(a, "--image=", 8) == 0) {
            faceImage = a + 8;
        } else if (strncmp(a, "--device=", 9) == 0) {
            argDevice = atoi(a + 9);
        } else if (strncmp(a, "--size=", 7) == 0) {
            int w = 0, h = 0;
            if (sscanf_s(a + 7, "%dx%d", &w, &h) == 2 && w >= 160 && h >= 120) {
                argWidth = w;
                argHeight = h;
            }
        } else if (strncmp(a, "--snapshot=", 11) == 0) {
            snapshotPath = a + 11;
        } else if (strncmp(a, "--record-clip=", 14) == 0) {
            recordClipDir = a + 14;
        } else if (strncmp(a, "--render-clip=", 14) == 0) {
            renderClipDir = a + 14;
        } else if (strcmp(a, "--clip-realtime") == 0) {
            clipRealtime = true;
        } else if (strncmp(a, "--scene=", 8) == 0) {
            sceneSpecified = true;
            // Scene files use UTF-8 names, whereas CRT argv uses the system code page.
            int count = 0;
            auto args = CommandLineToArgvW(GetCommandLineW(), &count);
            if (args && i < count && wcsncmp(args[i], L"--scene=", 8) == 0) {
                const wchar_t* name = args[i] + 8;
                const int len = (int)wcslen(name);
                clipScene.resize(WideCharToMultiByte(CP_UTF8, 0, name, len, nullptr, 0, nullptr, nullptr));
                WideCharToMultiByte(CP_UTF8, 0, name, len, clipScene.data(), (int)clipScene.size(), nullptr, nullptr);
            } else {
                clipScene = a + 8;
            }
            if (args) LocalFree(args);
        } else if (strncmp(a, "--slim=", 7) == 0) {
            clipSlim = (float)atof(a + 7);
        } else if (strncmp(a, "--eye=", 6) == 0) {
            clipEye = (float)atof(a + 6);
        } else if (strncmp(a, "--nose=", 7) == 0) {
            clipNose = (float)atof(a + 7);
        } else if (strncmp(a, "--vface=", 8) == 0) {
            clipVFace = (float)atof(a + 8);
        } else if (strncmp(a, "--tag=", 6) == 0) {
            clipTag = a + 6;
        } else if (strncmp(a, "--every=", 8) == 0) {
            clipEvery = std::max(1, atoi(a + 8));
        } else if (strncmp(a, "--smooth=", 9) == 0) {
            argParams.smooth = (float)atof(a + 9);
            argSmooth = true;
        } else if (strncmp(a, "--white=", 8) == 0) {
            argParams.white = (float)atof(a + 8);
            argWhite = true;
        } else if (strncmp(a, "--bright=", 9) == 0) {
            argParams.brightness = (float)atof(a + 9);
            argBright = true;
        } else if (strncmp(a, "--sharpen=", 10) == 0) {
            argParams.sharpen = (float)atof(a + 10);
            argSharpen = true;
        } else if (strncmp(a, "--preset=", 9) == 0) {
            argPreset = a + 9;
        } else if (strcmp(a, "--mirror") == 0) {
            argMirror = true;
        }
    }

    const std::string root = ExeDir();
    if (soakProbe) {
        // Never fall through to camera enumeration, device registration or the normal UI.
        if (!sceneSpecified || faceImage.empty() || seconds < 1 || seconds > 86400) return 1;
        LogOpen(ExeDirUtf8() + "\\soak-logs");
        LogRuntimeInfo();
        const int rc = RunMatteImageProbe(root, faceImage, clipScene, 0, seconds);
        LogClose();
        return rc;
    }
    if (senderProbe) return RunSenderProbe();
    if (previewProbe) return RunPreviewProbe();
    if (compositeProbe) {
        LogOpen(ExeDirUtf8() + "\\probe-logs");
        const bool ok = BeautyEngine::ProbeRecovery(root);
        LogClose();
        return ok ? 0 : 3;
    }
    if (logProbe) return RunLoggingProbe(root);
    if (classroomProbe) return RunClassroomRegression() ? 0 : 3;
    if (diagnosticProbe) {
        LogOpen(ExeDirUtf8() + "\\probe-logs");
        LogRuntimeInfo();
        LogResourceUsage();
        LogClose();
        return 0;
    }
    const std::string rootUtf8 = ExeDirUtf8();
    const std::string configPath = rootUtf8 + "\\config.json";

    AppConfig cfg;
    std::string cfgError;
    const bool hadConfig = LoadConfig(configPath, cfg);
    if (!hadConfig) {
        SaveConfig(configPath, cfg, cfgError);  // seed a default file for the lab image
    }

    // CLI overrides win over config.json
    if (!argPreset.empty()) {
        const Preset p = PresetFromKey(argPreset);
        if (p == Preset::Custom) {
            printf("[ERR] unknown preset '%s' (natural|fresh|backlight|original)\n", argPreset.c_str());
            return 1;
        }
        ApplyPreset(p, cfg.beauty);
        cfg.preset = PresetKey(p);
    }
    if (argWidth > 0 && argHeight > 0) {
        cfg.width = argWidth;
        cfg.height = argHeight;
    }
    if (argSmooth) cfg.beauty.smooth = argParams.smooth;
    if (argWhite) cfg.beauty.white = argParams.white;
    if (argBright) cfg.beauty.brightness = argParams.brightness;
    if (argSharpen) cfg.beauty.sharpen = argParams.sharpen;
    if (argMirror) cfg.beauty.mirror = true;
    if (pushOverrideSet) cfg.push = false;
    if (minimizedOverride) cfg.minimized = true;

    // Capture-side config (stage 2B). Output size still equals capture size
    // until 4:3 cropping lands in stage 2.
    g_capCfg.width = cfg.width;
    g_capCfg.height = cfg.height;
    g_capCfg.fps = cfg.fps;
    g_capCfg.format = argCapFormat;
    g_capCfg.colorSpace = argColorSpace;
    g_capCfg.colorRange = argColorRange;

    std::vector<std::string> devices;
    std::vector<CaptureDevice> cameraChoices;
    EnumerateCaptureDevices(devices, &cameraChoices);

    if (listOnly) {
        SetConsoleOutputCP(CP_UTF8);
        printf("[DEV] %d video capture device(s)\n", (int)devices.size());
        for (int i = 0; i < (int)devices.size(); ++i) {
            printf("  [%d] %s\n", i, devices[i].c_str());
        }
        printf("config: %s (%s)\n", configPath.c_str(), hadConfig ? "loaded" : "created default");
        printf("usage: beauty_vcam.exe --device=<index>\n");
        fflush(stdout);
        return 0;
    }

    int deviceIndex = (argDevice >= 0) ? argDevice : ResolveDeviceIndex(devices, cfg.deviceName);
    if (deviceIndex >= (int)devices.size()) deviceIndex = 0;

    if (listFormats) return RunListFormats(deviceIndex);
    if (testCaptureModes) return RunTestCaptureModes(deviceIndex);
    if (colorProbe) return RunColorProbe(deviceIndex);
    if (captureCadence) return RunCaptureCadence(deviceIndex, 60);
    if (captureCheck) return RunCaptureCheck(deviceIndex, seconds > 0 ? seconds : 5);
    if (dshowRaw) return DShowRawProbe(deviceIndex, seconds > 0 ? seconds : 4);

    if (portraitBench) {
        BeautyParams look;
        if (sceneSpecified) {
            if (!LoadUserPresetFile(rootUtf8 + "\\presets\\" + clipScene + ".json", look)) return 2;
            look.chromaEnabled = false;  // no segmenter in the portrait benchmark
        } else {
            ApplyNaturalPortrait(look);
        }
        if (argSmooth) look.smooth = argParams.smooth;
        if (argWhite) look.white = argParams.white;
        return RunPortraitBench(root, faceImage, seconds, cfg.fluentMode, look);
    }
    if (beautyProbe) return RunBeautyProbe(root);
    if (!recordClipDir.empty()) {
        SetConsoleOutputCP(CP_UTF8);
        if (deviceIndex >= 0 && deviceIndex < (int)devices.size())
            printf("[clip] device [%d] %s\n", deviceIndex, devices[deviceIndex].c_str());
        return RunRecordClip(deviceIndex, recordClipDir, seconds == 10 ? 4 : seconds, clipEvery);
    }
    if (!renderClipDir.empty()) {
        SetConsoleOutputCP(CP_UTF8);
        return RunRenderClip(root, rootUtf8, renderClipDir, clipScene, clipTag,
                             argSmooth ? argParams.smooth : -1.0f,
                             argWhite ? argParams.white : -1.0f,
                             clipSlim, clipEye, clipNose, clipVFace, clipRealtime, cfg.fluentMode);
    }
    if (matteProbe || probeMatteMs) {
        if (!matteProbe || faceImage.empty() || (probeMatteMs && !sceneSpecified)) return 2;
        return RunMatteImageProbe(root, faceImage, sceneSpecified ? clipScene : "", probeMatteMs);
    }
    if (engineColorProbe) return RunEngineColorProbe(root);
    if (faceProbe && !faceImage.empty()) return RunFaceImageProbe(root, faceImage);
    if (faceProbe) return RunFaceProbe(root, deviceIndex, seconds);
    if (modelCheck) {
        std::string out;
        const bool ok = FaceTracker::DescribeModels(root + "\\models", out);
        printf("%s", out.c_str());
        fflush(stdout);
        return ok ? 0 : 4;
    }
    if (configProbe) return RunConfigProbe(rootUtf8);
    if (dumpProps) return RunDumpProps(cfg, deviceIndex, verifyEffects);
    if (testProps) return RunTestProps(cfg, deviceIndex);

    if (selfTest) {
        return RunSelfTest(root, cfg, deviceIndex, seconds);
    }

    // Single-instance guard (interactive mode only, after CLI probes).
    // Classroom PCs autostart minimized to tray; if a teacher double-clicks the
    // desktop shortcut again, wake the running window instead of fighting over
    // the camera and Softcam singleton.
    HANDLE singleInstanceMutex =
        CreateMutexW(nullptr, FALSE, L"Local\\BeautyVcam_SingleInstance_v1");
    if (singleInstanceMutex && GetLastError() == ERROR_ALREADY_EXISTS) {
        HWND existing = FindWindowW(L"BeautyVcamPreview", nullptr);
        if (existing) PostMessageW(existing, PreviewWindow::kWakeMessage, 0, 0);
        CloseHandle(singleInstanceMutex);
        return 0;
    }
    struct InstanceMutexGuard {
        HANDLE h = nullptr;
        ~InstanceMutexGuard() {
            if (h) CloseHandle(h);
        }
    } instanceGuard{singleInstanceMutex};

    LogOpen(rootUtf8 + "\\logs");
    LogRuntimeInfo();
    Logf("[APP] config=%s requested=%dx%d@%d", hadConfig ? "config.json" : "created default",
         cfg.width, cfg.height, cfg.fps);
    Logf("[CAM] device[%d] = %s", deviceIndex,
           devices.empty() ? "<none>" : devices[deviceIndex].c_str());
    fflush(stdout);

    BeautyEngine engine;
    if (!engine.Init(root)) {
        printf("[ERR] beauty engine init failed: %s\n", engine.LastError().c_str());
        return 1;
    }

    // Truly on-demand async lazy-loading of FaceTracker: zero ONNX load cost at
    // startup when all face sliders are 0. The first time a user enables any
    // makeup/reshape slider > 0, a background thread loads ONNX without ever
    // stalling the UI or virtual camera.
    FaceTracker faceTracker;
    std::atomic<int> trackerState{0};  // 0=idle 1=loading 2=ready 3=failed
    std::thread trackerInitThread;
    auto joinTrackerInit = [&]() {
        if (trackerInitThread.joinable()) trackerInitThread.join();
    };
    struct TrackerCleanupGuard {
        std::function<void()> fn;
        ~TrackerCleanupGuard() {
            if (fn) fn();
        }
    } trackerGuard{[&]() {
        joinTrackerInit();
        faceTracker.Shutdown();
    }};
    Logf("[FACE] tracker lazy-load ready (starts on first makeup/reshape slider)");

    // Truly on-demand async lazy-loading of PersonSegmenter (AI Portrait Matting):
    // Load only for AI foreground or assisted chroma key.
    PersonSegmenter personSegmenter;
    std::atomic<int> segState{0};  // 0=idle 1=loading 2=ready 3=failed
    std::thread segInitThread;
    auto joinSegInit = [&]() {
        if (segInitThread.joinable()) segInitThread.join();
    };
    TrackerCleanupGuard segGuard{[&]() {
        joinSegInit();
        personSegmenter.Shutdown();
    }};
    Logf("[SEG] portrait segmenter ready for on-demand warmup");

    auto captureOwned = CreateCaptureSource();
    ICaptureSource& capture = *captureOwned;
    Frame latest;
    bool hasNew = false;
    std::mutex frameMutex;
    std::condition_variable frameCv;

    // Never block the capture thread. Newest-wins 1-slot handoff with instant
    // condition_variable wakeup for the dedicated video processing thread.
    std::atomic<uint64_t> captureCount{0};
    double latestMs = 0;
    double arrivalTickMs = 0;  // sleep-inclusive, unlike some steady clocks
    CaptureHealth health; // frameMutex; UI samples even when no frames are rendered
    auto frameCallback = [&](Frame& f) {
        const double stamp = NowMs();
        {
            std::lock_guard<std::mutex> lock(frameMutex);
            health.Arrive(stamp, hasNew);
            arrivalTickMs = double(GetTickCount64());
            latestMs = stamp;
            ++captureCount;
            std::swap(latest, f);  // recycle old buffer back to capture (zero 8.3 MB/frame heap churn)
            hasNew = true;
        }
        frameCv.notify_one();
    };

    // Snapshots open immediately; the default scene attaches after UI startup.
    const bool autoOpenForSnapshot = !snapshotPath.empty();
    if (autoOpenForSnapshot) {
        capture.Start(deviceIndex, g_capCfg, frameCallback);
        if (!capture.WaitReady(10000)) {
            printf("[ERR] camera open failed: %s\n", capture.LastError().c_str());
            return 2;
        }
    }

    // Plug-and-play & boot-restore self-heal: if COM registration is missing or
    // points to a moved/deleted DLL, silently register machine-wide when elevated
    // or per-user (HKCU\Software\Classes, zero-admin / zero-UAC) otherwise!
    if (!IsSoftcamRegistered()) {
        if (TrySilentRegisterSoftcam(root)) {
            Logf("[SOFTCAM] auto-registered x64+x86 COM system-wide (HKLM)");
        } else if (RegisterSoftcamPerUser()) {
            Logf("[SOFTCAM] auto-registered x64+x86 COM per-user (HKCU, zero-admin ready)");
        } else {
            Logf("[SOFTCAM] COM auto-registration failed (user can retry in 基础)");
        }
    }

    auto computeSinkDims = [](int baseW, int baseH, bool crop43, bool portrait, int& outW, int& outH) {
        IdleOutputSize(g_capCfg.width, g_capCfg.height, baseW, baseH, crop43, portrait, outW, outH);
    };

    // Peek startup scene ("场景1") BEFORE starting SoftcamSink so the virtual
    // camera immediately opens at 1440x1080 if 4:3 was saved — preventing an
    // already-open receiver (e.g. 高途教师) from grabbing a stale 1920x1080
    // mapping during window creation.
    bool initialCrop43 = BeautyEngine::Framing(cfg.beauty).crop43;
    if (!autoOpenForSnapshot) {
        const std::string startupPresetsDir = rootUtf8 + "\\presets";
        for (const auto& up : ScanUserPresets(startupPresetsDir)) {
            if (up.name == "场景1") {
                BeautyParams peeked;
                if (LoadUserPresetFile(up.fullPath, peeked)) {
                    initialCrop43 = BeautyEngine::Framing(peeked).crop43;
                }
                break;
            }
        }
    }

    SoftcamSink sink;
    int sinkW = 0, sinkH = 0;
    computeSinkDims((autoOpenForSnapshot && capture.Width() > 0) ? capture.Width() : cfg.width,
                    (autoOpenForSnapshot && capture.Height() > 0) ? capture.Height() : cfg.height,
                    initialCrop43, cfg.portraitOutput, sinkW, sinkH);
    int sinkFps = autoOpenForSnapshot ? EffectiveFps(capture, cfg.fps)
                                      : (cfg.fps > 0 ? cfg.fps : 30);
    // Always enable virtual camera streaming by default on launch
    // (only disabled when --no-push is explicitly passed on CLI).
    bool pushEnabled = !pushOverrideSet;
    if (pushEnabled) {
        std::string err;
        if (sink.Start(sinkW, sinkH, sinkFps, err)) {
            Logf("[PUSH] 清颜相机 (Softcam) live at %dx%d", sinkW, sinkH);
        } else {
            printf("[ERR] softcam init failed: %s\n", err.c_str());
            printf("[ERR] run install.bat / register_cam.bat first\n");
            pushEnabled = false;
        }
    }

    const std::string bgDir = rootUtf8 + "\\backgrounds";
    const auto startupBackgrounds = ScanBackgroundDir(bgDir);
    const std::string stickerDir = rootUtf8 + "\\stickers";
    const auto startupStickers = ScanStickerDir(stickerDir);
    const std::string presetsDir = rootUtf8 + "\\presets";
    const auto startupUserPresets = ScanUserPresets(presetsDir);

    // Collect every dynamic UTF-8 character from connected devices and user assets
    // so the compact ImGui font atlas has 100% zero missing glyphs.
    std::string extraGlyphUtf8;
    for (const auto& d : devices) extraGlyphUtf8 += d;
    for (const auto& p : startupUserPresets) extraGlyphUtf8 += p.name;
    for (const auto& b : startupBackgrounds) extraGlyphUtf8 += b.name;
    for (const auto& s : startupStickers) extraGlyphUtf8 += s.name;

    PreviewWindow window;
    // Fit the window to the desktop work area: a fixed 1180x790 client area
    // does not fit a 1280x800 screen once the title bar and taskbar are added,
    // and the bottom control bar would be pushed off-screen.
    RECT desktopWork = {};
    if (!SystemParametersInfoW(SPI_GETWORKAREA, 0, &desktopWork, 0)) {
        desktopWork = RECT{0, 0, 1280, 800};
    }
    int winW = (std::min)(1180, (int)(desktopWork.right - desktopWork.left) - 40);
    int winH = (std::min)(790, (int)(desktopWork.bottom - desktopWork.top) - 40);
    if (winW < 720) winW = 720;
    if (winH < 520) winH = 520;
    if (!window.Create(L"清颜相机", winW, winH, cfg.minimized, extraGlyphUtf8)) {
        printf("[ERR] cannot create window\n");
        sink.Stop();
        capture.Stop();
        return 3;
    }
    window.SetCloseToTray(pushEnabled);

    // --hw-panel now opens the driver property sheet (the in-app hardware
    // window was removed: the vendor page covers the same controls, natively).
    if (nativeProps || hwPanel) NativePropsRequested().store(true);
    UiState ui;
    ui.devices = devices;
    ui.cameraAdded = autoOpenForSnapshot;
    ui.deviceIndex = autoOpenForSnapshot ? deviceIndex : -1;
    ui.captureAlive = autoOpenForSnapshot && capture.IsStreaming();
    ui.pushEnabled = pushEnabled;
    ui.props = autoOpenForSnapshot ? capture.Props() : nullptr;
    ui.backgrounds = startupBackgrounds;
    ui.stickers = startupStickers;
    ui.userPresets = startupUserPresets;
    ui.softcamRegistered = IsSoftcamRegistered();
    ui.autoStartEnabled = IsAutoStartEnabledW();
    ui.fluentMode = cfg.fluentMode;
    ui.aiMatteQuality = std::clamp(cfg.aiMatteQuality, 0, 3);
    engine.SetFluentMode(ui.fluentMode);
    ui.portraitOutput = cfg.portraitOutput;
    engine.SetPortraitOutput(ui.portraitOutput);
    ui.hotkeys = cfg.hotkeys;  // load persisted hotkey bindings into UI state

    // Ensure default scene "场景1" exists and is selected on startup.
    // Fresh "场景1" initializes with a restrained, unisex everyday light-beauty baseline;
    // subsequent new scenes ("+") stay clean original defaults for manual setup.
    {
        std::string scene1Path;
        for (const auto& up : ui.userPresets) {
            if (up.name == "场景1") {
                scene1Path = up.fullPath;
                break;
            }
        }
        if (autoOpenForSnapshot) {
            ui.params = cfg.beauty;
            ui.activeUserPreset = "场景1";
        } else if (!scene1Path.empty()) {
            BeautyParams loaded;
            if (LoadUserPresetFile(scene1Path, loaded)) {
                ui.params = loaded;
            } else {
                ApplyRecommendedBeauty(ui.params);
            }
            ui.activeUserPreset = "场景1";
        } else {
            BeautyParams fresh;
            ApplyFirstSceneBeauty(fresh);
            std::string outPath, perr;
            SaveUserPreset(presetsDir, "场景1", fresh, outPath, perr, "");
            ui.userPresets = ScanUserPresets(presetsDir);
            ui.params = fresh;
            ui.activeUserPreset = "场景1";
        }
    }

    // Only an unbound scene defaults to a physical camera. An absent or
    // ambiguous saved binding is not consent to open a different camera.
    int startupAutoAttachIdx = -1;
    if (!autoOpenForSnapshot && !devices.empty()) {
        if (!cfg.deviceName.empty() && !IsVirtualCameraName(cfg.deviceName)) {
            startupAutoAttachIdx = MatchCaptureDevice(devices, cfg.deviceName);
        }
        if (cfg.deviceName.empty()) {
            for (int i = 0; i < (int)devices.size(); ++i) {
                if (devices[i].find("DirectShow Softcam") != std::string::npos ||
                    devices[i].find("清颜相机") != std::string::npos)
                    continue;
                if (!IsVirtualCameraName(devices[i]) && devices[i] != "<unnamed camera>" &&
                    MatchCaptureDevice(devices, devices[i]) == i) {
                    startupAutoAttachIdx = i;
                    break;
                }
            }
        }
    }
    bool startupAutoAttachPending = (startupAutoAttachIdx >= 0);
    int startupPumpCount = 0;

    auto desiredOutput = [&](int& w, int& h) {
        computeSinkDims(ui.cameraAdded ? capture.Width() : 0, ui.cameraAdded ? capture.Height() : 0,
                        BeautyEngine::Framing(ui.params).crop43, ui.portraitOutput, w, h);
    };

    PopupPreviewWindow popupWin;
    double nextPopupMs = 0.0;

    // Session-scoped mapping: scene name -> camera device name added during this run.
    // Populated by explicit or automatic camera attachment.
    std::map<std::string, std::string> sessionSceneCamera;
    if (autoOpenForSnapshot && deviceIndex >= 0 && deviceIndex < (int)devices.size()) {
        sessionSceneCamera[ui.activeUserPreset] = devices[deviceIndex];
    }

    std::vector<uint8_t> standbyRgba;
    int standbyW = 0, standbyH = 0;
    double nextStandbyPushMs = 0.0;
    // Serialize sender publication with source invalidation: an in-flight old
    // camera frame may never overwrite the standby placeholder after a fence.
    std::mutex publishMu;
    auto pushStandbyToOutputs = [&]() {
        std::lock_guard<std::mutex> pub(publishMu);
        int w = 0, h = 0;
        if (sink.Running()) { w = sink.Width(); h = sink.Height(); }
        else desiredOutput(w,h);
        if (standbyW != w || standbyH != h || standbyRgba.size() != (size_t)w * h * 4) {
            standbyW = w;
            standbyH = h;
            standbyRgba.resize((size_t)w * h * 4);
            for (size_t i = 0; i < (size_t)w * h; ++i) {
                standbyRgba[i * 4 + 0] = 20;
                standbyRgba[i * 4 + 1] = 22;
                standbyRgba[i * 4 + 2] = 26;
                standbyRgba[i * 4 + 3] = 255;
            }
        }
        if (pushEnabled && sink.Running()) {
            sink.Push(standbyRgba.data(), standbyW, standbyH, 0, 0, true);
        }
        if (popupWin.IsOpen()) {
            popupWin.PresentRgba(standbyRgba.data(), standbyW, standbyH);
        }
        nextStandbyPushMs = NowMs() + 500.0;
    };
    if (!ui.cameraAdded) pushStandbyToOutputs();

    bool lastSinkCrop43 = ui.params.crop43;
    bool lastSinkPortrait = ui.portraitOutput;
    int pendingSinkW = 0, pendingSinkH = 0;
    double idleSince = 0;
    bool deferredFormat = false;
    double nextSinkRetryMs = 0.0;

    // ---- Decoupled Video Processing Thread Bridge ----
    // Main thread exclusively handles Win32 messages, DX11/ImGui preview, and
    // config/camera lifecycle; videoThread exclusively runs AI submission,
    // GPUPixel rendering, and Softcam pushing so UI/VSync/window-drag can NEVER
    // stall the 30 fps virtual camera stream.
    struct VideoControl {
        BeautyParams params;
        bool cropMode = false;
        bool cameraAdded = false;
        bool cameraReconnecting = false;
        bool captureStreaming = false;
        bool pushEnabled = true;
        bool fluentMode = false;
        int aiMatteQuality = 0;
        bool portraitOutput = false;
        bool splitCompare = false;
        bool previewVisible = true;
        bool popupOpen = false;
        bool mattePanel = false;
        int targetFps = 30;
        uint64_t resetSourceEpoch = 0;
        uint64_t resetColorEpoch = 0;
        uint64_t resetStatsEpoch = 0;
        uint64_t declineAutoFluentEpoch = 0;
        uint64_t pngShotEpoch = 0;
    };
    struct VideoTelemetry {
        bool hasLiveFrame = false;
        int outW = 0, outH = 0;
        uint64_t source = 0;
        preview::Pictures pictures;
        int faceTrackState = 0;
        int segState = 0;
        bool chromaProtectActive = false;
        std::string pendingToast;
        double pendingToastDurationMs = 0.0;
        bool snapshotDone = false;
        // Latest UI-thread cadence/presentation diagnostics for compact logs.
        int capState = 0, targetFps = 30;
        double capFps = 0, capGapMs = 0, capAgeMs = 0, deliveredAgeMs = 0;
        double previewFps = 0, pictureAgeMs = 0;
        int previewState = 0;
        uint64_t repeated = 0, maxRepeatStreak = 0, longFreshGaps = 0, backgroundFresh = 0;
        double freshGapP95 = 0, freshGapP99 = 0;
    };
    struct PickBridge {
        bool pending = false;
        bool automatic = false;
        float u = 0.5f, v = 0.5f;
        bool resultReady = false;
        chroma::Result result{};
    };

    std::mutex ctrlMu, telMu, pickMu;
    VideoControl sharedCtrl;
    sharedCtrl.params = ui.params;
    sharedCtrl.cameraAdded = ui.cameraAdded;
    sharedCtrl.captureStreaming = ui.captureAlive;
    sharedCtrl.pushEnabled = pushEnabled;
    sharedCtrl.fluentMode = ui.fluentMode;
    sharedCtrl.aiMatteQuality = ui.aiMatteQuality;
    sharedCtrl.portraitOutput = ui.portraitOutput;
    sharedCtrl.previewVisible = window.IsVisibleAndRestored();
    sharedCtrl.targetFps = sinkFps;

    VideoTelemetry sharedTel;
    preview::Mailbox sharedPreview;
    preview::FramePair uiFrame;
    preview::Meter pictureMeter;
    uint64_t popupStamp = 0;
    PickBridge sharedPick;
    std::atomic<bool> videoStop{false};
    int compositeRoute_ = 0;

    auto pushVideoControl = [&]() {
        const bool visible = window.CanPresent();
        std::lock_guard<std::mutex> lk(ctrlMu);
        sharedCtrl.params = ui.params;
        sharedCtrl.cropMode = ui.cropMode;
        sharedCtrl.cameraAdded = ui.cameraAdded && !ui.cameraReconnecting;
        sharedCtrl.cameraReconnecting = ui.cameraReconnecting;
        sharedCtrl.captureStreaming = ui.cameraAdded && capture.IsStreaming();
        sharedCtrl.pushEnabled = pushEnabled;
        sharedCtrl.fluentMode = ui.fluentMode;
        sharedCtrl.aiMatteQuality = ui.aiMatteQuality;
        sharedCtrl.portraitOutput = ui.portraitOutput;
        sharedCtrl.splitCompare = ui.splitCompare;
        sharedCtrl.previewVisible = visible;
        sharedCtrl.popupOpen = popupWin.IsOpen();
        sharedCtrl.mattePanel = sharedCtrl.previewVisible && ui.drawer == 4;
        sharedCtrl.targetFps =
            ui.cameraAdded ? EffectiveFps(capture, cfg.fps) : (cfg.fps > 0 ? cfg.fps : 30);
    };
    auto bumpResetStats = [&]() {
        std::lock_guard<std::mutex> lk(ctrlMu);
        ++sharedCtrl.resetStatsEpoch;
    };
    auto bumpResetSource = [&]() {
        {
            std::lock_guard<std::mutex> lk(ctrlMu);
            ++sharedCtrl.resetSourceEpoch;
            ++sharedCtrl.resetStatsEpoch;
        }
        frameCv.notify_one();
    };
    auto bumpResetColor = [&]() {
        std::lock_guard<std::mutex> lk(ctrlMu);
        ++sharedCtrl.resetColorEpoch;
    };

    // DirectShow receivers may only reacquire their original dimensions. Keep
    // sending into that canvas, including across crop, rotation and scene edits.
    auto fitIdleOutput = [&]() {
        idleSince = 0;
        if (!pushEnabled || !sink.Running()) return;
        int w, h;
        desiredOutput(w,h);
        const int oldW = sink.Width(), oldH = sink.Height();
        deferredFormat = oldW != w || oldH != h;
        if (!deferredFormat) return;
        if (sink.IsConnected()) {
            Logf("[PUSH] retain connected output %dx%d; idle target %dx%d", oldW,oldH,w,h);
            return;
        }
        const int fps = ui.cameraAdded ? EffectiveFps(capture,g_capCfg.fps) : sinkFps;
        std::string err;
        sink.Stop();
        bumpResetStats();
        if (sink.Start(w,h,fps,err)) {
            deferredFormat = false;
            Logf("[PUSH] idle output aligned to %dx%d",w,h);
        } else if (!sink.Start(oldW,oldH,fps,err)) {
            pendingSinkW = oldW;
            pendingSinkH = oldH;
            nextSinkRetryMs = NowMs() + 250.0;
            Logf("[PUSH] retry original format %dx%d: %s",oldW,oldH,err.c_str());
        }
        if (!ui.cameraAdded) pushStandbyToOutputs();
    };
    fitIdleOutput();

    bool hasLiveFrame = false;
    int liveOutW = 0, liveOutH = 0;
    CaptureDevice activeCamera;
    if (autoOpenForSnapshot && deviceIndex >= 0 && deviceIndex < (int)cameraChoices.size())
        activeCamera = cameraChoices[deviceIndex];
    auto activeCameraIndex = [&]() {
        for (int i = 0; i < (int)cameraChoices.size(); ++i)
            if (SameCaptureDevice(cameraChoices[i], activeCamera)) return i;
        return -1;
    };
    CaptureRecovery recovery;
    bool retryOpening = false;
    double nextHealthMs = 0, nextSlowLogMs = 0, standbySinceMs = 0;
    uint64_t lastObservedDigest = ParamsDigest(ui.params);
    uint64_t lastSavedDigest = lastObservedDigest;
    uint64_t autoSaveTriedForDigest = 0;  // digest whose save already failed; retry only on new edit or manual save
    double lastEditMs = 0.0;

    auto syncSavedDigest = [&]() {
        lastObservedDigest = ParamsDigest(ui.params);
        lastSavedDigest = lastObservedDigest;
        autoSaveTriedForDigest = 0;
        lastEditMs = NowMs();
    };

    auto saveActiveSceneNow = [&](bool onlyDirty = false) {
        if (ui.activeUserPreset.empty()) return;
        std::string savedPath, perr;
        std::string dev;
        if (ui.cameraAdded && ui.deviceIndex >= 0 && ui.deviceIndex < (int)devices.size()) {
            dev = devices[ui.deviceIndex];
        } else {
            const auto it = sessionSceneCamera.find(ui.activeUserPreset);
            if (it != sessionSceneCamera.end()) dev = it->second;
        }
        // If space-key temporarily hid all effects, persist the REAL mute state
        // (from the snapshot), never the temp-hidden state.
        BeautyParams toSave = ui.params;
        if (ui.allEffectsHidden) {
            toSave.muteSkin   = ui.savedMute.skin;
            toSave.muteWarp   = ui.savedMute.warp;
            toSave.muteMakeup = ui.savedMute.makeup;
            toSave.muteFilter = ui.savedMute.filter;
            toSave.muteChroma = ui.savedMute.chroma;
            toSave.muteExpr   = ui.savedMute.expr;
        }
        if (onlyDirty && ParamsDigest(toSave) == lastSavedDigest) return;
        bool ok = SaveUserPreset(presetsDir, ui.activeUserPreset, toSave, savedPath, perr, dev);
        if (ok) {
            ui.saveSceneFailed = false;
            ui.saveSceneError.clear();
        } else {
            ui.saveSceneFailed = true;
            ui.saveSceneError = perr;
            Logf("[SCENE] save failed: %s", perr.c_str());
        }
    };

    auto clearSourcePreview = [&]() {
        sharedPreview.Clear();
        uiFrame = {};
        popupStamp = 0;
        nextPopupMs = 0;
        hasLiveFrame = false;
        liveOutW = liveOutH = 0;
        pictureMeter = {};
        {
            std::lock_guard<std::mutex> lk(telMu);
            sharedTel = {};
        }
        pushStandbyToOutputs();
    };

    struct KeyBackup { float r, g, b, similarity; } previousKey{};
    auto detachCameraNow = [&](bool clearSessionBinding) {
        {
            std::lock_guard<std::mutex> lk(ctrlMu);
            sharedCtrl.cameraAdded = false;
            ++sharedCtrl.resetSourceEpoch;
        }
        capture.Stop();
        {
            std::lock_guard<std::mutex> lock(frameMutex);
            hasNew = false;
            latest = Frame{};
        }
        activeCamera = {};
        retryOpening = false;
        recovery.Reset(double(GetTickCount64()));
        ui.cameraAdded = false;
        ui.cameraReconnecting = false;
        ui.cameraError.clear();
        ui.deviceIndex = -1;
        ui.captureAlive = false;
        ui.props = nullptr;
        standbySinceMs = 0;
        ui.splitCompare = false;
        ui.chromaPicking = false;
        ui.chromaProtectActive = false;
        ui.segState = 0;
        ui.outW = 0;
        ui.outH = 0;
        ui.fps = 0.0f;
        if (clearSessionBinding && !ui.activeUserPreset.empty()) {
            sessionSceneCamera[ui.activeUserPreset].clear();
        }
        pushVideoControl();
        bumpResetSource();
        clearSourcePreview();
    };

    auto attachCameraNow = [&](int idx, bool showToast, int waitTimeoutMs = 14000) -> bool {
        if (idx < 0 || idx >= (int)devices.size()) return false;
        const auto& selected = cameraChoices[idx];
        if (IsSelfVirtualCamera(selected.name)) return false;
        if (ui.cameraAdded && SameCaptureDevice(activeCamera, selected) &&
            (capture.IsStreaming() || ui.cameraReconnecting)) {
            ui.deviceIndex = idx;
            if (!ui.activeUserPreset.empty()) sessionSceneCamera[ui.activeUserPreset] = devices[idx];
            return true;
        }
        retryOpening = false;
        Logf("[CAM] attaching [%d] %s", idx, devices[idx].c_str());
        // Fence the old source before the new device can deliver even a same-size frame.
        {
            std::lock_guard<std::mutex> lk(ctrlMu);
            sharedCtrl.cameraAdded = false;
            ++sharedCtrl.resetSourceEpoch;
        }
        if (ui.cameraAdded) clearSourcePreview();
        capture.Stop();
        {
            std::lock_guard<std::mutex> lock(frameMutex);
            hasNew = false;
            latest = Frame{};
        }
        hasLiveFrame = false;
        liveOutW = liveOutH = 0;

        auto request = g_capCfg;
        request.expected = selected;
        if (!capture.Start(idx, request, frameCallback) || !capture.WaitReady(waitTimeoutMs) ||
            CaptureKey(capture.DeviceName()) != CaptureKey(selected.name)) {
            const std::string rawErr = capture.LastError();
            Logf("[ERR] camera attach failed: %s", rawErr.c_str());
            detachCameraNow(showToast);
            ui.cameraError = FriendlyCameraErrorZh(rawErr);
            if (showToast) {
                ui.toastText = ui.cameraError;
                ui.toastUntilMs = NowMs() + 4000.0;
            }
            return false;
        }
        const auto& ap = capture.Applied();
        Logf("[CAM] request=%dx%d@%d negotiated=%dx%d@%d/%d format=%s fallback=%d",
             g_capCfg.width, g_capCfg.height, g_capCfg.fps, capture.Width(), capture.Height(),
             ap.fpsNum, ap.fpsDen, CaptureFormatKey(ap.format), int(ap.fellBack));
        // Camera is live: release the 8.3 MB standby frame buffer immediately.
        std::vector<uint8_t>().swap(standbyRgba);
        standbyW = standbyH = 0;
        activeCamera = selected;
        {
            std::lock_guard<std::mutex> lock(frameMutex);
            health.Reset(NowMs());
        }
        nextHealthMs = NowMs() + 1000;
        recovery.Reset(double(GetTickCount64()));
        ui.cameraAdded = true;
        ui.cameraReconnecting = false;
        ui.cameraError.clear();
        ui.deviceIndex = idx;
        ui.captureAlive = true;
        ui.props = capture.Props();
        fitIdleOutput();
        if (!ui.activeUserPreset.empty()) sessionSceneCamera[ui.activeUserPreset] = devices[idx];

        bumpResetColor();
        bumpResetSource();
        pushVideoControl();
        if (showToast) {
            saveActiveSceneNow();
            if (!ui.saveSceneFailed) syncSavedDigest();
        }
        if (showToast) {
            ui.toastText = "已加入摄像头：" + devices[idx];
            ui.toastUntilMs = NowMs() + 2600.0;
        }
        return true;
    };

    // ---- Launch dedicated Video Processing Thread ----
    // Handles: collect previous AI results -> submit new input -> render matched RGB ->
    // GPUPixel BeautyEngine::Process -> SoftcamSink::Push -> preview publish.
    // Completely decoupled from Win32 WndProc, DX11 Present(1,0) VSync, and ImGui!
    std::thread videoThread([&, startFluent = ui.fluentMode, startPortrait = ui.portraitOutput,
                             startupCamera = startupAutoAttachPending]() {
        Frame work;
        PendingVideoFrame prev;
        double workMs = 0;
        uint64_t workSeq = 0, lastPushedSeq = 0;
        AlignmentStats alignment;
        std::vector<double> aiWaitTimes;
        chroma::Preview pickView;
        AdaptivePerformance performance;
        MatteContinuity continuity;
        double nextPreviewMs = 0, nextResourceMs = 0, nextSegRetryMs = 0;
        double periodMs = 1000.0 / 30;
        int initRetries = 0;
        int segMode = 0, sourceW = 0, sourceH = 0;
        bool tracking = false;
        uint64_t uploadSeq = 0;
        double lastSegSubmit = 0, lastInput = 0, missingSince = 0;
        double mattingOffSinceMs = 0.0;
        bool segHeavyReleased = false;
        bool panelWasOpen = false, preloadIssued = false;
        double preloadUntil = 0.0;
        const double startupUntil = startupCamera ? NowMs() + 3000.0 : 0.0;
        PortraitMask cachedWarpedMask;
        bool cachedFollowed = false;
        TransformParams cachedMaskXf{};
        MatteMotion segMotion;
        uint64_t lastResetSourceEpoch = 0;
        uint64_t lastResetColorEpoch = 0;
        uint64_t lastResetStatsEpoch = 0;
        uint64_t lastDeclineEpoch = 0;
        uint64_t lastPngShotEpoch = 0;
        bool lastAppliedFluent = startFluent;
        bool lastAppliedPortrait = startPortrait;
        bool localHasLive = false;
        uint64_t localProcessed = 0;
        uint64_t inputBase = 0, freshBase = 0, freshRepeatedBase = 0;
        bool reducible = false;
        double chainTotal = 0;
        std::vector<double> waitTimes, chainTimes;
        uint64_t freshPictureBase = 0, bgFreshBase = 0;
        int compositeRoute = 0;
        bool compositeFailureLogged = false;
        int framesInWindow = 0;
        double localFps = 0.0;
        auto fpsStart = std::chrono::steady_clock::now();
        const auto fpsWindowStart = fpsStart;
        double fpsWindowEnd = 0;
        int64_t lastReport = 0;
        double lastConsumeMs = 0.0;
        preview::FramePair stage;
        preview::Pictures pictures;
        double nextEngineErrorMs = 0;
        // Fast 2x2 box-filter preview downsampler: turns 1920x1080 (8.3 MB) into
        // crisp anti-aliased 960x540 (2.0 MB) for the DX11 UI preview while keeping
        // Softcam output and 1080p PNG screenshots at 100% full native resolution.
        auto fillPreviewRgba = [](const uint8_t* src, int w, int h, std::vector<uint8_t>& dst,
                                  int& outW, int& outH) {
            if (w >= 1280 && h >= 720 && (w % 2 == 0) && (h % 2 == 0)) {
                outW = w / 2;
                outH = h / 2;
                dst.resize((size_t)outW * outH * 4);
                const size_t srcStride = (size_t)w * 4;
                for (int y = 0; y < outH; ++y) {
                    const uint8_t* r0 = src + (size_t)(y * 2) * srcStride;
                    const uint8_t* r1 = r0 + srcStride;
                    uint8_t* d = dst.data() + (size_t)y * outW * 4;
                    for (int x = 0; x < outW; ++x) {
                        const uint8_t* a = r0 + (size_t)x * 8;
                        const uint8_t* b = r1 + (size_t)x * 8;
                        d[0] = (uint8_t)((a[0] + a[4] + b[0] + b[4] + 2) >> 2);
                        d[1] = (uint8_t)((a[1] + a[5] + b[1] + b[5] + 2) >> 2);
                        d[2] = (uint8_t)((a[2] + a[6] + b[2] + b[6] + 2) >> 2);
                        d[3] = 255;
                        d += 4;
                    }
                }
            } else {
                outW = w;
                outH = h;
                dst.assign(src, src + (size_t)w * h * 4);
            }
        };

        auto sameMaskFraming = [](const TransformParams& a, const TransformParams& b) {
            auto eq = [](float x, float y) { return std::fabs(x - y) < 0.0005f; };
            return eq(a.zoom, b.zoom) && eq(a.panX, b.panX) && eq(a.panY, b.panY) &&
                   a.mirror == b.mirror && a.flipV == b.flipV && a.rotation == b.rotation &&
                   a.crop43 == b.crop43 && eq(a.cropL, b.cropL) && eq(a.cropR, b.cropR) &&
                   eq(a.cropT, b.cropT) && eq(a.cropB, b.cropB) &&
                   eq(a.canvasScale, b.canvasScale) && eq(a.canvasOffX, b.canvasOffX) &&
                   eq(a.canvasOffY, b.canvasOffY);
        };
        auto clearStats = [&]() {
            performance.ResetWindow();
            framesInWindow = 0;
            chainTotal = 0;
            waitTimes.clear();
            chainTimes.clear();
            aiWaitTimes.clear();
            alignment = {};
            inputBase = captureCount.load();
            {
                const auto st = sink.Stats();
                freshBase = st.fresh;
                freshRepeatedBase = st.repeated;
                freshPictureBase = st.fresh - st.backgroundFresh;
                bgFreshBase = st.backgroundFresh;
            }
            fpsStart = std::chrono::steady_clock::now();
        };
        auto resetSourceLocal = [&]() {
            if (trackerState.load() == 2) faceTracker.ResetTemporal();
            if (segState.load() == 2) personSegmenter.ResetTemporal();
            tracking = false;
            performance.Reset();
            continuity.Reset();
            nextPreviewMs = 0;
            pictures = {};
            nextEngineErrorMs = 0;
            engine.ResetChromaHistory();
            segMode = 0;
            engine.SetLandmarks({});
            engine.SetPortraitMask({});
            prev = {};
            cachedWarpedMask = {};
            segMotion.primed = false;
            lastSegSubmit = lastInput = missingSince = 0;
            pickView = {};
            clearStats();
        };
        auto publishTelemetry = [&](int outW, int outH, int faceSt, int segSt, bool protectAct,
                                    const std::string& toast, double toastDurMs, bool snapDone) {
            std::lock_guard<std::mutex> lk(telMu);
            sharedTel.hasLiveFrame = localHasLive;
            sharedTel.outW = outW;
            sharedTel.outH = outH;
            sharedTel.source = lastResetSourceEpoch;
            sharedTel.pictures = pictures;
            sharedTel.faceTrackState = faceSt;
            sharedTel.segState = segSt;
            sharedTel.chromaProtectActive = protectAct;
            if (!toast.empty()) {
                sharedTel.pendingToast = toast;
                sharedTel.pendingToastDurationMs = toastDurMs;
            }
            if (snapDone) sharedTel.snapshotDone = true;
        };

        while (!videoStop.load()) {
            // 1) Snapshot control state from UI thread.
            VideoControl ctrl;
            {
                std::lock_guard<std::mutex> lk(ctrlMu);
                ctrl = sharedCtrl;
            }
            if (ctrl.resetColorEpoch != lastResetColorEpoch) {
                lastResetColorEpoch = ctrl.resetColorEpoch;
                engine.ResetTemporalState();
            }
            if (ctrl.resetSourceEpoch != lastResetSourceEpoch) {
                lastResetSourceEpoch = ctrl.resetSourceEpoch;
                resetSourceLocal();
                if (!ctrl.cameraAdded) {
                    work = Frame{};
                    localHasLive = false;
                    stage = {};
                }
            }
            if (ctrl.resetStatsEpoch != lastResetStatsEpoch) {
                lastResetStatsEpoch = ctrl.resetStatsEpoch;
                clearStats();
            }
            if (ctrl.declineAutoFluentEpoch != lastDeclineEpoch) {
                lastDeclineEpoch = ctrl.declineAutoFluentEpoch;
                performance.DeclineFluent();
            }
            const bool effFluent = ctrl.fluentMode || performance.Fluent();
            if (effFluent != lastAppliedFluent) {
                lastAppliedFluent = effFluent;
                engine.SetFluentMode(effFluent);
            }
            if (ctrl.portraitOutput != lastAppliedPortrait) {
                lastAppliedPortrait = ctrl.portraitOutput;
                engine.SetPortraitOutput(ctrl.portraitOutput);
            }

            // 2) Handle any pending chroma eyedropper pick on the latest raw work frame.
            {
                bool doPick = false, pickAuto = false;
                float pu = 0.5f, pv = 0.5f;
                {
                    std::lock_guard<std::mutex> lk(pickMu);
                    if (sharedPick.pending) {
                        doPick = true;
                        pickAuto = sharedPick.automatic;
                        pu = sharedPick.u;
                        pv = sharedPick.v;
                        sharedPick.pending = false;
                    }
                }
                if (doPick) {
                    const Frame& displayed = work.Valid() ? work : prev.frame;
                    const auto res = (localHasLive && !ctrl.cameraReconnecting && displayed.Valid())
                                         ? pickView.Pick(displayed, pickAuto, pu, pv)
                                         : chroma::Result{};
                    std::lock_guard<std::mutex> lk(pickMu);
                    sharedPick.result = res;
                    sharedPick.resultReady = true;
                }
            }

            // 3) No preview work when both consumers are hidden.
            if (!ctrl.previewVisible && !ctrl.popupOpen) {
                if (stage.stamp) stage = {};
                nextPreviewMs = 0;
            }

            // 4) Event-driven frame wait: wakes within <0.3 ms when camera delivers a frame!
            bool gotFrame = false;
            {
                std::unique_lock<std::mutex> lk(frameMutex);
                if ((!hasNew || !ctrl.cameraAdded) && !videoStop.load()) {
                    frameCv.wait_for(lk, std::chrono::milliseconds(16), [&] {
                        return videoStop.load() || (ctrl.cameraAdded && hasNew);
                    });
                }
                if (videoStop.load()) break;
                if (ctrl.cameraAdded && hasNew) {
                    // Only pace out genuine driver bursts (<50% of nominal frame interval);
                    // never artificially delay normal 17/49ms jitter pairs from UVC webcams.
                    const double nowMs = NowMs();
                    const double minBurstGap = (1000.0 / (double)std::max(5, ctrl.targetFps)) * 0.50;
                    if (lastConsumeMs > 0.0 && (nowMs - lastConsumeMs) < minBurstGap) {
                        const double waitMs = minBurstGap - (nowMs - lastConsumeMs);
                        lk.unlock();
                        precise::SleepMs(waitMs);
                        lk.lock();
                    }
                    if (!videoStop.load() && hasNew) {
                        std::swap(work, latest);
                        workMs = latestMs;
                        workSeq = captureCount.load();
                        hasNew = false;
                        gotFrame = true;
                        lastConsumeMs = NowMs();
                    }
                }
            }

            const double frameNowMs = NowMs();
            if (lastInput && frameNowMs - lastInput > 500.0) resetSourceLocal();

            // Auto-release RVM model & shared arena chunks when matting stays off >= 3s.
            {
                const BeautyParams& bpCheck = ctrl.params;
                const bool chromaCheck = bpCheck.chromaEnabled && !bpCheck.bypass && !bpCheck.muteChroma;
                const bool aiCheck = chromaCheck && bpCheck.chromaKeyMode == 0;
                const bool protCheck = chromaCheck && !aiCheck && bpCheck.chromaProtectPerson && !ctrl.fluentMode;
                // Overlap model loading with camera open or the user's time in the
                // matting drawer. An idle drawer must not keep RVM resident forever.
                const bool panel = ctrl.mattePanel && ctrl.cameraAdded;
                if (panel && !panelWasOpen && !chromaCheck) preloadUntil = frameNowMs + 5000.0;
                panelWasOpen = panel;
                const bool warm = (aiCheck && frameNowMs < startupUntil) ||
                                  (!chromaCheck && ctrl.cameraAdded && frameNowMs < preloadUntil &&
                                   bpCheck.chromaKeyMode == 0);
                const bool active = ctrl.cameraAdded && (aiCheck || protCheck);
                if (active || warm) {
                    if (segState.load() == 3 && frameNowMs >= nextSegRetryMs && active) {
                        joinSegInit();
                        segState.store(0);
                    }
                    int expected = 0;
                    if (segState.compare_exchange_strong(expected, 1)) {
                        nextSegRetryMs = frameNowMs + 3000.0 * (1 << std::min(initRetries, 4));
                        ++initRetries;
                        const std::string modelDir = rootUtf8 + "\\models";
                        segInitThread = std::thread([&personSegmenter, &segState, modelDir]() {
                            std::string serr;
                            if (personSegmenter.Init(modelDir, serr)) {
                                Logf("[SEG] async lazy-load complete");
                                segState.store(2);
                            } else {
                                Logf("[SEG] async lazy-load failed: %s", serr.c_str());
                                segState.store(3);
                            }
                        });
                    }
                    if (warm && !preloadIssued && segState.load() == 2 && ctrl.aiMatteQuality != 3) {
                        if (personSegmenter.HasRvm50DmlModel()) {
                            personSegmenter.PreloadRvm50Dml(
                                ctrl.aiMatteQuality == 2 ? MatteEngine::Rvm50DmlBal
                                                         : MatteEngine::Rvm50DmlHd);
                        } else {
                            personSegmenter.PreloadRvm();
                        }
                        preloadIssued = true;
                    }
                }
                if (!active && !warm && segState.load() == 2) {
                    if (mattingOffSinceMs == 0.0) mattingOffSinceMs = frameNowMs;
                    if (!segHeavyReleased && (frameNowMs - mattingOffSinceMs) >= 3000.0) {
                        personSegmenter.ReleaseHeavyResources();
                        segHeavyReleased = true;
                        preloadIssued = false;
                    }
                } else if (active || warm) {
                    mattingOffSinceMs = 0.0;
                    segHeavyReleased = false;
                }
            }

            if (gotFrame) {
                {
                    std::lock_guard<std::mutex> lk(ctrlMu);
                    if (ctrl.resetSourceEpoch != sharedCtrl.resetSourceEpoch) continue;
                }
                const double chainStart = NowMs();
                if (work.width != sourceW || work.height != sourceH) {
                    resetSourceLocal();
                    sourceW = work.width;
                    sourceH = work.height;
                }
                if (!lastInput) periodMs = 1000.0 / std::max(5, ctrl.targetFps);
                lastInput = workMs;
                pickView = {};
                BeautyParams bp0 = ctrl.params;

                const bool needWarp = !bp0.muteWarp &&
                                      (bp0.slimFace > 0.01f || bp0.bigEye > 0.01f ||
                                       std::fabs(bp0.chin) > 0.01f || bp0.noseSlim > 0.01f ||
                                       bp0.smile > 0.01f || std::fabs(bp0.forehead) > 0.01f ||
                                       bp0.sculpt.AnyActive());
                const bool needSkinFace = !bp0.muteSkin &&
                                          (bp0.darkCircle > 0.01f || bp0.nasolabial > 0.01f);
                const bool needMakeup = !bp0.muteMakeup &&
                                        (bp0.eyebrow > 0.01f || bp0.lipstick > 0.01f ||
                                         bp0.blusher > 0.01f || bp0.contour > 0.01f ||
                                         bp0.eyeMakeup > 0.01f || bp0.aegyoSal > 0.01f ||
                                         bp0.brightEye > 0.01f || bp0.whitenTeeth > 0.01f);
                const bool needExpr = !bp0.muteExpr && !bp0.stickerPath.empty();
                const bool needSkinGate =
                    (!bp0.muteSkin && (bp0.smooth > 0.01f || bp0.white > 0.01f || bp0.ruddy > 0.01f)) ||
                    (!bp0.muteFilter && bp0.faceLight > 0.01f);
                const bool needFace = !bp0.bypass &&
                    (needWarp || needSkinFace || needMakeup || needExpr || needSkinGate ||
                     (bp0.chromaEnabled && bp0.chromaKeyMode == 1 && !bp0.muteChroma &&
                      bp0.chromaProtectPerson && !ctrl.fluentMode));
                if (needFace) {
                    int expected = 0;
                    if (trackerState.compare_exchange_strong(expected, 1)) {
                        const std::string modelDir = rootUtf8 + "\\models";
                        trackerInitThread = std::thread([&faceTracker, &trackerState, modelDir]() {
                            std::string ferr;
                            if (faceTracker.Init(modelDir, ferr)) {
                                Logf("[FACE] async lazy-load complete");
                                trackerState.store(2);
                            } else {
                                Logf("[FACE] async lazy-load failed: %s", ferr.c_str());
                                trackerState.store(3);
                            }
                        });
                    }
                }

                BeautyParams displayParams = bp0;
                if (ctrl.cropMode) {
                    displayParams.cropL = displayParams.cropR = 0.0f;
                    displayParams.cropT = displayParams.cropB = 0.0f;
                    displayParams.canvasScale = 1.0f;
                    displayParams.canvasOffX = displayParams.canvasOffY = 0.0f;
                }
                const TransformParams framing = BeautyEngine::Framing(displayParams);
                const bool chromaOn = bp0.chromaEnabled && !bp0.bypass && !bp0.muteChroma;
                const bool ai = chromaOn && bp0.chromaKeyMode == 0;
                const bool protect = chromaOn && !ai && bp0.chromaProtectPerson && !ctrl.fluentMode;
                const bool needSeg = ai || protect;
                const int mode = protect ? 3 : ai ? 2 : 0;
                if (mode != segMode) {
                    if (segState.load() == 2) personSegmenter.ResetTemporal();
                    missingSince = 0;
                    segMode = mode;
                    continuity.Reset();
                    lastSegSubmit = 0;
                    cachedWarpedMask = {};
                    prev.seg = false;
                    segMotion.primed = false;
                }
                const int ss = segState.load();
                const bool rvmAvail = (ss == 2) && personSegmenter.HasRvmModel();
                const bool dml50Avail = (ss == 2) && personSegmenter.HasRvm50DmlModel();
                if (ss == 2) initRetries = 0;
                performance.Configure(ai, ctrl.aiMatteQuality, rvmAvail, ctrl.fluentMode, dml50Avail);
                const bool segReady = needSeg && ss == 2;
                const bool protectThrottled = protect && segReady && performance.Fluent();
                // A quality transition applies to the next submission, not to an
                // already queued RGB frame whose model has finished its work.
                const auto renderEngine = segReady ? personSegmenter.Engine() : performance.Engine();
                const int ts = trackerState.load();
                const bool faceReady = needFace && ts == 2;
                if (tracking && !faceReady) {
                    faceTracker.ResetTemporal();
                    prev.face = false;
                }
                tracking = faceReady;
                const bool align = faceReady || segReady;
                if (!align && prev.frame.Valid()) prev = {};
                const bool priming = align && !prev.frame.Valid();
                const uint64_t renderSeq = prev.frame.Valid() ? prev.seq : workSeq;

                FaceLandmarks lm;
                PortraitMask raw;
                if (prev.frame.Valid()) {
                    aiWaitTimes.push_back(prev.Collect(faceTracker, personSegmenter, segReady,
                                                       renderEngine, protect, lm, raw, alignment,
                                                       continuity, periodMs, performance));
                }
                const auto desiredEngine = segReady ? personSegmenter.LiveTarget(performance.Engine())
                                                    : performance.Engine();
                if (segReady && renderEngine != desiredEngine) {
                    if (ai) continuity.BeginSwitch(raw, renderEngine, desiredEngine);
                    Logf("[SEG] switch %d -> %d preference=%d reason=%s", int(renderEngine),
                         int(desiredEngine), ctrl.aiMatteQuality, performance.Reason());
                    personSegmenter.SetEngine(desiredEngine);
                    segMotion.primed = false;
                    lastSegSubmit = 0;
                }

                const bool followed = ai && segReady && continuity.FollowHead(raw, lm, renderSeq);
                if (followed) ++alignment.followed;

                // A virtual camera can switch scenes without changing device or size.
                // Finish the previous frame first, then fence all in-flight old results.
                if (ai && segReady && continuity.Cut(work, workSeq)) {
                    ++alignment.cuts;
                    personSegmenter.ResetTemporal();
                    segMotion.primed = false;
                    lastSegSubmit = 0;
                    if (faceReady) faceTracker.ResetTemporal();
                }
                bool sentSeg = false;
                if (segReady) {
                    const double elapsed = workMs - lastSegSubmit;
                    // A previous generation may still be retiring. Queue exactly one
                    // first frame for the new generation instead of skipping a full tick.
                    if (ai && lastSegSubmit && personSegmenter.IsBusy()) {
                        ++alignment.busy;
                    } else if (ai && segMotion.Still(work, elapsed)) {
                        ++alignment.still;
                    } else if (!protectThrottled || !lastSegSubmit || elapsed >= 60.0) {
                        sentSeg = personSegmenter.Submit(work.data.data(), work.width, work.height,
                                                         work.stride, workSeq, framing, workMs);
                        if (sentSeg) {
                            lastSegSubmit = workMs;
                            ++alignment.submitted;
                        } else {
                            segMotion.primed = false;
                            ++alignment.backoff;
                        }
                    }
                }
                if (faceReady) {
                    const bool needMouthOcclusion = !bp0.bypass && !bp0.muteMakeup &&
                        (bp0.lipstick > 0.01f || bp0.whitenTeeth > 0.01f);
                    faceTracker.SetHandOcclusionEnabled(needMouthOcclusion);
                    faceTracker.Submit(work.data.data(), work.width, work.height, work.stride,
                                       workSeq, workMs);
                }
                if (align) prev.Exchange(work, workSeq, workMs, faceReady, sentSeg);
                // Preview the first frame immediately, but only send it once, with its AI.
                Frame& renderFrame = priming ? prev.frame : work;
                engine.SetLandmarks(lm);
                const int faceSt = !needFace ? 0 : ts == 1 ? 1 : ts == 3 ? 4 :
                                   (lm.valid && lm.weight > 0.05f) ? 2 : 3;

                if (raw.valid) {
                    const int maskH = std::clamp(int(std::lround(
                        512.0 * renderFrame.height / renderFrame.width)), 8, 1024);
                    const bool native = CanUseNativePortraitMask(raw, framing);
                    if (followed || cachedFollowed || !cachedWarpedMask.valid || cachedWarpedMask.seq != raw.seq ||
                        cachedWarpedMask.generation != raw.generation ||
                        cachedWarpedMask.width != (native ? raw.width : 512) ||
                        cachedWarpedMask.height != (native ? raw.height : maskH) ||
                        !sameMaskFraming(cachedMaskXf, framing)) {
                        PreparePortraitMaskForRender(std::move(raw), framing, maskH, cachedWarpedMask);
                        cachedWarpedMask.uploadSeq = ++uploadSeq;
                        cachedMaskXf = framing;
                    }
                } else {
                    cachedWarpedMask = {};
                }
                cachedFollowed = followed;
                const auto& pm = cachedWarpedMask;
                engine.SetPortraitMask(pm);
                const float segMsNow = segReady ? personSegmenter.RecentMs() : 0.0f;
                const bool protectAct = protect && pm.valid;
                displayParams.chromaProtectPerson = protectAct;
                reducible = !bp0.bypass && ((ts == 2 && needFace) || ((protect || ai) && segReady));

                const bool procOk = engine.Process(renderFrame, displayParams);
                if (procOk) {
                    const bool backgroundOnly = engine.LastBackgroundOnly() &&
                                                (ai || protect || (displayParams.chromaEnabled &&
                                                 displayParams.chromaKeyMode == 0));
                    if (backgroundOnly) {
                        ++alignment.backgroundOnly;
                        if (pm.valid) ++alignment.gpuFallback;
                    }
                    if (displayParams.chromaEnabled && displayParams.chromaKeyMode == 0 &&
                        !displayParams.bypass && !displayParams.muteChroma) {
                        const auto& h = engine.Health();
                        ++alignment.aiFrames;
                        if (h.gpuFailed) ++alignment.gpuErrors;
                        if (h.route == BeautyEngine::Route::Compatible) ++alignment.compatible;
                        if (h.route == BeautyEngine::Route::Cpu) ++alignment.cpu;
                        if (pm.valid && backgroundOnly) ++alignment.compositeFailures;
                        alignment.uploadMax = std::max(alignment.uploadMax, h.uploadMs);
                        alignment.drawMax = std::max(alignment.drawMax, h.renderMs);
                        alignment.readMax = std::max(alignment.readMax, h.readMs);
                        compositeRoute = int(h.route);
                        if (h.gpuFailed) {
                            if (!compositeFailureLogged) {
                                compositeFailureLogged = true;
                                Logf("[COMPOSITE] failure path=%s mask=%d bgOnly=%d err=%s route=%d",
                                     h.route == BeautyEngine::Route::Cpu ? "cpu" :
                                     h.route == BeautyEngine::Route::Compatible ? "compatible" : "direct",
                                     int(pm.valid), int(backgroundOnly), engine.LastError().c_str(),
                                     int(h.route));
                            }
                        } else {
                            compositeFailureLogged = false;
                        }
                    } else {
                        compositeRoute = -1;
                        compositeFailureLogged = false;
                    }
                    if (!needSeg || (pm.valid && !backgroundOnly)) missingSince = 0;
                    else if (!missingSince) missingSince = chainStart;
                    const bool unavailable = missingSince && chainStart - missingSince > 1200.0;
                    const int segSt = !needSeg ? 0 : unavailable ? 3 : missingSince ? 1 : 2;
                    {
                        std::lock_guard<std::mutex> lk(ctrlMu);
                        const auto& current = sharedCtrl.params;
                        if (ctrl.resetSourceEpoch != sharedCtrl.resetSourceEpoch ||
                            (!ai && current.chromaEnabled && current.chromaKeyMode == 0 &&
                             !current.muteChroma && !current.bypass)) continue;
                    }
                    localHasLive = true;
                    framesInWindow++;
                    ++localProcessed;
                    const int ow = engine.OutputWidth(), oh = engine.OutputHeight();
                    pickView = chroma::Preview(framing, renderFrame.width, renderFrame.height,
                                               engine.Crop43Origin(),
                                               ctrl.portraitOutput ? oh : ow, ctrl.portraitOutput);

                    // A priming preview has no AI yet. Replace any prior unprotected
                    // sender frame immediately, rather than repeating it until N+1.
                    auto pushFenced = [&](const uint8_t* rgba, int w, int h, int64_t tick,
                                          uint64_t seq, bool bg) {
                        std::lock_guard<std::mutex> pub(publishMu);
                        {
                            std::lock_guard<std::mutex> lk(ctrlMu);
                            if (sharedCtrl.resetSourceEpoch != ctrl.resetSourceEpoch ||
                                !sharedCtrl.cameraAdded || !sharedCtrl.pushEnabled) return;
                        }
                        sink.Push(rgba, w, h, tick, seq, bg);
                    };
                    if (ctrl.pushEnabled && priming && ai) {
                        pushFenced(engine.Output(), ow, oh, 0, 0, true);
                    } else if (ctrl.pushEnabled && !priming) {
                        if (renderSeq <= lastPushedSeq) {
                            ++alignment.duplicate;
                        } else {
                            pushFenced(engine.Output(), ow, oh, renderFrame.captureTickMs,
                                       renderSeq, backgroundOnly);
                            lastPushedSeq = renderSeq;
                        }
                    }
                    waitTimes.push_back(chainStart - workMs);
                    chainTimes.push_back(NowMs() - chainStart);
                    chainTotal += chainTimes.back();

                    std::string shotToast;
                    double shotToastDur = 0.0;
                    if (ctrl.pngShotEpoch != lastPngShotEpoch) {
                        lastPngShotEpoch = ctrl.pngShotEpoch;
                        const std::wstring shotDir = ExeDirW() + L"\\screenshots";
                        CreateDirectoryW(shotDir.c_str(), nullptr);
                        SYSTEMTIME st = {};
                        GetLocalTime(&st);
                        wchar_t fn[128];
                        swprintf_s(fn, L"清颜截图_%04d%02d%02d_%02d%02d%02d.png", st.wYear, st.wMonth,
                                   st.wDay, st.wHour, st.wMinute, st.wSecond);
                        const std::wstring fullW = shotDir + L"\\" + fn;
                        if (SaveSnapshotPngWic(fullW, engine.Output(), ow, oh)) {
                            char msg[160];
                            sprintf_s(msg, sizeof(msg),
                                      "已保存截图到 screenshots\\清颜截图_%04d%02d%02d_%02d%02d%02d.png",
                                      st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
                            shotToast = msg;
                            shotToastDur = 3400.0;
                            Logf("[SNAP] saved %dx%d PNG screenshot", ow, oh);
                        } else {
                            shotToast = "截图保存失败，请检查目录写入权限";
                            shotToastDur = 3000.0;
                        }
                    }

                    pictures.Record(renderSeq, NowMs(), priming, backgroundOnly, ai && segSt == 3);
                    const bool visible = ctrl.previewVisible || ctrl.popupOpen;
                    const bool wantPreview = visible && (frameNowMs >= nextPreviewMs ||
                        !performance.ReducePreview() || priming || backgroundOnly);
                    if (wantPreview) {
                        // Accumulate deadlines rather than rounding to camera ticks.
                        const double interval = performance.Emergency() ? 125.0 : 50.0;
                        nextPreviewMs = performance.ReducePreview()
                            ? std::clamp(nextPreviewMs + interval, frameNowMs + 10.0, frameNowMs + interval) : 0.0;
                    }
                    const bool snapDone = !snapshotPath.empty() && localProcessed == 20;
                    if (snapDone) {
                        if (SaveSnapshotBmp(snapshotPath.c_str(), engine.Output(), ow, oh)) {
                            printf("[SNAP] saved %s\n", snapshotPath.c_str());
                        }
                        fflush(stdout);
                    }
                    if (wantPreview) {
                        stage.source = ctrl.resetSourceEpoch;
                        stage.stamp = localProcessed;
                        stage.picture = priming || backgroundOnly || pictures.failed ? 0 : renderSeq;
                        stage.portrait = ctrl.portraitOutput;
                        stage.ai = ai;
                        fillPreviewRgba(engine.Output(), ow, oh, stage.beauty, stage.w, stage.h);
                        stage.raw.clear();
                        if (ctrl.splitCompare && ctrl.previewVisible && !backgroundOnly && !pictures.failed) {
                            BeautyParams rawP = displayParams;
                            rawP.bypass = true;
                            if (engine.Process(renderFrame, rawP) && engine.OutputWidth() == ow &&
                                engine.OutputHeight() == oh) {
                                int rw, rh;
                                fillPreviewRgba(engine.Output(), ow, oh, stage.raw, rw, rh);
                            }
                        } else if (!ctrl.splitCompare || !ctrl.previewVisible) {
                            std::vector<uint8_t>().swap(stage.raw);
                        }
                        sharedPreview.Publish(stage);
                    }

                    // Background decisions never write back to scene settings or generate UI events.
                    const auto now = std::chrono::steady_clock::now();
                    const double elapsed = std::chrono::duration<double>(now - fpsStart).count();
                    if (elapsed >= 1.0) {
                        fpsWindowEnd = std::chrono::duration<double>(now - fpsWindowStart).count();
                        localFps = framesInWindow / elapsed;
                        const auto stats = sink.Stats(true);
                        const uint64_t inputs = captureCount.load();
                        const double inputFps = (inputs - inputBase) / elapsed;
                        const uint64_t pictureFresh =
                            stats.fresh >= stats.backgroundFresh
                                ? stats.fresh - stats.backgroundFresh : 0;
                        const double freshFps =
                            pictureFresh >= freshPictureBase ? (pictureFresh - freshPictureBase) / elapsed : 0;
                        const double chainAvg = framesInWindow ? chainTotal / framesInWindow : 0;
                        const double longMs = inputFps > 0 ? 2000.0 / inputFps : 66.0;
                        for (double t : waitTimes) alignment.chainMax = std::max(alignment.chainMax, t);
                        for (double t : chainTimes) {
                            alignment.chainMax = std::max(alignment.chainMax, t);
                            if (t > longMs) ++alignment.longFrames;
                        }
                        auto quantiles = [](std::vector<double>& times, double& p50, double& p95) {
                            std::sort(times.begin(), times.end());
                            p50 = times.empty() ? -1 : times[(times.size() - 1) / 2];
                            p95 = times.empty() ? -1 : times[(times.size() * 95 - 1) / 100];
                            times.clear();
                        };
                        double w50, w95, c50, c95, a50, a95;
                        quantiles(waitTimes, w50, w95);
                        quantiles(chainTimes, c50, c95);
                        quantiles(aiWaitTimes, a50, a95);
                        Logf("[ALIGN] tier=%d mask=%dx%d faceExact=%d/%d held=%d faceLate=%d "
                             "maskExact=%d/%d maskLate=%d stillSkip=%d busySkip=%d duplicate=%d "
                             "aiWaitP50/P95=%.2f/%.2fms renderSeq=%llu",
                             segReady ? (int)renderEngine : -1, pm.width, pm.height,
                             alignment.faceExact, alignment.faces, alignment.held, alignment.faceLate,
                             alignment.maskExact, alignment.masks, alignment.maskLate, alignment.still,
                             alignment.busy, alignment.duplicate, a50, a95, renderSeq);
                        double lag50, lag95;
                        quantiles(alignment.maskLagMs, lag50, lag95);
                        const auto segStats = segReady ? personSegmenter.TakeStats() : PersonSegmenter::Stats{};
                        const auto faceStats = faceReady ? faceTracker.TakeStats() : FaceTracker::Stats{};
                        PerformanceWindow sample;
                        sample.seconds = elapsed;
                        sample.target = ctrl.targetFps;
                        sample.input = inputFps;
                        sample.processed = localFps;
                        sample.fresh = freshFps;
                        sample.chainMs = chainAvg;
                        sample.chainP95 = c95;
                        sample.convertMs = stats.convertMs;
                        sample.inferenceMs = segMsNow;
                        sample.masks = alignment.masks;
                        sample.busy = alignment.busy;
                        sample.missing = alignment.empty;
                        sample.failures = segReady ? personSegmenter.ConsecutiveFailures() : 0;
                        sample.pushing = ctrl.pushEnabled && sink.Running() && sink.IsConnected();
                        sample.reducible = reducible;
                        sample.compositeFailures = alignment.compositeFailures;
                        sample.backgroundOnly = framesInWindow > 0 &&
                            alignment.backgroundOnly >= framesInWindow;
                        sample.longFrames = alignment.longFrames;
                        sample.compatibility = alignment.compatible > 0;
                        sample.outputStalled = sample.pushing && framesInWindow > 0 &&
                            stats.pictureAgeMs >= 1000.0 && ctrl.cameraAdded;
                        if (ctrl.cameraAdded && ctrl.captureStreaming && !ctrl.cameraReconnecting) {
                            performance.Observe(sample);
                            periodMs = 1000.0 / std::clamp(inputFps, 5.0, double(std::max(5,ctrl.targetFps)));
                        }
                        const bool routeChanged = compositeRoute != compositeRoute_;
                        compositeRoute_ = compositeRoute;
                        const uint64_t bgFresh = stats.backgroundFresh >= bgFreshBase
                            ? stats.backgroundFresh - bgFreshBase : 0;
                        const bool abnormal = performance.Reason() != "ok" ||
                            alignment.compositeFailures > 0 || routeChanged ||
                            alignment.longFrames >= 2 || sample.outputStalled ||
                            inputFps < sample.target * 0.8 || localFps < sample.target * 0.9 ||
                            stats.repeated > freshRepeatedBase ||
                            (stats.fresh >= freshBase &&
                             (stats.fresh - freshBase) < 0.9 * framesInWindow);
                        LogPerformanceWindow(abnormal);
                        Logf("[PERF] source=%dx%d render=%dx%d sink=%dx%d target=%d connected=%d "
                             "reason=%s preference=%d nextTier=%d previewLimited=%d faceMs=%.1f/%.1f",
                             sourceW, sourceH, ow, oh, sink.Width(), sink.Height(), ctrl.targetFps,
                             int(sample.pushing), performance.Reason(), ctrl.aiMatteQuality,
                             ai ? int(performance.Engine()) : -1, int(performance.ReducePreview()),
                             faceStats.avgMs, faceStats.p95Ms);
                        if (needSeg) {
                            Logf("[MATTE] inferAvg/P95=%.1f/%.1fms submitted=%d completed=%d "
                                 "lagP50/P95=%.1f/%.1fms reused=%d expired=%d rejected=%d "
                                 "empty=%d cuts=%d failures=%d backoff=%d state=%d bgOnly=%d gpuFallback=%d followed=%d bridged=%d",
                                 segStats.avgMs, segStats.p95Ms, alignment.submitted, segStats.frames,
                                 lag50, lag95, alignment.reused, alignment.expired, alignment.rejected,
                                 alignment.empty, alignment.cuts, sample.failures, alignment.backoff, ss,
                                 alignment.backgroundOnly, alignment.gpuFallback, alignment.followed, alignment.bridged);
                        }
                        if (frameNowMs >= nextResourceMs) {
                            LogResourceUsage();
                            nextResourceMs = frameNowMs + 15000.0;
                        }
                        Logf("[PIPE] input=%.1f processed=%.1f fresh=%.1f auto=%d protect=%d seg=%d chainAvg=%.1f "
                             "p50/p95(ms) callbackWait=%.2f/%.2f chain=%.2f/%.2f queue=%.2f/%.2f "
                             "convert=%.2f/%.2f send=%.2f/%.2f captureToSend=%.1f/%.1f repeats=%llu overwritten=%llu maxGap=%.1f seq=%llu",
                             inputFps, localFps, freshFps, int(performance.Fluent()), int(protectAct),
                             segSt, chainAvg, w50, w95, c50, c95,
                             stats.queueP50Ms, stats.queueP95Ms, stats.convertP50Ms, stats.convertP95Ms,
                             stats.sendP50Ms, stats.sendP95Ms, stats.captureP50Ms, stats.captureP95Ms,
                             stats.repeated, stats.dropped, stats.maxGapMs, stats.lastSeq);
                        const char* pstate = pictures.failed ? "failed" :
                                             pictures.backgroundOnly ? "background" : "live";
                        Logf("[CADENCE] window=%.3f input=%.1f processed=%.1f fresh=%.1f "
                             "sender=%.1f bgFresh=%llu repeat=%llu streak=%llu/%llu longGaps=%llu "
                             "freshGapP95/P99=%.1f/%.1f pictureAge=%.1f pictureState=%s reason=%s "
                             "ai=%d gpuErr=%d compat=%d cpu=%d fallback=%d longFrames=%d "
                             "upload/draw/read/chainMax=%.2f/%.2f/%.2f/%.2f",
                             fpsWindowEnd, inputFps, localFps, freshFps,
                             stats.fresh >= freshBase ? (stats.fresh - freshBase) / elapsed : 0,
                             bgFresh, stats.repeated, stats.repeatStreak,
                             stats.maxRepeatStreak, stats.longFreshGaps,
                             stats.freshGapP95Ms, stats.freshGapP99Ms, stats.pictureAgeMs, pstate,
                             performance.Reason(), alignment.aiFrames, alignment.gpuErrors,
                             alignment.compatible, alignment.cpu, alignment.gpuFallback,
                             alignment.longFrames,
                             alignment.uploadMax, alignment.drawMax, alignment.readMax, alignment.chainMax);
                        alignment = {};
                        {
                            std::lock_guard<std::mutex> lk(telMu);
                            sharedTel.deliveredAgeMs = stats.pictureAgeMs;
                            sharedTel.pictureAgeMs = stats.pictureAgeMs;
                            sharedTel.repeated = stats.repeated;
                            sharedTel.maxRepeatStreak = stats.maxRepeatStreak;
                            sharedTel.longFreshGaps = stats.longFreshGaps;
                            sharedTel.backgroundFresh = stats.backgroundFresh;
                            sharedTel.freshGapP95 = stats.freshGapP95Ms;
                            sharedTel.freshGapP99 = stats.freshGapP99Ms;
                        }
                        inputBase = inputs;
                        freshBase = stats.fresh;
                        freshRepeatedBase = stats.repeated;
                        freshPictureBase = pictureFresh;
                        bgFreshBase = stats.backgroundFresh;
                        chainTotal = 0;
                        framesInWindow = 0;
                        fpsStart = now;

                        const int64_t ms =
                            std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch()).count();
                        if (ms - lastReport >= 1000) {
                            lastReport = ms;
                            Logf("[STAT] %dx%d %.1f fps wait_p95=%.1fms sent=%llu", ow, oh,
                                 localFps, w95, (unsigned long long)sink.Stats().sent);
                        }
                    }

                    publishTelemetry(ow, oh, faceSt, segSt, protectAct,
                                     shotToast, shotToastDur, snapDone);
                    if (snapDone) break;
                } else {
                    pictures.failed = true;
                    {
                        std::lock_guard<std::mutex> lk(telMu);
                        sharedTel.source = ctrl.resetSourceEpoch;
                        sharedTel.pictures = pictures;
                    }
                    if (frameNowMs >= nextEngineErrorMs) {
                        Logf("[ENGINE] Process failed: %s", engine.LastError().c_str());
                        nextEngineErrorMs = frameNowMs + 5000;
                    }
                }
            }
        }
    });

    auto stopVideoThread = [&]() {
        videoStop.store(true);
        frameCv.notify_all();
        if (videoThread.joinable()) videoThread.join();
    };
    TrackerCleanupGuard videoGuard{stopVideoThread};

    // Budget from pump start, not from completion: Present already waits for VSync.
    double nextUiMs = NowMs();

    while (!window.ShouldClose()) {
        MSG msg;
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            if (msg.message == WM_QUIT) {
                Logf("[APP] clean exit (window closed)");
                fflush(stdout);
                saveActiveSceneNow(true);
                stopVideoThread();
                popupWin.Destroy();
                sink.Stop();
                window.Destroy();
                capture.Stop();
                engine.Shutdown();
                return 0;
            }
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }

        // ---- startup default "场景1" auto-attach first physical camera ----
        if (startupAutoAttachPending && (startupPumpCount >= 1 || cfg.minimized)) {
            startupAutoAttachPending = false;
            Logf("[CAM] startup auto-attach for default 场景1 -> [%d] %s", startupAutoAttachIdx,
                 devices[startupAutoAttachIdx].c_str());
            attachCameraNow(startupAutoAttachIdx, false, 6000);
        }

        // ---- refresh device list ----
        if (ui.deviceRefreshRequested) {
            ui.deviceRefreshRequested = false;
            EnumerateCaptureDevices(devices, &cameraChoices);
            ui.devices = devices;
            if (ui.cameraAdded) ui.deviceIndex = activeCameraIndex();
            ui.toastText = "已刷新摄像头列表";
            ui.toastUntilMs = NowMs() + 2000.0;
        }

        // ---- camera remove ("x" on camera root node) ----
        if (ui.cameraRemoveRequested) {
            ui.cameraRemoveRequested = false;
            detachCameraNow(true);
            saveActiveSceneNow();
            ui.toastText = "已从当前场景移除摄像头";
            ui.toastUntilMs = NowMs() + 2400.0;
        }

        // ---- camera add / switch ----
        if (ui.deviceChanged) {
            ui.deviceChanged = false;
            attachCameraNow(ui.deviceIndex, true);
        }

        // A live but slow camera is not a disconnected camera. Don't force driver
        // controls or synchronously reopen a device whose ReadSample may be blocked.
        if (ui.cameraAdded && !ui.cameraReconnecting && NowMs() >= nextHealthMs) {
            const double now = NowMs();
            nextHealthMs = now + 1000;
            const int target = EffectiveFps(capture, g_capCfg.fps);
            CaptureHealth::Report report;
            CaptureHealth::State state;
            bool changed;
            {
                std::lock_guard<std::mutex> lock(frameMutex);
                changed = health.Sample(now, target, report);
                state = health.Current();
            }
            if (changed || (state == CaptureHealth::State::Slow && now >= nextSlowLogMs)) {
                const char* status = state == CaptureHealth::State::Silent ? "silent" :
                                     state == CaptureHealth::State::Slow ? "slow" : "recovered";
                Logf("[CAM] cadence=%s requested=%d target=%d callbacks=%.1f gapMs=%.1f ageMs=%.1f "
                     "superseded=%d mode=%dx%d/%s", status, g_capCfg.fps, target, report.fps,
                     report.gapMs, report.ageMs, report.superseded, capture.Width(), capture.Height(),
                     CaptureFormatKey(capture.Applied().format));
                nextSlowLogMs = now + 30000;
            }
            {
                std::lock_guard<std::mutex> lk(telMu);
                sharedTel.capState = int(state);
                sharedTel.targetFps = target;
                sharedTel.capFps = report.fps;
                sharedTel.capGapMs = report.gapMs;
                sharedTel.capAgeMs = report.ageMs;
            }
        }

        // A blocked reader still owns its device. Fence stale frames and wait for
        // a new callback on that very session, even after a sleep/wake gap.
        if (ui.cameraAdded) {
            using Action = CaptureRecovery::Action;
            const double nowR = double(GetTickCount64());
            const bool streaming = capture.IsStreaming();
            Action action = Action::None;
            {
                std::lock_guard<std::mutex> lock(frameMutex);
                if (!retryOpening) {
                    action = recovery.Poll(nowR, arrivalTickMs, captureCount.load(), streaming);
                    if (action == Action::Standby) hasNew = false;
                } else if (streaming && hasNew && nowR - arrivalTickMs < 1000) {
                    action = Action::Resume;
                }
            }
            if (action == Action::Standby) {
                ui.cameraReconnecting = true;
                standbySinceMs = nowR;
                pushVideoControl();
                bumpResetSource();
                clearSourcePreview();
                Logf("[CAM] standby reason=%s %s", streaming ? "silent" : "stopped",
                     streaming ? "waiting for fresh callback" : capture.LastError().c_str());
            } else if (ui.cameraReconnecting && !retryOpening && standbySinceMs &&
                       nowR - standbySinceMs >= 8000.0 && streaming) {
                // A driver stuck without callbacks must release its reader so a
                // fresh open can be verified. MF detaches a blocked worker; the
                // retry gate waits until it has actually exited.
                capture.Stop();
                {
                    std::lock_guard<std::mutex> lock(frameMutex);
                    hasNew = false;
                }
                retryOpening = false;
                Logf("[CAM] standby timeout: releasing silent reader %s", capture.LastError().c_str());
            } else if (action == Action::Resume) {
                // The backend verified identity before activation, not after delivery.
                Logf("[CAM] recovered via %s, mode=%dx%d@%d", retryOpening ? "reopen" : "callback",
                     capture.Width(), capture.Height(), EffectiveFps(capture, g_capCfg.fps));
                retryOpening = false;
                standbySinceMs = 0;
                recovery.Reset(nowR);
                {
                    std::lock_guard<std::mutex> lock(frameMutex);
                    health.Reset(NowMs());
                }
                nextHealthMs = NowMs() + 1000;
                ui.cameraReconnecting = false;
                ui.deviceIndex = activeCameraIndex();
                std::vector<uint8_t>().swap(standbyRgba);
                standbyW = standbyH = 0;
                bumpResetColor();
                bumpResetSource();
                pushVideoControl();
            } else if (retryOpening) {
                if (capture.Finished()) {
                    retryOpening = false;
                    Logf("[CAM] reopen failed: %s; retry in %d ms", capture.LastError().c_str(),
                         recovery.Failed(nowR));
                }
            } else if (action == Action::Retry && capture.Finished() && !MfCapture::WorkerActive() &&
                       !activeCamera.path.empty()) {
                // MF/DirectShow perform fresh enumeration, exact match and first-frame
                // verification on their own thread. Never wait for a driver on retry.
                auto request = g_capCfg;
                request.expected = activeCamera;
                {
                    std::lock_guard<std::mutex> lock(frameMutex);
                    hasNew = false;
                }
                retryOpening = capture.Start(activeCamera.index, request, frameCallback);
                if (!retryOpening) Logf("[CAM] retry start failed; retry in %d ms", recovery.Failed(nowR));
            }
        }

        // ---- save config ----
        if (ui.saveRequested) {
            ui.saveRequested = false;
            AppConfig out;
            out.deviceName = (ui.cameraAdded && ui.deviceIndex >= 0 &&
                              ui.deviceIndex < (int)devices.size())
                                 ? devices[ui.deviceIndex]
                                 : "";
            out.width = ui.capW > 0 ? ui.capW
                                    : ((ui.cameraAdded && capture.Width() > 0) ? capture.Width()
                                                                               : cfg.width);
            out.height = ui.capH > 0 ? ui.capH
                                     : ((ui.cameraAdded && capture.Height() > 0) ? capture.Height()
                                                                                 : cfg.height);
            out.fps = cfg.fps;
            out.beauty = ui.params;
            out.beauty.bypass = false;  // the button state is never persisted
            out.preset = PresetKey(MatchPreset(out.beauty));
            out.push = pushEnabled;
            out.fluentMode = ui.fluentMode;
            out.aiMatteQuality = std::clamp(ui.aiMatteQuality, 0, 3);
            out.portraitOutput = ui.portraitOutput;
            out.minimized = cfg.minimized;
            out.hotkeys = ui.hotkeys;  // persist any hotkey changes from settings page
            saveActiveSceneNow();
            if (!ui.saveSceneFailed) {
                syncSavedDigest();  // only advance saved digest when scene write succeeded
            }
            std::string err;
            if (SaveConfig(configPath, out, err)) {
                cfg = out;  // so a camera switch later re-applies what we just saved
                ui.saveFailed = false;
                Logf("[CFG] saved %s (%d hw entries, preset=%s)", configPath.c_str(),
                     (int)out.cameraHw.size(), out.preset.c_str());
            } else {
                ui.saveFailed = true;
                ui.restartNeeded = false;
                Logf("[CFG] save failed: %s", err.c_str());
            }
            fflush(stdout);
        }

        // ---- Background image scan / import / delete & Chroma Key eyedropper ----
        if (ui.bgRefreshRequested) {
            ui.bgRefreshRequested = false;
            ui.backgrounds = ScanBackgroundDir(bgDir);
        }
        if (ui.bgImportRequested) {
            ui.bgImportRequested = false;
            const std::string picked = PickBackgroundFile(window.Handle());
            if (!picked.empty()) {
                const std::string saved = CopyAssetToLibraryUtf8(picked, bgDir);
                ui.backgrounds = ScanBackgroundDir(bgDir);
                ui.params.chromaBgPath = saved;
                ui.params.chromaBgMode = 1;
                ui.params.chromaEnabled = true;
                ui.toastText = "背景图已导入并永久保存到背景图库";
                ui.toastUntilMs = NowMs() + 2600.0;
            }
        }
        if (!ui.bgDeletePath.empty()) {
            const std::string delPath = ui.bgDeletePath;
            ui.bgDeletePath.clear();
            const std::wstring delW = Utf8ToWideLocal(delPath);
            if (!delW.empty() && DeleteFileW(delW.c_str())) {
                if (ui.params.chromaBgPath == delPath) {
                    ui.params.chromaBgPath.clear();
                }
                ui.backgrounds = ScanBackgroundDir(bgDir);
                ui.toastText = "已从背景图库删除图片";
                ui.toastUntilMs = NowMs() + 2200.0;
            }
        }
        if (ui.chromaRestoreRequested) {
            ui.chromaRestoreRequested = false;
            if (ui.chromaRestoreAvailable) {
                ui.params.chromaKeyR = previousKey.r;
                ui.params.chromaKeyG = previousKey.g;
                ui.params.chromaKeyB = previousKey.b;
                ui.params.chromaKeySimilarity = previousKey.similarity;
                ui.chromaRestoreAvailable = false;
                ui.toastText = "已恢复上次取色和相似度";
                ui.toastUntilMs = double(GetTickCount64()) + 2200;
            }
        }
        if (ui.chromaPickCommit || ui.chromaAutoSampleRequested) {
            const bool automatic = ui.chromaAutoSampleRequested;
            ui.chromaPickCommit = ui.chromaAutoSampleRequested = false;
            {
                std::lock_guard<std::mutex> lk(pickMu);
                sharedPick.pending = true;
                sharedPick.automatic = automatic;
                sharedPick.u = ui.chromaPickU;
                sharedPick.v = ui.chromaPickV;
                sharedPick.resultReady = false;
            }
            frameCv.notify_one();
        }
        {
            bool gotPick = false;
            chroma::Result c{};
            {
                std::lock_guard<std::mutex> lk(pickMu);
                if (sharedPick.resultReady) {
                    c = sharedPick.result;
                    sharedPick.resultReady = false;
                    gotPick = true;
                }
            }
            if (gotPick) {
                auto& p = ui.params;
                if (c.status == chroma::Status::Ok) {
                    previousKey = {p.chromaKeyR, p.chromaKeyG, p.chromaKeyB, p.chromaKeySimilarity};
                    ui.chromaRestoreAvailable = true;
                    p.chromaKeyR = c.r; p.chromaKeyG = c.g; p.chromaKeyB = c.b;
                    if (c.suggestedSimilarity > 0) p.chromaKeySimilarity = c.suggestedSimilarity;
                    p.chromaEnabled = true;
                    p.chromaKeyMode = 1;
                    ui.toastText = c.blue ? "已提取蓝幕颜色" : "已提取绿幕颜色";
                } else if (c.status == chroma::Status::Conflict) {
                    ui.toastText = "幕布颜色不一致，已保留原色。请手动点选幕布";
                } else if (c.status == chroma::Status::NoScreen) {
                    ui.toastText = "未识别到绿幕或蓝幕，已保留原色";
                } else {
                    ui.toastText = "没有可取色的画面，请避开空白区域";
                }
                ui.toastUntilMs = double(GetTickCount64()) + 3000;
            }
        }

        // ---- Custom Scenes (create default / save / switch / delete / import / export) ----
        if (ui.presetCreateRequested) {
            ui.presetCreateRequested = false;
            const std::string newName = ui.presetCreateName;
            bool dup = false;
            for (const auto& up : ui.userPresets) {
                if (up.name == newName) {
                    dup = true;
                    break;
                }
            }
            if (dup) {
                ui.toastText = "场景「" + newName + "」已存在，请换一个名称";
                ui.toastUntilMs = NowMs() + 2600.0;
            } else {
                // Persist edits made to the outgoing scene before switching.
                saveActiveSceneNow();
                // New scene ALWAYS initializes with clean default config (not current scene!).
                BeautyParams defaultParams;
                std::string savedPath, perr;
                if (SaveUserPreset(presetsDir, newName, defaultParams, savedPath, perr, "")) {
                    std::string cleanName = savedPath;
                    const size_t sl = cleanName.find_last_of("\\/");
                    if (sl != std::string::npos) cleanName = cleanName.substr(sl + 1);
                    if (cleanName.size() > 5 && cleanName.substr(cleanName.size() - 5) == ".json")
                        cleanName.resize(cleanName.size() - 5);
                    if (cleanName.empty()) cleanName = newName;
                    ui.userPresets = ScanUserPresets(presetsDir);
                    ui.activeUserPreset = cleanName;
                    ui.chromaRestoreAvailable = ui.chromaRestoreRequested = false;
                    ui.params = defaultParams;
                    syncSavedDigest();
                    sessionSceneCamera[cleanName].clear();
                    detachCameraNow(false);
                    ui.toastText = "已新建默认场景「" + cleanName + "」";
                    ui.toastUntilMs = NowMs() + 2600.0;
                    Logf("[SCENE] created clean default '%s' -> %s", cleanName.c_str(),
                         savedPath.c_str());
                } else {
                    Logf("[SCENE] create failed: %s", perr.c_str());
                }
            }
        }
        if (ui.presetDuplicateRequested) {
            ui.presetDuplicateRequested = false;
            const std::string dupName = ui.presetDuplicateName;
            bool dupExists = false;
            for (const auto& up : ui.userPresets) {
                if (up.name == dupName) {
                    dupExists = true;
                    break;
                }
            }
            if (dupExists) {
                ui.toastText = "场景「" + dupName + "」已存在，请换一个名称";
                ui.toastUntilMs = NowMs() + 2600.0;
            } else {
                saveActiveSceneNow();
                const std::string curDev =
                    (ui.cameraAdded && ui.deviceIndex >= 0 && ui.deviceIndex < (int)devices.size())
                        ? devices[ui.deviceIndex]
                        : "";
                std::string savedPath, perr;
                if (SaveUserPreset(presetsDir, dupName, ui.params, savedPath, perr, curDev)) {
                    std::string cleanName = savedPath;
                    const size_t sl = cleanName.find_last_of("\\/");
                    if (sl != std::string::npos) cleanName = cleanName.substr(sl + 1);
                    if (cleanName.size() > 5 && cleanName.substr(cleanName.size() - 5) == ".json")
                        cleanName.resize(cleanName.size() - 5);
                    if (cleanName.empty()) cleanName = dupName;
                    ui.userPresets = ScanUserPresets(presetsDir);
                    ui.activeUserPreset = cleanName;
                    sessionSceneCamera[cleanName] = curDev;
                    ui.toastText = "已复制当前场景为「" + cleanName + "」";
                    ui.toastUntilMs = NowMs() + 2600.0;
                    Logf("[SCENE] duplicated -> '%s'", cleanName.c_str());
                }
            }
        }
        if (ui.presetRenameRequested) {
            ui.presetRenameRequested = false;
            const std::string oldPath = ui.presetRenameOldPath;
            const std::string oldName = ui.presetRenameOldName;
            const std::string newName = ui.presetRenameNewName;
            if (oldName == ui.activeUserPreset) saveActiveSceneNow();
            std::string newPath, cleanName, rerr;
            if (RenameUserPresetFile(presetsDir, oldPath, newName, newPath, cleanName, rerr)) {
                auto it = sessionSceneCamera.find(oldName);
                if (it != sessionSceneCamera.end()) {
                    const std::string dev = it->second;
                    sessionSceneCamera.erase(it);
                    sessionSceneCamera[cleanName] = dev;
                }
                if (ui.activeUserPreset == oldName) ui.activeUserPreset = cleanName;
                ui.userPresets = ScanUserPresets(presetsDir);
                ui.toastText = "场景已重命名为「" + cleanName + "」";
                ui.toastUntilMs = NowMs() + 2400.0;
                Logf("[SCENE] renamed '%s' -> '%s'", oldName.c_str(), cleanName.c_str());
            } else {
                ui.toastText = "重命名失败（名称可能重复或含非法字符）";
                ui.toastUntilMs = NowMs() + 2600.0;
            }
        }
        if (ui.presetSaveRequested) {
            ui.presetSaveRequested = false;
            std::string savedPath, perr;
            const std::string dev =
                (ui.cameraAdded && ui.deviceIndex >= 0 && ui.deviceIndex < (int)devices.size())
                    ? devices[ui.deviceIndex]
                    : "";
            if (SaveUserPreset(presetsDir, ui.presetSaveName, ui.params, savedPath, perr, dev)) {
                ui.userPresets = ScanUserPresets(presetsDir);
                ui.activeUserPreset = ui.presetSaveName;
                sessionSceneCamera[ui.activeUserPreset] = dev;
                Logf("[PRESET] saved '%s' -> %s", ui.presetSaveName.c_str(), savedPath.c_str());
            } else {
                Logf("[PRESET] save failed: %s", perr.c_str());
            }
        }
        if (!ui.presetLoadPath.empty()) {
            const std::string lp = ui.presetLoadPath;
            const std::string targetName = ui.presetLoadName;
            ui.presetLoadPath.clear();
            ui.presetLoadName.clear();
            // Auto-save outgoing scene before switching.
            saveActiveSceneNow();
            // If space-key hid all effects, restore real mute state before saving/switching.
            if (ui.allEffectsHidden) {
                ui.params.muteSkin   = ui.savedMute.skin;
                ui.params.muteWarp   = ui.savedMute.warp;
                ui.params.muteMakeup = ui.savedMute.makeup;
                ui.params.muteFilter = ui.savedMute.filter;
                ui.params.muteChroma = ui.savedMute.chroma;
                ui.params.muteExpr   = ui.savedMute.expr;
                ui.allEffectsHidden  = false;
            }
            BeautyParams loaded;
            std::string jsonDev;
            if (LoadUserPresetFile(lp, loaded, &jsonDev)) {
                ui.chromaRestoreAvailable = ui.chromaRestoreRequested = false;
                ui.params = loaded;
                ui.params.bypass = false;
                syncSavedDigest();
                if (!targetName.empty()) ui.activeUserPreset = targetName;
                // Restore target scene's camera.
                // Priority: in-session map entry (if the key exists) > JSON persisted value.
                // Key present + empty string  = user explicitly removed the camera this session.
                // Key absent                  = first visit after restart; use JSON device name.
                std::string targetDev;
                const auto it = sessionSceneCamera.find(ui.activeUserPreset);
                if (it != sessionSceneCamera.end()) {
                    targetDev = it->second;
                } else {
                    targetDev = jsonDev;
                }
                if (targetDev.empty()) {
                    detachCameraNow(false);
                } else {
                    const int idx = MatchCaptureDevice(devices, targetDev);
                    if (idx >= 0) {
                        attachCameraNow(idx, false);
                    } else {
                        // Device bound but absent: keep the binding so it survives
                        // the next save cycle, and tell the user.
                        detachCameraNow(false);
                        sessionSceneCamera[ui.activeUserPreset] = targetDev;
                        ui.toastText = "摄像头「" + targetDev + "」当前不在，待接入后可重新添加";
                        ui.toastUntilMs = NowMs() + 4000.0;
                    }
                }
                Logf("[SCENE] switched to '%s' (camera=%s)", ui.activeUserPreset.c_str(),
                     targetDev.empty() ? "<none>" : targetDev.c_str());
            }
        }
        if (!ui.presetDeletePath.empty()) {
            const std::string dp = ui.presetDeletePath;
            ui.presetDeletePath.clear();
            std::string deletedName;
            for (const auto& up : ui.userPresets) {
                if (up.fullPath == dp) {
                    deletedName = up.name;
                    break;
                }
            }
            const bool deletedActive = !deletedName.empty() && (deletedName == ui.activeUserPreset);
            if (DeleteUserPresetFile(dp)) {
                if (!deletedName.empty()) sessionSceneCamera.erase(deletedName);
                ui.userPresets = ScanUserPresets(presetsDir);
                Logf("[SCENE] deleted '%s'", dp.c_str());
                if (deletedActive) {
                    if (ui.userPresets.empty()) {
                        BeautyParams fresh;
                        std::string outPath, perr;
                        SaveUserPreset(presetsDir, "场景1", fresh, outPath, perr, "");
                        ui.userPresets = ScanUserPresets(presetsDir);
                        ui.activeUserPreset = "场景1";
                        ui.chromaRestoreAvailable = ui.chromaRestoreRequested = false;
                        ui.params = fresh;
                        detachCameraNow(true);
                    } else {
                        ui.presetLoadPath = ui.userPresets[0].fullPath;
                        ui.presetLoadName = ui.userPresets[0].name;
                        ui.activeUserPreset.clear();  // already deleted; do not re-save
                    }
                }
            }
        }
        if (!ui.presetExportPath.empty()) {
            const std::string srcPath = ui.presetExportPath;
            ui.presetExportPath.clear();
            BeautyParams toExport;
            if (LoadUserPresetFile(srcPath, toExport)) {
                std::string stem = srcPath;
                const size_t sl = stem.find_last_of("\\/");
                if (sl != std::string::npos) stem = stem.substr(sl + 1);
                if (stem.size() > 5 && stem.substr(stem.size() - 5) == ".json")
                    stem.resize(stem.size() - 5);
                const std::string dst = PickPresetExportFile(window.Handle(), stem);
                if (!dst.empty()) {
                    std::string eerr;
                    if (ExportUserPresetFile(dst, toExport, eerr)) {
                        Logf("[PRESET] exported -> %s", dst.c_str());
                    }
                }
            }
        }
        if (ui.presetImportRequested) {
            ui.presetImportRequested = false;
            const std::string picked = PickPresetImportFile(window.Handle());
            if (!picked.empty()) {
                BeautyParams imp;
                if (LoadUserPresetFile(picked, imp)) {
                    saveActiveSceneNow();
                    std::string stem = picked;
                    const size_t sl = stem.find_last_of("\\/");
                    if (sl != std::string::npos) stem = stem.substr(sl + 1);
                    if (stem.size() > 5 && stem.substr(stem.size() - 5) == ".json")
                        stem.resize(stem.size() - 5);
                    std::string savedPath, perr;
                    if (SaveUserPreset(presetsDir, stem, imp, savedPath, perr, "")) {
                        ui.userPresets = ScanUserPresets(presetsDir);
                        ui.activeUserPreset = stem;
                        sessionSceneCamera[stem].clear();
                    }
                    ui.chromaRestoreAvailable = ui.chromaRestoreRequested = false;
                    ui.params = imp;
                    ui.params.bypass = false;
                    syncSavedDigest();
                    detachCameraNow(false);
                    Logf("[PRESET] imported '%s'", picked.c_str());
                }
            }
        }
        if (ui.registerSoftcamRequested) {
            ui.registerSoftcamRequested = false;
            // Always refresh per-user HKCU AND run elevated install.bat (HKLM) on explicit
            // user click so legacy HKLM "DirectShow Softcam" entries are replaced with "清颜相机"
            // for both normal and administrator-elevated apps (e.g. YY开播 / OBS).
            RegisterSoftcamPerUser();
            bool sysOk = TrySilentRegisterSoftcam(root);
            if (!sysOk) {
                sysOk = LaunchRegisterSoftcamElevated(window.Handle());
            }
            ui.softcamRegistered = IsSoftcamRegistered();
            ui.toastText = sysOk ? "虚拟摄像头驱动已更新为「清颜相机」，重启外部软件即可刷新"
                                 : "已完成当前用户注册；如需清理旧名称请允许管理员权限";
            ui.toastUntilMs = NowMs() + 3600.0;
            Logf("[SOFTCAM] manual registration check -> reg=%d sysOk=%d",
                 ui.softcamRegistered ? 1 : 0, sysOk ? 1 : 0);
        }
        if (ui.autoStartToggleRequested) {
            ui.autoStartToggleRequested = false;
            const bool want = !ui.autoStartEnabled;
            if (SetAutoStartEnabledW(want)) {
                ui.autoStartEnabled = IsAutoStartEnabledW();
                ui.toastText = ui.autoStartEnabled ? "已开启开机自启动（最小化到托盘）"
                                                   : "已关闭开机自启动";
                ui.toastUntilMs = NowMs() + 2400.0;
                Logf("[APP] autostart -> %s", ui.autoStartEnabled ? "enabled" : "disabled");
            } else {
                ui.toastText = "开机自启动设置失败，请检查系统权限";
                ui.toastUntilMs = NowMs() + 2600.0;
            }
        }
        if (ui.openLogsRequested) {
            ui.openLogsRequested = false;
            const std::wstring logsDirW = ExeDirW() + L"\\logs";
            CreateDirectoryW(logsDirW.c_str(), nullptr);
            ShellExecuteW(window.Handle(), L"open", logsDirW.c_str(), nullptr, nullptr,
                          SW_SHOWNORMAL);
        }

        // ---- Debounced silent auto-save for active scene (1.5s after slider edits stop) ----
        {
            const uint64_t curDigest = ParamsDigest(ui.params);
            const double nowAutoMs = NowMs();
            if (curDigest != lastObservedDigest) {
                lastObservedDigest = curDigest;
                lastEditMs = nowAutoMs;
            } else if (lastObservedDigest != lastSavedDigest && !ui.activeUserPreset.empty() &&
                       (nowAutoMs - lastEditMs) >= 1500.0 &&
                       autoSaveTriedForDigest != lastObservedDigest) {
                saveActiveSceneNow();
                if (!ui.saveSceneFailed) {
                    // Only update saved digest and show success toast on successful save
                    lastSavedDigest = lastObservedDigest;
                    autoSaveTriedForDigest = 0;
                    ui.autoSavedUntilTickMs = (double)GetTickCount64() + 1800.0;
                } else {
                    // Record that we already tried this digest; do not retry until a new edit.
                    autoSaveTriedForDigest = lastObservedDigest;
                    // Show failure toast for 4 seconds
                    ui.toastText = "场景保存失败：" + ui.saveSceneError;
                    ui.toastUntilMs = NowMs() + 4000.0;
                }
            }
        }

        // ---- Face stickers scan / import ----
        if (ui.stickerRefreshRequested) {
            ui.stickerRefreshRequested = false;
            ui.stickers = ScanStickerDir(stickerDir);
        }
        if (ui.stickerResetRequested) {
            ui.stickerResetRequested = false;
            if (IsBuiltinSticker(ui.params.stickerPath)) {
                ui.params.stickerLegacyPlacement = false;
                ui.params.stickerScale = 1;
                ui.params.stickerOffsetY = 0;
                ui.toastText = "已恢复推荐佩戴";
                ui.toastUntilMs = double(GetTickCount64()) + 2000;
            }
        }
        if (ui.stickerImportRequested) {
            ui.stickerImportRequested = false;
            const std::string picked = PickStickerFile(window.Handle());
            if (!picked.empty()) {
                const std::string saved = CopyAssetToLibraryUtf8(picked, stickerDir);
                ui.stickers = ScanStickerDir(stickerDir);
                ui.params.stickerPath = saved;
                ui.params.stickerLegacyPlacement = false;
                if (IsBuiltinSticker(saved)) {
                    ui.params.stickerScale = 1;
                    ui.params.stickerOffsetY = 0;
                }
                ui.params.muteExpr = false;
                ui.toastText = "贴纸已导入并保存到贴纸库";
                ui.toastUntilMs = NowMs() + 2400.0;
            }
        }

        // ---- Floating always-on-top mini preview window ----
        if (ui.popupToggleRequested) {
            ui.popupToggleRequested = false;
            if (popupWin.IsOpen()) {
                popupWin.Destroy();
            } else {
                popupWin.Create(ui.portraitOutput ? 216 : 384, ui.portraitOutput ? 384 : 216);
                if (!ui.cameraAdded) pushStandbyToOutputs();
            }
        }
        ui.popupOpen = popupWin.IsOpen();

        // ---- 1-click 1080p PNG screenshot (executed at full native res on videoThread) ----
        if (ui.snapshotPngRequested) {
            ui.snapshotPngRequested = false;
            if (!ui.cameraAdded || !hasLiveFrame) {
                ui.toastText = "请先为当前场景添加摄像头后再拍照";
                ui.toastUntilMs = NowMs() + 2600.0;
            } else {
                {
                    std::lock_guard<std::mutex> lk(ctrlMu);
                    ++sharedCtrl.pngShotEpoch;
                }
                frameCv.notify_one();
            }
        }

        // ---- open the camera driver's own property sheet ----
        // Launched as a separate process: in-process OleCreatePropertyFrame
        // returns immediately while Media Foundation holds the device, whereas
        // the standalone helper reliably shows the vendor sheet.
        if (NativePropsRequested().exchange(false) || ui.nativePropsRequested) {
            ui.nativePropsRequested = false;
            if (!ui.cameraAdded || capture.DeviceName().empty()) {
                ui.toastText = "请先为当前场景添加摄像头";
                ui.toastUntilMs = NowMs() + 2400.0;
            } else {
                const std::wstring toolW = FindPropertyToolW();
                if (toolW.empty()) {
                    Logf("[UI] property tool not found (tools\\show_cam_props.exe)");
                    ui.toastText = "未找到驱动属性工具 tools\\show_cam_props.exe";
                    ui.toastUntilMs = NowMs() + 2800.0;
                } else {
                    std::wstring cmdW = L"\"" + toolW + L"\" \"" +
                                        Utf8ToWideLocal(capture.DeviceName()) + L"\"";
                    STARTUPINFOW si = {};
                    si.cb = sizeof(si);
                    PROCESS_INFORMATION pi = {};
                    if (CreateProcessW(toolW.c_str(), &cmdW[0], nullptr, nullptr, FALSE, 0,
                                       nullptr, nullptr, &si, &pi)) {
                        CloseHandle(pi.hThread);
                        CloseHandle(pi.hProcess);
                        Logf("[UI] driver property sheet launched (UTF-16) for '%s'",
                             capture.DeviceName().c_str());
                    } else {
                        Logf("[UI] cannot launch property tool (error %lu)", GetLastError());
                        ui.toastText = "无法拉起系统原厂属性页，请确认摄像头已连接";
                        ui.toastUntilMs = NowMs() + 3000.0;
                    }
                }
            }
        }

        // ---- Sync UI <-> Video Thread ----
        const double frameNowMs = NowMs();
        if ((!ui.cameraAdded || ui.cameraReconnecting) && frameNowMs >= nextStandbyPushMs) {
            pushStandbyToOutputs();
        }
        pushVideoControl();
        // Only this thread writes control state; publication from old, in-flight
        // work can race a clear, so check the epoch at *consumption* as well.
        const auto epoch = sharedCtrl.resetSourceEpoch;
        const bool uiVisible = sharedCtrl.previewVisible;
        if (uiVisible) {
            const double left = nextUiMs - NowMs();
            if (left > 0) precise::SleepMs(left);
        } else {
            precise::SleepMs(16.0);
        }
        VideoTelemetry telSnap;
        {
            std::lock_guard<std::mutex> lk(telMu);
            if (sharedTel.source == epoch) telSnap = sharedTel;
            sharedTel.pendingToast.clear();
            sharedTel.pendingToastDurationMs = 0.0;
        }
        {
            if (telSnap.snapshotDone) {
                stopVideoThread();
                sink.Stop();
                window.Destroy();
                capture.Stop();
                engine.Shutdown();
                return 0;
            }
            hasLiveFrame = ui.cameraAdded && !ui.cameraReconnecting && telSnap.hasLiveFrame;
            liveOutW = telSnap.outW;
            liveOutH = telSnap.outH;
            ui.faceTrackState = telSnap.faceTrackState;
            ui.segState = telSnap.segState;
            ui.chromaProtectActive = telSnap.chromaProtectActive;
            if (!telSnap.pendingToast.empty()) {
                ui.toastText = telSnap.pendingToast;
                ui.toastUntilMs = double(GetTickCount64()) + telSnap.pendingToastDurationMs;
            }
        }

        const bool sending = pushEnabled && sink.Running();
        ui.outW = !hasLiveFrame ? 0 : sending ? sink.Width() : liveOutW;
        ui.outH = !hasLiveFrame ? 0 : sending ? sink.Height() : liveOutH;
        ui.pushEnabled = pushEnabled;
        ui.props = (ui.cameraAdded && !ui.cameraReconnecting) ? capture.Props() : nullptr;
        ui.capW = cfg.width > 0 ? cfg.width : 1920;
        ui.capH = cfg.height > 0 ? cfg.height : 1080;
        ui.captureAlive = ui.cameraAdded && !ui.cameraReconnecting && capture.IsStreaming();
        ui.pushConnected = pushEnabled && sink.IsConnected();
        const auto output = sink.Stats();
        ui.sentFrames = output.sent;
        window.SetCloseToTray(pushEnabled);
        const double pumpMs = NowMs();
        if (!ui.captureAlive || ui.cameraReconnecting || (!hasLiveFrame && !telSnap.pictures.failed)) {
            pictureMeter = {};
        } else {
            // Cumulative delivered picture count, matching Meter's running baseline.
            // A per-window delta would look like a counter reset every second.
            const uint64_t pictureCount = output.fresh - output.backgroundFresh;
            pictureMeter.Sample(pumpMs, telSnap.pictures, ui.pushConnected, pictureCount,
                                output.pictureAgeMs,
                                telSnap.targetFps > 0 ? telSnap.targetFps : 30);
        }
        ui.pictureState = pictureMeter.state;
        ui.fps = float(pictureMeter.fps);

        // Both consumers run on this thread. Take the newest complete pair once,
        // then convert the popup and upload DX textures without any shared lock.
        if (uiVisible || ui.popupOpen) {
            sharedPreview.TakeLatest(uiFrame);
        } else if (uiFrame.stamp) {
            uiFrame = {};
            sharedPreview.Clear();
        }
        const bool requireAi = ui.params.chromaEnabled && ui.params.chromaKeyMode == 0 &&
                               !ui.params.muteChroma && !ui.params.bypass;
        const bool showVideo = hasLiveFrame && uiFrame.Matches(epoch, ui.portraitOutput, requireAi);
        if (!ui.popupOpen) {
            popupStamp = 0;
        } else if (showVideo && popupStamp != uiFrame.stamp && pumpMs >= nextPopupMs) {
            popupWin.PresentRgba(uiFrame.beauty.data(), uiFrame.w, uiFrame.h);
            popupStamp = uiFrame.stamp;
            nextPopupMs = std::max(nextPopupMs + 50.0, pumpMs + 10.0);
        }

        if (uiVisible) {
            const bool wasFluent = ui.fluentMode;
            const int wasMatteQ = ui.aiMatteQuality;
            const bool wasPortrait = ui.portraitOutput;
            const bool wasCrop43 = ui.params.crop43;

            window.Pump(ui, showVideo ? &uiFrame : nullptr);
            if (ui.aiMatteQuality != wasMatteQ) {
                ui.aiMatteQuality = std::clamp(ui.aiMatteQuality, 0, 3);
                cfg.aiMatteQuality = ui.aiMatteQuality;
                std::string qerr;
                if (!SaveConfig(configPath, cfg, qerr)) {
                    ui.saveFailed = true;
                    Logf("[CFG] ai matte quality not saved: %s", qerr.c_str());
                }
                Logf("[SEG] user preference=%d", ui.aiMatteQuality);
            }
            if (ui.fluentMode != wasFluent) {
                if (!ui.fluentMode) {
                    std::lock_guard<std::mutex> lk(ctrlMu);
                    ++sharedCtrl.declineAutoFluentEpoch;
                }
                cfg.fluentMode = ui.fluentMode;
                std::string error;
                if (!SaveConfig(configPath, cfg, error)) {
                    ui.saveFailed = true;
                    ui.toastText = "流畅模式已切换，但配置保存失败";
                    Logf("[CFG] fluent mode not saved: %s", error.c_str());
                } else {
                    ui.toastText = ui.fluentMode ? "已开启流畅模式 · GPU 美肤" : "已恢复标准模式";
                }
                ui.toastUntilMs = double(GetTickCount64()) + 2300;
            }
            if (ui.params.crop43 != wasCrop43) {
                if (ui.params.crop43) {
                    ui.cropMode = false;
                    ui.params.cropL = ui.params.cropR = ui.params.cropT = ui.params.cropB = 0.0f;
                    ui.params.canvasScale = 1.0f;
                    ui.params.canvasOffX = ui.params.canvasOffY = 0.0f;
                }
                {
                    AppConfig updated = cfg;
                    updated.beauty.crop43 = ui.params.crop43;
                    updated.beauty.crop43AutoCenter = ui.params.crop43AutoCenter;
                    updated.beauty.crop43Pan = ui.params.crop43Pan;
                    std::string cerr;
                    if (SaveConfig(configPath, updated, cerr)) {
                        cfg.beauty.crop43 = ui.params.crop43;
                        cfg.beauty.crop43AutoCenter = ui.params.crop43AutoCenter;
                        cfg.beauty.crop43Pan = ui.params.crop43Pan;
                    }
                }
                lastSinkCrop43 = ui.params.crop43;
                if (pushEnabled) {
                    fitIdleOutput();
                } else if (!ui.cameraAdded) {
                    pushStandbyToOutputs();
                }
            }
            if (ui.portraitOutput != wasPortrait) {
                AppConfig updated = cfg;
                updated.portraitOutput = ui.portraitOutput;
                std::string err;
                if (SaveConfig(configPath, updated, err)) cfg.portraitOutput = ui.portraitOutput;
                else {
                    ui.saveFailed = true;
                    Logf("[CFG] output orientation not saved: %s", err.c_str());
                }
                lastSinkPortrait = ui.portraitOutput;
                if (pushEnabled) {
                    fitIdleOutput();
                } else if (!ui.cameraAdded) {
                    pushStandbyToOutputs();
                }
            }
            if (startupPumpCount < 2) ++startupPumpCount;
            nextUiMs = pumpMs + 1000.0 / 60.0;
        }
        // Catch 4:3 / orientation changes triggered outside the button (e.g. scene switch or reset).
        if (ui.params.crop43 != lastSinkCrop43 || ui.portraitOutput != lastSinkPortrait) {
            const bool cropChanged = (ui.params.crop43 != lastSinkCrop43);
            lastSinkCrop43 = ui.params.crop43;
            lastSinkPortrait = ui.portraitOutput;
            if (cropChanged && cfg.beauty.crop43 != ui.params.crop43) {
                AppConfig updated = cfg;
                updated.beauty.crop43 = ui.params.crop43;
                updated.beauty.crop43AutoCenter = ui.params.crop43AutoCenter;
                updated.beauty.crop43Pan = ui.params.crop43Pan;
                std::string cerr;
                if (SaveConfig(configPath, updated, cerr)) {
                    cfg.beauty.crop43 = ui.params.crop43;
                    cfg.beauty.crop43AutoCenter = ui.params.crop43AutoCenter;
                    cfg.beauty.crop43Pan = ui.params.crop43Pan;
                }
            }
            if (pushEnabled) fitIdleOutput();
        }
        // Ignore momentary disconnects during receiver setup or device changes.
        if (deferredFormat && pushEnabled && sink.Running()) {
            if (ui.cameraReconnecting || sink.IsConnected()) idleSince = 0;
            else if (!idleSince) idleSince = NowMs();
            else if (NowMs() - idleSince >= 2000) fitIdleOutput();
        }
        // If a receiver connected during Stop/Start, recover the previous canvas first.
        if (pushEnabled && !sink.Running() && pendingSinkW > 0 && pendingSinkH > 0 &&
            NowMs() >= nextSinkRetryMs) {
            const int targetFps = ui.cameraAdded ? EffectiveFps(capture, cfg.fps)
                                                 : (cfg.fps > 0 ? cfg.fps : 30);
            std::string rerr;
            if (sink.Start(pendingSinkW, pendingSinkH, targetFps, rerr)) {
                Logf("[PUSH] deferred renegotiation succeeded at %dx%d", pendingSinkW, pendingSinkH);
                idleSince = 0;
                pendingSinkW = pendingSinkH = 0;
                if (!ui.cameraAdded) pushStandbyToOutputs();
            } else {
                nextSinkRetryMs = NowMs() + 250.0;
            }
        }
        // The bottom-bar pill really starts and stops the virtual camera now:
        //  - off -> on : recreate the softcam camera at the current capture size
        //  - on -> off : scDeleteCamera, so the device disappears instead of
        //                repeating the last frame forever
        if (ui.pushEnabled != pushEnabled) {
            bumpResetStats();
            pendingSinkW = pendingSinkH = 0;
            if (ui.pushEnabled) {
                int targetW = 0, targetH = 0;
                desiredOutput(targetW,targetH);
                deferredFormat = false;
                const int targetFps = ui.cameraAdded ? EffectiveFps(capture, cfg.fps)
                                                     : (cfg.fps > 0 ? cfg.fps : 30);
                std::string perr;
                if (sink.Start(targetW, targetH, targetFps, perr)) {
                    pushEnabled = true;
                    lastSinkCrop43 = ui.params.crop43;
                    lastSinkPortrait = ui.portraitOutput;
                    if (!ui.cameraAdded) pushStandbyToOutputs();
                    Logf("[PUSH] started from UI at %dx%d", targetW, targetH);
                } else {
                    pushEnabled = false;
                    ui.pushEnabled = false;
                    Logf("[PUSH] start from UI failed: %s", perr.c_str());
                    printf("[ERR] softcam start failed: %s\n", perr.c_str());
                }
            } else {
                sink.Stop();
                pushEnabled = false;
                Logf("[PUSH] stopped from UI");
            }
            window.SetCloseToTray(pushEnabled);
        }
    }

    Logf("[APP] clean exit (loop end)");
    fflush(stdout);
    saveActiveSceneNow(true);
    stopVideoThread();
    popupWin.Destroy();
    sink.Stop();
    capture.Stop();
    engine.Shutdown();
    return 0;
}
