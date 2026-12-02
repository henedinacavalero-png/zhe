// ------------------------------------------------------------------
// preview_window.cc
// ------------------------------------------------------------------
#include "ui/preview_window.h"

#include <d3dcompiler.h>
#include <dxgi.h>
#include <wincodec.h>
#include <wrl/client.h>

#include <algorithm>
#include <cctype>
#include <cfloat>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <initializer_list>

#include "config.h"
#include "imgui.h"
#include "ui/jelly_widgets.h"
#include "log.h"
#include "imgui_impl_dx11.h"
#include "imgui_impl_win32.h"

extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND hWnd, UINT msg,
                                                             WPARAM wParam, LPARAM lParam);

namespace {

// Lipstick shades, index order must match LipstickColor() in beauty_engine.cc.
const char* const kLipNames[4] = {"豆沙", "珊瑚", "橘粉", "正红"};

constexpr UINT kTrayMessage = WM_APP + 1;
constexpr UINT kTrayIconId = 1;
constexpr int kCmdShow = 40001;
constexpr int kCmdExit = 40002;

LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    if (ImGui_ImplWin32_WndProcHandler(hwnd, msg, wParam, lParam)) return true;

    PreviewWindow* self = reinterpret_cast<PreviewWindow*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));

    switch (msg) {
        case kTrayMessage:
            if (self) self->OnTrayMessage(lParam);
            return 0;
        case PreviewWindow::kWakeMessage:
            if (self) self->ShowFromTray();
            return 0;
        case WM_COMMAND:
            if (self) self->OnCommand(wParam);
            return 0;
        case WM_SIZE:
            if (self) self->OnWindowResize();
            return 0;
        case WM_SYSCOMMAND:
            if ((wParam & 0xfff0) == SC_KEYMENU) return 0;
            break;
        case WM_CLOSE:
            if (self && self->OnCloseRequested()) return 0;
            DestroyWindow(hwnd);
            return 0;
        case WM_DESTROY:
            PostQuitMessage(0);
            return 0;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

bool DecodePngWicRgba(const std::string& utf8Path, std::vector<uint8_t>& outRgba,
                      int& outW, int& outH) {
    outRgba.clear();
    outW = 0;
    outH = 0;
    if (utf8Path.empty()) return false;

    const int wlen = MultiByteToWideChar(CP_UTF8, 0, utf8Path.c_str(), -1, nullptr, 0);
    if (wlen <= 1) return false;
    std::wstring wpath((size_t)wlen, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, utf8Path.c_str(), -1, &wpath[0], wlen);
    wpath.pop_back();

    using Microsoft::WRL::ComPtr;
    ComPtr<IWICImagingFactory> factory;
    HRESULT hr = CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                                  IID_PPV_ARGS(&factory));
    if (FAILED(hr) || !factory) return false;

    ComPtr<IWICBitmapDecoder> decoder;
    hr = factory->CreateDecoderFromFilename(wpath.c_str(), nullptr, GENERIC_READ,
                                            WICDecodeMetadataCacheOnLoad, &decoder);
    if (FAILED(hr) || !decoder) return false;

    ComPtr<IWICBitmapFrameDecode> frame;
    hr = decoder->GetFrame(0, &frame);
    if (FAILED(hr) || !frame) return false;

    UINT fw = 0, fh = 0;
    if (FAILED(frame->GetSize(&fw, &fh)) || fw == 0 || fh == 0) return false;

    ComPtr<IWICBitmapSource> src = frame;
    UINT dstW = fw, dstH = fh;
    constexpr UINT kMaxThumbDim = 160;
    if (fw > kMaxThumbDim || fh > kMaxThumbDim) {
        if (fw >= fh) {
            dstW = kMaxThumbDim;
            dstH = (std::max)(1u, (UINT)((uint64_t)fh * kMaxThumbDim / fw));
        } else {
            dstH = kMaxThumbDim;
            dstW = (std::max)(1u, (UINT)((uint64_t)fw * kMaxThumbDim / fh));
        }
        ComPtr<IWICBitmapScaler> scaler;
        if (SUCCEEDED(factory->CreateBitmapScaler(&scaler)) && scaler &&
            SUCCEEDED(scaler->Initialize(src.Get(), dstW, dstH, WICBitmapInterpolationModeFant))) {
            src = scaler;
        } else {
            dstW = fw;
            dstH = fh;
        }
    }

    ComPtr<IWICFormatConverter> conv;
    hr = factory->CreateFormatConverter(&conv);
    if (FAILED(hr) || !conv) return false;
    hr = conv->Initialize(src.Get(), GUID_WICPixelFormat32bppRGBA, WICBitmapDitherTypeNone,
                          nullptr, 0.0f, WICBitmapPaletteTypeCustom);
    if (FAILED(hr)) return false;

    const UINT stride = dstW * 4;
    outRgba.resize((size_t)stride * dstH);
    hr = conv->CopyPixels(nullptr, stride, (UINT)outRgba.size(), outRgba.data());
    if (FAILED(hr)) {
        outRgba.clear();
        return false;
    }
    outW = (int)dstW;
    outH = (int)dstH;
    return true;
}

bool IsVirtualCameraName(const std::string& name) {
    std::string lo;
    lo.reserve(name.size());
    for (unsigned char c : name) lo.push_back((char)std::tolower(c));
    static const char* const kTokens[] = {
        "virtual", "obs", "splitcam", "manycam", "snap camera", "epoccam",
        "iriun", "droidcam", "xsplit", "vcam", "youcam", "softcam",
        "ndi", "prism", "e2esoft", "ivcam", "camo", "mmhmm",
    };
    for (const char* tok : kTokens) {
        if (lo.find(tok) != std::string::npos) return true;
    }
    if (name.find("虚拟") != std::string::npos) return true;
    return false;
}

const char* StickerAnchorHintZh(const std::string& name) {
    if (name.find("墨镜") != std::string::npos || name.find("眼镜") != std::string::npos ||
        name.find("眼角") != std::string::npos) {
        return "眼部自动贴合";
    }
    if (name.find("腮红") != std::string::npos || name.find("脸颊") != std::string::npos) {
        return "脸颊自动贴合";
    }
    return "头顶自动贴合";
}

}  // namespace

bool PreviewWindow::Create(const wchar_t* title, int width, int height, bool startHidden) {
    WNDCLASSEXW wc = {};
    wc.cbSize = sizeof(wc);
    wc.style = CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc = WndProc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
    wc.lpszClassName = L"BeautyVcamPreview";
    RegisterClassExW(&wc);

    // width/height are logical DIPs: with PerMonitorV2 the process works in
    // physical pixels, so a 1180x790 request on a 150% display has to become
    // 1770x1185 or the window shows up a third of the intended size.
    const UINT sysDpi = GetDpiForSystem();
    const float dipScale = (sysDpi > 0 ? (float)sysDpi : 96.0f) / 96.0f;
    const int physW = (int)(width * dipScale + 0.5f);
    const int physH = (int)(height * dipScale + 0.5f);
    RECT rc = {0, 0, physW, physH};
    AdjustWindowRect(&rc, WS_OVERLAPPEDWINDOW, FALSE);

    hwnd_ = CreateWindowExW(0, wc.lpszClassName, title, WS_OVERLAPPEDWINDOW,
                            CW_USEDEFAULT, CW_USEDEFAULT, rc.right - rc.left,
                            rc.bottom - rc.top, nullptr, nullptr, wc.hInstance, nullptr);
    if (!hwnd_) return false;

    SetWindowLongPtrW(hwnd_, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(this));

    // A 1280x800 desktop at 150% scaling reports a much smaller work area than
    // the requested 1180x790; without this the bottom control bar ends up
    // underneath the taskbar. GetWindowRect and SPI_GETWORKAREA go through the
    // same DPI virtualisation, so the comparison is consistent.
    RECT wa = {};
    if (SystemParametersInfoW(SPI_GETWORKAREA, 0, &wa, 0)) {
        RECT wr = {};
        GetWindowRect(hwnd_, &wr);
        const int ww = wr.right - wr.left;
        const int wh = wr.bottom - wr.top;
        const int availW = static_cast<int>(wa.right - wa.left) - 16;
        const int availH = static_cast<int>(wa.bottom - wa.top) - 16;
        const int fitW = ww < availW ? ww : availW;
        const int fitH = wh < availH ? wh : availH;
        Logf("[UI] work=%d,%d..%d,%d window=%dx%d -> fit %dx%d", (int)wa.left, (int)wa.top,
             (int)wa.right, (int)wa.bottom, ww, wh, fitW, fitH);
        if (fitW != ww || fitH != wh) {
            SetWindowPos(hwnd_, nullptr, wa.left + ((wa.right - wa.left) - fitW) / 2, wa.top + 8,
                         fitW, fitH, SWP_NOZORDER);
            printf("[UI] window clamped to work area: %dx%d\n", fitW, fitH);
            fflush(stdout);
        }
    }

    RECT initialClient = {};
    GetClientRect(hwnd_, &initialClient);
    const int startW = initialClient.right - initialClient.left;
    const int startH = initialClient.bottom - initialClient.top;
    if (!CreateDeviceAndSwapChain(startW > 0 ? startW : width, startH > 0 ? startH : height))
        return false;

    RECT client = {};
    GetClientRect(hwnd_, &client);
    clientWidth_ = client.right - client.left;
    clientHeight_ = client.bottom - client.top;

    if (startHidden) {
        ShowWindow(hwnd_, SW_HIDE);
    } else {
        ShowWindow(hwnd_, SW_SHOW);
        UpdateWindow(hwnd_);
    }

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
    // No imgui.ini: the preview and the control panel are docked at fixed
    // positions every frame, so a layout saved by a previous (differently
    // sized) run could only ever place them somewhere useless.
    io.IniFilename = nullptr;
    ImGui::StyleColorsDark();
    // Per-monitor DPI: fonts and paddings scale with the monitor so 125% / 150%
    // displays stay crisp instead of being bitmap-stretched.
    const UINT dpi = GetDpiForWindow(hwnd_);
    theme_.s = (dpi > 0 ? (float)dpi : 96.0f) / 96.0f;
    if (theme_.s < 1.0f) theme_.s = 1.0f;

    LoadFonts(theme_.s);
    io.FontDefault = fontBody_;
    ApplyJellyStyle(theme_, fontBody_, fontSmall_, fontTitle_);
    {
        ImGuiStyle& st = ImGui::GetStyle();
        st.ScrollbarSize = 6.0f * theme_.s;
        st.ScrollbarRounding = 4.0f * theme_.s;
        st.Colors[ImGuiCol_ScrollbarBg] = ImVec4(0.0f, 0.0f, 0.0f, 0.0f);
        st.Colors[ImGuiCol_ScrollbarGrab] = ImVec4(0.75f, 0.78f, 0.84f, 0.78f);
        st.Colors[ImGuiCol_ScrollbarGrabHovered] = ImVec4(0.56f, 0.61f, 0.69f, 0.92f);
        st.Colors[ImGuiCol_ScrollbarGrabActive] = ImVec4(0.42f, 0.47f, 0.55f, 1.0f);
    }
    printf("[UI] dpi=%u scale=%.2f\n", dpi, theme_.s);
    fflush(stdout);
    ImGui_ImplWin32_Init(hwnd_);
    ImGui_ImplDX11_Init(device_, context_);
    imguiReady_ = true;

    AddTrayIcon();
    return true;
}

void PreviewWindow::AddTrayIcon() {
    if (trayAdded_ || !hwnd_) return;

    icon_ = LoadIconW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(32512));
    if (!icon_) icon_ = LoadIconW(nullptr, MAKEINTRESOURCEW(32512));

    NOTIFYICONDATAW nid = {};
    nid.cbSize = sizeof(nid);
    nid.hWnd = hwnd_;
    nid.uID = kTrayIconId;
    nid.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP;
    nid.uCallbackMessage = kTrayMessage;
    nid.hIcon = icon_;
    wcscpy_s(nid.szTip, L"清颜相机");
    trayAdded_ = Shell_NotifyIconW(NIM_ADD, &nid) != FALSE;
}

void PreviewWindow::RemoveTrayIcon() {
    if (!trayAdded_ || !hwnd_) return;
    NOTIFYICONDATAW nid = {};
    nid.cbSize = sizeof(nid);
    nid.hWnd = hwnd_;
    nid.uID = kTrayIconId;
    Shell_NotifyIconW(NIM_DELETE, &nid);
    trayAdded_ = false;
}

void PreviewWindow::ShowFromTray() {
    if (!hwnd_) return;
    if (IsIconic(hwnd_)) ShowWindow(hwnd_, SW_RESTORE);
    ShowWindow(hwnd_, SW_SHOW);
    SetForegroundWindow(hwnd_);
}

bool PreviewWindow::OnCloseRequested() {
    // While streaming, clicking the title-bar X hides to the system tray so a
    // teacher cannot accidentally cut off the classroom camera mid-lesson.
    // Right-click tray -> 退出 (or pausing push first) exits the process.
    if (!closeToTray_ || !trayAdded_ || !hwnd_) return false;
    ShowWindow(hwnd_, SW_HIDE);
    if (!trayBalloonShown_) {
        trayBalloonShown_ = true;
        NOTIFYICONDATAW nid = {};
        nid.cbSize = sizeof(nid);
        nid.hWnd = hwnd_;
        nid.uID = kTrayIconId;
        nid.uFlags = NIF_INFO;
        nid.dwInfoFlags = NIIF_INFO | NIIF_NOSOUND;
        wcscpy_s(nid.szInfoTitle, L"清颜相机仍在后台推流");
        wcscpy_s(nid.szInfo, L"虚拟摄像头继续工作。点击托盘图标可恢复界面，右键可退出。");
        Shell_NotifyIconW(NIM_MODIFY, &nid);
    }
    return true;
}

bool PreviewWindow::IsVisibleAndRestored() const {
    return hwnd_ && IsWindowVisible(hwnd_) && !IsIconic(hwnd_);
}

bool PreviewWindow::IsForeground() const {
    return hwnd_ && GetForegroundWindow() == hwnd_;
}

void PreviewWindow::OnTrayMessage(LPARAM lParam) {
    if (lParam == WM_LBUTTONUP || lParam == WM_LBUTTONDBLCLK) {
        ShowFromTray();
    } else if (lParam == WM_RBUTTONUP) {
        HMENU menu = CreatePopupMenu();
        AppendMenuW(menu, MF_STRING, kCmdShow, L"显示主界面");
        AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(menu, MF_STRING, kCmdExit, L"退出");
        POINT pt;
        GetCursorPos(&pt);
        SetForegroundWindow(hwnd_);
        TrackPopupMenu(menu, TPM_RIGHTBUTTON, pt.x, pt.y, 0, hwnd_, nullptr);
        DestroyMenu(menu);
    }
}

void PreviewWindow::OnCommand(WPARAM wParam) {
    switch (LOWORD(wParam)) {
        case kCmdShow:
            ShowFromTray();
            break;
        case kCmdExit:
            if (hwnd_) DestroyWindow(hwnd_);
            break;
        default:
            break;
    }
}

void PreviewWindow::LoadFonts(float scale) {
    ImGuiIO& io = ImGui::GetIO();
    ImFontConfig cfg;
    // 1x oversampling: CJK at 24 px fits a 4096^2 atlas; 2x pushed it to 8192^2
    // (~270 MB of texture memory), which is what made the desktop stutter.
    cfg.OversampleH = 1;
    cfg.OversampleV = 1;
    // Full CJK coverage + UI symbols (circled numbers ①②③, arrows ↔, degree °, check ✓)
    // that are outside ImGui's default ChineseFull table and would otherwise render as "?".
    ImFontGlyphRangesBuilder builder;
    builder.AddRanges(io.Fonts->GetGlyphRangesChineseFull());
    builder.AddText("①②③④⑤⑥⑦⑧⑨⑩↔→←↑↓°·×…—～「」『』【】✓✔");
    ImVector<ImWchar> built;
    builder.BuildRanges(&built);
    static_assert(sizeof(ImWchar) == sizeof(uint16_t), "ImWchar expected 16-bit");
    glyphRanges_.assign(built.begin(), built.end());
    const ImWchar* ranges = reinterpret_cast<const ImWchar*>(glyphRanges_.data());

    const char* candidates[] = {
        "C:\\Windows\\Fonts\\msyh.ttc",
        "C:\\Windows\\Fonts\\msyhbd.ttc",
        "C:\\Windows\\Fonts\\simhei.ttf",
        "C:\\Windows\\Fonts\\simsun.ttc",
    };
    for (const char* path : candidates) {
        fontBody_ = io.Fonts->AddFontFromFileTTF(path, 16.0f * scale, &cfg, ranges);
        if (!fontBody_) continue;
        // One atlas only: each ChineseFull atlas is ~50-70 MB of texture, and
        // three of them at 150% was enough to make the whole desktop stutter.
        fontSmall_ = fontBody_;
        fontTitle_ = fontBody_;
        return;
    }
    fontBody_ = io.Fonts->AddFontDefault();
    fontSmall_ = fontBody_;
    fontTitle_ = fontBody_;
    printf("[UI] WARNING: no Chinese font found, falling back to default\n");
    fflush(stdout);
}

bool PreviewWindow::CreateDeviceAndSwapChain(int width, int height) {
    DXGI_SWAP_CHAIN_DESC sd = {};
    sd.BufferCount = 2;
    sd.BufferDesc.Width = width;
    sd.BufferDesc.Height = height;
    sd.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    sd.BufferDesc.RefreshRate.Numerator = 60;
    sd.BufferDesc.RefreshRate.Denominator = 1;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.OutputWindow = hwnd_;
    sd.SampleDesc.Count = 1;
    sd.Windowed = TRUE;
    sd.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;

    UINT flags = 0;
    D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_0};
    D3D_FEATURE_LEVEL obtained = D3D_FEATURE_LEVEL_10_0;

    HRESULT hr = D3D11CreateDeviceAndSwapChain(
        nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, flags, levels, 2,
        D3D11_SDK_VERSION, &sd, &swapChain_, &device_, &obtained, &context_);
    if (FAILED(hr)) {
        printf("[UI] D3D11CreateDeviceAndSwapChain failed: 0x%08lX\n", (unsigned long)hr);
        return false;
    }

    CreateRenderTarget();
    return true;
}

void PreviewWindow::CreateRenderTarget() {
    ID3D11Texture2D* backBuffer = nullptr;
    if (FAILED(swapChain_->GetBuffer(0, IID_PPV_ARGS(&backBuffer))) || !backBuffer) return;
    device_->CreateRenderTargetView(backBuffer, nullptr, &renderTarget_);
    backBuffer->Release();
}

void PreviewWindow::ReleaseRenderTarget() {
    if (renderTarget_) {
        renderTarget_->Release();
        renderTarget_ = nullptr;
    }
}

void PreviewWindow::HandleResize() {
    if (!swapChain_) return;
    RECT client = {};
    GetClientRect(hwnd_, &client);
    const int w = client.right - client.left;
    const int h = client.bottom - client.top;
    if (w <= 0 || h <= 0) return;

    ReleaseRenderTarget();
    if (FAILED(swapChain_->ResizeBuffers(0, w, h, DXGI_FORMAT_UNKNOWN, 0))) return;
    CreateRenderTarget();
    clientWidth_ = w;
    clientHeight_ = h;
}

bool PreviewWindow::EnsureTexture(int width, int height) {
    if (frameTexture_ && texWidth_ == width && texHeight_ == height) return true;

    if (frameSrv_) {
        frameSrv_->Release();
        frameSrv_ = nullptr;
    }
    if (frameTexture_) {
        frameTexture_->Release();
        frameTexture_ = nullptr;
    }

    D3D11_TEXTURE2D_DESC desc = {};
    desc.Width = width;
    desc.Height = height;
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_DYNAMIC;
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    desc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;

    if (FAILED(device_->CreateTexture2D(&desc, nullptr, &frameTexture_)) || !frameTexture_) return false;

    D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc = {};
    srvDesc.Format = desc.Format;
    srvDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    srvDesc.Texture2D.MipLevels = 1;
    if (FAILED(device_->CreateShaderResourceView(frameTexture_, &srvDesc, &frameSrv_)) || !frameSrv_)
        return false;

    texWidth_ = width;
    texHeight_ = height;
    return true;
}

void PreviewWindow::UpdateTexture(const uint8_t* rgba, int width, int height) {
    if (!rgba || width <= 0 || height <= 0) return;
    if (!EnsureTexture(width, height)) return;

    D3D11_MAPPED_SUBRESOURCE mapped = {};
    if (FAILED(context_->Map(frameTexture_, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) return;

    const int rowBytes = width * 4;
    const uint8_t* src = rgba;
    // Diagnostic switch: BEAUTY_PREVIEW_SWAP=1 flips R and B while uploading.
    // The preview and the BMP snapshot read the same buffer but disagree about
    // channel order, so one of them must be wrong; this proves which.
    const bool swapRB = getenv("BEAUTY_PREVIEW_SWAP") != nullptr;
    for (int y = 0; y < height; ++y) {
        uint8_t* dst = static_cast<uint8_t*>(mapped.pData) + (size_t)y * mapped.RowPitch;
        const uint8_t* s = src + (size_t)y * rowBytes;
        if (!swapRB) {
            memcpy(dst, s, (size_t)rowBytes);
        } else {
            for (int x = 0; x < width; ++x) {
                dst[x * 4 + 0] = s[x * 4 + 2];
                dst[x * 4 + 1] = s[x * 4 + 1];
                dst[x * 4 + 2] = s[x * 4 + 0];
                dst[x * 4 + 3] = s[x * 4 + 3];
            }
        }
    }
    // Diagnostic (BEAUTY_PREVIEW_PROBE=1): compare the source bytes with what
    // actually landed in the D3D11 texture, at two positions. Equal triplets
    // prove the upload is channel-transparent whatever the scene colour is.
    static bool probeDone = false;
    if (!probeDone && getenv("BEAUTY_PREVIEW_PROBE")) {
        probeDone = true;
        const uint8_t* dst0 = static_cast<uint8_t*>(mapped.pData);
        const int my = height / 2, mx = width / 2;
        const uint8_t* dstc = dst0 + (size_t)my * mapped.RowPitch + (size_t)mx * 4;
        const uint8_t* srcc = rgba + (size_t)my * rowBytes + (size_t)mx * 4;
        printf("[preview] UpdateTexture %dx%d fmt=R8G8B8A8\n", width, height);
        printf("[preview]  (0,0)   src %u %u %u %u -> gpu %u %u %u %u\n", rgba[0], rgba[1],
               rgba[2], rgba[3], dst0[0], dst0[1], dst0[2], dst0[3]);
        printf("[preview]  centre  src %u %u %u %u -> gpu %u %u %u %u\n", srcc[0], srcc[1],
               srcc[2], srcc[3], dstc[0], dstc[1], dstc[2], dstc[3]);
    }
    context_->Unmap(frameTexture_, 0);
}

bool PreviewWindow::EnsureRawTexture(int width, int height) {
    if (rawTexture_ && rawTexWidth_ == width && rawTexHeight_ == height) return true;
    if (rawSrv_) { rawSrv_->Release(); rawSrv_ = nullptr; }
    if (rawTexture_) { rawTexture_->Release(); rawTexture_ = nullptr; }
    D3D11_TEXTURE2D_DESC desc = {};
    desc.Width = width;
    desc.Height = height;
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_DYNAMIC;
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    desc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    if (FAILED(device_->CreateTexture2D(&desc, nullptr, &rawTexture_)) || !rawTexture_) return false;
    D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc = {};
    srvDesc.Format = desc.Format;
    srvDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    srvDesc.Texture2D.MipLevels = 1;
    if (FAILED(device_->CreateShaderResourceView(rawTexture_, &srvDesc, &rawSrv_)) || !rawSrv_)
        return false;
    rawTexWidth_ = width;
    rawTexHeight_ = height;
    return true;
}

void PreviewWindow::UpdateRawTexture(const uint8_t* rgba, int width, int height) {
    if (!rgba || width <= 0 || height <= 0) return;
    if (!EnsureRawTexture(width, height)) return;
    D3D11_MAPPED_SUBRESOURCE mapped = {};
    if (FAILED(context_->Map(rawTexture_, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) return;
    const int rowBytes = width * 4;
    for (int y = 0; y < height; ++y) {
        memcpy(static_cast<uint8_t*>(mapped.pData) + (size_t)y * mapped.RowPitch,
               rgba + (size_t)y * rowBytes, (size_t)rowBytes);
    }
    context_->Unmap(rawTexture_, 0);
}

const PreviewWindow::StickerThumb* PreviewWindow::GetOrLoadStickerThumb(
    const std::string& utf8Path) {
    if (utf8Path.empty() || !device_) return nullptr;
    auto it = stickerThumbs_.find(utf8Path);
    if (it != stickerThumbs_.end()) {
        return it->second.srv ? &it->second : nullptr;
    }

    StickerThumb th;
    th.tried = true;
    std::vector<uint8_t> rgba;
    int w = 0, h = 0;
    if (DecodePngWicRgba(utf8Path, rgba, w, h) && w > 0 && h > 0) {
        D3D11_TEXTURE2D_DESC desc = {};
        desc.Width = (UINT)w;
        desc.Height = (UINT)h;
        desc.MipLevels = 1;
        desc.ArraySize = 1;
        desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        desc.SampleDesc.Count = 1;
        desc.Usage = D3D11_USAGE_IMMUTABLE;
        desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;

        D3D11_SUBRESOURCE_DATA init = {};
        init.pSysMem = rgba.data();
        init.SysMemPitch = (UINT)(w * 4);

        ID3D11Texture2D* tex = nullptr;
        if (SUCCEEDED(device_->CreateTexture2D(&desc, &init, &tex)) && tex) {
            D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc = {};
            srvDesc.Format = desc.Format;
            srvDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
            srvDesc.Texture2D.MipLevels = 1;
            ID3D11ShaderResourceView* srv = nullptr;
            if (SUCCEEDED(device_->CreateShaderResourceView(tex, &srvDesc, &srv)) && srv) {
                th.tex = tex;
                th.srv = srv;
                th.w = w;
                th.h = h;
            } else {
                tex->Release();
            }
        }
    }
    auto res = stickerThumbs_.emplace(utf8Path, th);
    return res.first->second.srv ? &res.first->second : nullptr;
}

void PreviewWindow::ReleaseStickerThumbs() {
    for (auto& kv : stickerThumbs_) {
        if (kv.second.srv) kv.second.srv->Release();
        if (kv.second.tex) kv.second.tex->Release();
    }
    stickerThumbs_.clear();
}

bool PreviewWindow::Pump(UiState& ui, const uint8_t* rgba, int imgWidth, int imgHeight,
                         const uint8_t* rawRgba) {
    if (closed_) return false;

    if (resizePending_) {
        resizePending_ = false;
        HandleResize();
    }

    // Upload only when a new video frame actually arrived. The UI runs at up to
    // 60 Hz while the camera delivers 30 fps, and every redundant upload copies
    // 8 MB into a dynamic D3D11 texture - bandwidth that showed up as dropped
    // frames and freezes once a consumer app also competed for the GPU.
    if (rgba && imgWidth > 0 && ui.frameStamp != lastFrameStamp_) {
        UpdateTexture(rgba, imgWidth, imgHeight);
        if (ui.splitCompare && rawRgba) UpdateRawTexture(rawRgba, imgWidth, imgHeight);
        lastFrameStamp_ = ui.frameStamp;
    }

    ImGui_ImplDX11_NewFrame();
    ImGui_ImplWin32_NewFrame();
    ImGui::NewFrame();
// ---- 5-zone minimal layout ----------------------------------------
    // White chrome (#FFF) around a grey canvas (#E5E7EB). Everything is drawn
    // with the draw list; interaction comes from invisible buttons so the look
    // is not constrained by stock ImGui widget geometry.
    // imgui.h keeps ImMax/ImClamp in imgui_internal.h; these local twins keep
    // this file free of internal headers.
    auto bwmin = [](float a, float b) { return a < b ? a : b; };
    auto bwmax = [](float a, float b) { return a > b ? a : b; };
    auto bwclamp = [](float v, float lo, float hi) { return v < lo ? lo : (v > hi ? hi : v); };
    const float S = theme_.s;
    const float topH = 48.0f * S;
    const float botH = 54.0f * S;
    const float leftW = 220.0f * S;
    const float railW = 60.0f * S;
    const float drawerW = 304.0f * S;
    const bool drawerOpen = (ui.drawer != 0);
    // Use ImGui's own viewport size: clientWidth_/clientHeight_ are only updated
    // on WM_SIZE, so after a programmatic restore they can lag and push the rail
    // and the bottom bar outside the drawable area.
    const float cw = ImGui::GetIO().DisplaySize.x;
    const float ch = ImGui::GetIO().DisplaySize.y;

    if (getenv("UI_DEBUG_LAYOUT")) {
        static int once = 0;
        if (once++ < 3)
            Logf("[LAYOUT] display=%.0fx%.0f client=%dx%d S=%.2f canvasX1=%.0f", cw, ch,
                 clientWidth_, clientHeight_, S, cw - railW);
    }

    ImDrawList* bg = ImGui::GetBackgroundDrawList();
    const ImU32 colWhite = JellyU32(theme_.white);
    const ImU32 colCanvas = JellyU32(theme_.canvas);
    const ImU32 colLine = JellyU32(theme_.line);
    const ImU32 colInk = JellyU32(theme_.ink);
    const ImU32 colInkDim = JellyU32(theme_.inkDim);
    const ImU32 colAccent = JellyU32(theme_.accent);
    const ImU32 colAccentHover = JellyU32(theme_.accentHover);
    const ImU32 colSelBg = JellyU32(theme_.selBg);
    const ImU32 colSelBorder = JellyU32(theme_.selBorder);

    const float canvasX0 = leftW;
    const float canvasX1 = cw - railW - (drawerOpen ? drawerW : 0.0f);
    const float canvasY0 = topH;
    const float canvasY1 = ch - botH;

    // canvas
    bg->AddRectFilled(ImVec2(canvasX0, canvasY0), ImVec2(canvasX1, canvasY1), colCanvas);
    // chrome panels
    bg->AddRectFilled(ImVec2(0, 0), ImVec2(cw, topH), colWhite);
    bg->AddRectFilled(ImVec2(0, canvasY1), ImVec2(cw, ch), colWhite);
    bg->AddRectFilled(ImVec2(0, topH), ImVec2(leftW, canvasY1), colWhite);
    bg->AddRectFilled(ImVec2(cw - railW, topH), ImVec2(cw, canvasY1), colWhite);
    if (drawerOpen) {
        bg->AddRectFilled(ImVec2(canvasX1, topH), ImVec2(canvasX1 + drawerW, canvasY1), colWhite);
        bg->AddLine(ImVec2(canvasX1, topH), ImVec2(canvasX1, canvasY1), colLine, 1.0f);
    }
    // separators
    bg->AddLine(ImVec2(0, topH), ImVec2(cw, topH), colLine, 1.0f);
    bg->AddLine(ImVec2(0, canvasY1), ImVec2(cw, canvasY1), colLine, 1.0f);
    bg->AddLine(ImVec2(leftW, topH), ImVec2(leftW, canvasY1), colLine, 1.0f);
    bg->AddLine(ImVec2(cw - railW, topH), ImVec2(cw - railW, canvasY1), colLine, 1.0f);

    // Root window: no chrome, hosts every invisible button.
    ImGui::SetNextWindowPos(ImVec2(0, 0));
    ImGui::SetNextWindowSize(ImVec2(cw, ch));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
    ImGui::Begin("##root", nullptr,
                 ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize |
                     ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoScrollbar |
                     ImGuiWindowFlags_NoScrollWithMouse | ImGuiWindowFlags_NoBackground |
                     ImGuiWindowFlags_NoBringToFrontOnFocus);
    ImDrawList* dl = ImGui::GetWindowDrawList();

    // ---- precision text & crisp vector icon helpers --------------------
    static bool showCamPicker = false;
    bool camPickerOpenedThisFrame = false;
    bool hotkeysOpenedThisFrame = false;

    auto probe = [&](const char* id, ImVec2 mn, ImVec2 mx) {
        ImGui::SetCursorScreenPos(mn);
        ImGui::InvisibleButton(id, ImVec2(bwmax(1.0f, mx.x - mn.x), bwmax(1.0f, mx.y - mn.y)));
        return std::make_pair(ImGui::IsItemHovered(), ImGui::IsItemClicked());
    };
    auto measureSize = [&](ImFont* f, float sz, const char* s) -> ImVec2 {
        ImFont* uf = f ? f : fontBody_;
        return uf ? uf->CalcTextSizeA(sz, 10000.0f, 0.0f, s) : ImVec2(0.0f, sz);
    };
    auto drawCentered = [&](ImDrawList* d, ImFont* f, float sz, ImVec2 mn, ImVec2 mx, ImU32 col,
                            const char* s) {
        const ImVec2 ts = measureSize(f, sz, s);
        const float tx = mn.x + (mx.x - mn.x - ts.x) * 0.5f;
        const float ty = mn.y + (mx.y - mn.y - ts.y) * 0.5f;
        d->AddText(f ? f : fontBody_, sz, ImVec2(tx, ty), col, s);
    };
    auto drawLeftMid = [&](ImDrawList* d, ImFont* f, float sz, float x, ImVec2 mn, ImVec2 mx,
                           ImU32 col, const char* s) {
        const ImVec2 ts = measureSize(f, sz, s);
        const float ty = mn.y + (mx.y - mn.y - ts.y) * 0.5f;
        d->AddText(f ? f : fontBody_, sz, ImVec2(x, ty), col, s);
    };
    // Fake bold: the atlas has a single weight, so paint the glyphs twice with a
    // half-pixel offset instead of shipping another font.
    auto textBold = [&](ImVec2 p, ImU32 col, float size, const char* s) {
        dl->AddText(fontBody_, size, p, col, s);
        dl->AddText(fontBody_, size, ImVec2(p.x + 0.7f, p.y), col, s);
    };
    auto drawChevron = [&](ImDrawList* d, ImVec2 c, float r, ImU32 col, bool open) {
        ImVec2 pts[3];
        if (open) {
            pts[0] = ImVec2(c.x - r, c.y - r * 0.45f);
            pts[1] = ImVec2(c.x, c.y + r * 0.55f);
            pts[2] = ImVec2(c.x + r, c.y - r * 0.45f);
        } else {
            pts[0] = ImVec2(c.x - r * 0.45f, c.y - r);
            pts[1] = ImVec2(c.x + r * 0.55f, c.y);
            pts[2] = ImVec2(c.x - r * 0.45f, c.y + r);
        }
        d->AddPolyline(pts, 3, col, 0, 1.5f * S);
    };
    auto drawCross = [&](ImDrawList* d, ImVec2 c, float r, ImU32 col, float thick = 1.4f) {
        d->AddLine(ImVec2(c.x - r, c.y - r), ImVec2(c.x + r, c.y + r), col, thick * S);
        d->AddLine(ImVec2(c.x + r, c.y - r), ImVec2(c.x - r, c.y + r), col, thick * S);
    };
    // Crisp vector circular undo/reset icon (zero font-glyph dependency)
    auto drawResetIcon = [&](ImDrawList* d, ImVec2 c, float r, ImU32 col) {
        d->PathArcTo(c, r, -0.45f, 3.90f, 12);
        d->PathStroke(col, 0, 1.35f * S);
        // Tiny arrowhead at the counter-clockwise tip (~3.90 rad, upper-left)
        const ImVec2 tip(c.x + std::cos(3.90f) * r, c.y + std::sin(3.90f) * r);
        d->AddLine(tip, ImVec2(tip.x + r * 0.65f, tip.y - r * 0.08f), col, 1.35f * S);
        d->AddLine(tip, ImVec2(tip.x + r * 0.05f, tip.y + r * 0.62f), col, 1.35f * S);
    };
    auto drawPlus = [&](ImDrawList* d, ImVec2 c, float r, ImU32 col, float thick = 1.5f) {
        d->AddLine(ImVec2(c.x - r, c.y), ImVec2(c.x + r, c.y), col, thick * S);
        d->AddLine(ImVec2(c.x, c.y - r), ImVec2(c.x, c.y + r), col, thick * S);
    };
    auto drawPencil = [&](ImDrawList* d, ImVec2 c, float r, ImU32 col) {
        d->AddLine(ImVec2(c.x - r * 0.7f, c.y + r * 0.85f),
                   ImVec2(c.x + r * 0.85f, c.y - r * 0.7f), col, 1.5f * S);
        d->AddLine(ImVec2(c.x - r * 0.95f, c.y + r * 0.95f),
                   ImVec2(c.x - r * 0.25f, c.y + r * 0.95f), col, 1.2f * S);
        d->AddLine(ImVec2(c.x + r * 0.35f, c.y - r * 0.85f),
                   ImVec2(c.x + r * 0.95f, c.y - r * 0.25f), col, 1.1f * S);
    };
    auto drawExportIcon = [&](ImDrawList* d, ImVec2 c, float r, ImU32 col) {
        // Tray + upward arrow
        ImVec2 tray[4] = {
            ImVec2(c.x - r, c.y + r * 0.1f),
            ImVec2(c.x - r, c.y + r * 0.9f),
            ImVec2(c.x + r, c.y + r * 0.9f),
            ImVec2(c.x + r, c.y + r * 0.1f),
        };
        d->AddPolyline(tray, 4, col, 0, 1.25f * S);
        d->AddLine(ImVec2(c.x, c.y + r * 0.45f), ImVec2(c.x, c.y - r * 0.95f), col, 1.3f * S);
        ImVec2 tip[3] = {
            ImVec2(c.x - r * 0.55f, c.y - r * 0.4f),
            ImVec2(c.x, c.y - r * 0.95f),
            ImVec2(c.x + r * 0.55f, c.y - r * 0.4f),
        };
        d->AddPolyline(tip, 3, col, 0, 1.25f * S);
    };
    auto drawDupIcon = [&](ImDrawList* d, ImVec2 c, float r, ImU32 col) {
        d->AddRect(ImVec2(c.x - r * 0.9f, c.y - r * 0.45f),
                   ImVec2(c.x + r * 0.45f, c.y + r * 0.9f), col, 1.5f * S, 0, 1.2f * S);
        ImVec2 back[3] = {
            ImVec2(c.x - r * 0.35f, c.y - r * 0.9f),
            ImVec2(c.x + r * 0.9f, c.y - r * 0.9f),
            ImVec2(c.x + r * 0.9f, c.y + r * 0.35f),
        };
        d->AddPolyline(back, 3, col, 0, 1.2f * S);
    };
    auto drawCameraGlyph = [&](ImDrawList* d, ImVec2 c, float r, ImU32 col) {
        d->AddRect(ImVec2(c.x - r, c.y - r * 0.65f), ImVec2(c.x + r * 0.62f, c.y + r * 0.65f),
                   col, 2.0f * S, 0, 1.35f * S);
        d->AddTriangle(ImVec2(c.x + r * 0.62f, c.y - r * 0.25f),
                       ImVec2(c.x + r * 1.18f, c.y - r * 0.55f),
                       ImVec2(c.x + r * 1.18f, c.y + r * 0.55f), col, 1.25f * S);
        d->AddCircle(ImVec2(c.x - r * 0.19f, c.y), r * 0.28f, col, 14, 1.2f * S);
    };
    auto drawRefreshGlyph = [&](ImDrawList* d, ImVec2 c, float r, ImU32 col) {
        d->PathArcTo(c, r, -2.5f, 2.2f, 16);
        d->PathStroke(col, 0, 1.4f * S);
        const float ax = c.x + r * std::cos(2.2f);
        const float ay = c.y + r * std::sin(2.2f);
        ImVec2 tip[3] = {
            ImVec2(ax - r * 0.55f, ay - r * 0.1f),
            ImVec2(ax + r * 0.1f, ay + r * 0.05f),
            ImVec2(ax - r * 0.15f, ay - r * 0.65f),
        };
        d->AddPolyline(tip, 3, col, 0, 1.3f * S);
    };
    auto drawCheckmark = [&](ImDrawList* d, ImVec2 c, float r, ImU32 col) {
        ImVec2 pts[3] = {
            ImVec2(c.x - r * 0.9f, c.y + r * 0.05f),
            ImVec2(c.x - r * 0.2f, c.y + r * 0.75f),
            ImVec2(c.x + r * 0.95f, c.y - r * 0.7f),
        };
        d->AddPolyline(pts, 3, col, 0, 1.8f * S);
    };
    auto drawBottomIcon = [&](ImDrawList* d, int kind, ImVec2 c, float r, ImU32 col) {
        if (kind == 0) {  // popup window
            d->AddRect(ImVec2(c.x - r, c.y - r * 0.75f), ImVec2(c.x + r, c.y + r * 0.75f), col,
                       1.5f * S, 0, 1.2f * S);
            d->AddRectFilled(ImVec2(c.x, c.y - r * 0.1f),
                             ImVec2(c.x + r * 0.72f, c.y + r * 0.48f), col, 1.0f * S);
        } else if (kind == 1) {  // keyboard
            d->AddRect(ImVec2(c.x - r, c.y - r * 0.65f), ImVec2(c.x + r, c.y + r * 0.65f), col,
                       1.6f * S, 0, 1.2f * S);
            d->AddLine(ImVec2(c.x - r * 0.55f, c.y + r * 0.28f),
                       ImVec2(c.x + r * 0.55f, c.y + r * 0.28f), col, 1.2f * S);
            d->AddCircleFilled(ImVec2(c.x - r * 0.45f, c.y - r * 0.15f), 0.9f * S, col);
            d->AddCircleFilled(ImVec2(c.x, c.y - r * 0.15f), 0.9f * S, col);
            d->AddCircleFilled(ImVec2(c.x + r * 0.45f, c.y - r * 0.15f), 0.9f * S, col);
        } else if (kind == 2) {  // orientation
            d->AddRect(ImVec2(c.x - r * 0.95f, c.y - r * 0.62f),
                       ImVec2(c.x + r * 0.95f, c.y + r * 0.62f), col, 1.5f * S, 0, 1.2f * S);
            d->AddLine(ImVec2(c.x - r * 0.35f, c.y), ImVec2(c.x + r * 0.35f, c.y), col, 1.1f * S);
        } else if (kind == 3) {  // split screen
            d->AddRect(ImVec2(c.x - r, c.y - r * 0.72f), ImVec2(c.x + r, c.y + r * 0.72f), col,
                       1.5f * S, 0, 1.2f * S);
            d->AddLine(ImVec2(c.x, c.y - r * 0.95f), ImVec2(c.x, c.y + r * 0.95f), col, 1.3f * S);
        } else if (kind == 4) {  // mirror
            d->AddLine(ImVec2(c.x, c.y - r * 0.85f), ImVec2(c.x, c.y + r * 0.85f), col, 1.2f * S);
            d->AddTriangle(ImVec2(c.x - r * 0.25f, c.y),
                           ImVec2(c.x - r * 0.95f, c.y - r * 0.55f),
                           ImVec2(c.x - r * 0.95f, c.y + r * 0.55f), col, 1.15f * S);
            d->AddTriangle(ImVec2(c.x + r * 0.25f, c.y),
                           ImVec2(c.x + r * 0.95f, c.y - r * 0.55f),
                           ImVec2(c.x + r * 0.95f, c.y + r * 0.55f), col, 1.15f * S);
        } else if (kind == 5) {  // snapshot camera
            d->AddRect(ImVec2(c.x - r, c.y - r * 0.55f), ImVec2(c.x + r, c.y + r * 0.75f), col,
                       1.6f * S, 0, 1.2f * S);
            d->AddLine(ImVec2(c.x - r * 0.35f, c.y - r * 0.8f),
                       ImVec2(c.x + r * 0.35f, c.y - r * 0.8f), col, 1.3f * S);
            d->AddCircle(ImVec2(c.x, c.y + r * 0.1f), r * 0.32f, col, 12, 1.15f * S);
        } else if (kind == 6) {  // hold compare eye
            d->AddEllipse(c, ImVec2(r * 1.05f, r * 0.62f), col, 0.0f, 16, 1.2f * S);
            d->AddCircleFilled(c, r * 0.28f, col);
        }
    };

    // ---- video, fitted inside the canvas and centred -------------------
    if (ui.cameraAdded && frameSrv_ && imgWidth > 0 && imgHeight > 0) {
        const float pad = 12.0f * S;
        const float availW = bwmax(1.0f, canvasX1 - canvasX0 - pad * 2);
        const float availH = bwmax(1.0f, canvasY1 - canvasY0 - pad * 2);
        const float imgAspect = (float)imgWidth / (float)imgHeight;
        float drawW = availW;
        float drawH = drawW / imgAspect;
        if (drawH > availH) {
            drawH = availH;
            drawW = drawH * imgAspect;
        }
        const float offX = canvasX0 + (canvasX1 - canvasX0 - drawW) * 0.5f;
        const float offY = canvasY0 + (canvasY1 - canvasY0 - drawH) * 0.5f;
        if (ui.splitCompare && rawSrv_) {
            const float r = bwclamp(ui.splitRatio, 0.05f, 0.95f);
            const float splitX = offX + drawW * r;
            // Left half: original frame (preview-only, never leaks to Softcam)
            dl->AddImage((ImTextureID)(intptr_t)rawSrv_, ImVec2(offX, offY),
                         ImVec2(splitX, offY + drawH), ImVec2(0.0f, 0.0f), ImVec2(r, 1.0f));
            // Right half: beauty-processed frame
            dl->AddImage((ImTextureID)(intptr_t)frameSrv_, ImVec2(splitX, offY),
                         ImVec2(offX + drawW, offY + drawH), ImVec2(r, 0.0f), ImVec2(1.0f, 1.0f));
            // Vertical divider + circular drag handle
            dl->AddLine(ImVec2(splitX, offY), ImVec2(splitX, offY + drawH),
                        IM_COL32(255, 255, 255, 235), 2.0f);
            const ImVec2 hPos(splitX, offY + drawH * 0.5f);
            dl->AddCircleFilled(hPos, 14.0f * S, IM_COL32(255, 255, 255, 240), 24);
            dl->AddCircle(hPos, 14.0f * S, IM_COL32(30, 35, 45, 110), 24, 1.5f);
            drawCentered(dl, fontSmall_, 13.0f * S,
                         ImVec2(hPos.x - 14.0f * S, hPos.y - 14.0f * S),
                         ImVec2(hPos.x + 14.0f * S, hPos.y + 14.0f * S),
                         IM_COL32(30, 35, 45, 230), "↔");
            // Corner badges: 原画 / 效果
            const ImVec2 lMin(offX + 10.0f * S, offY + 10.0f * S);
            const ImVec2 lMax(lMin.x + 42.0f * S, lMin.y + 22.0f * S);
            dl->AddRectFilled(lMin, lMax, IM_COL32(15, 20, 28, 175), 6.0f * S);
            drawCentered(dl, fontSmall_, 11.5f * S, lMin, lMax, IM_COL32(255, 255, 255, 240),
                         "原画");
            const ImVec2 rMin(offX + drawW - 52.0f * S, offY + 10.0f * S);
            const ImVec2 rMax(rMin.x + 42.0f * S, rMin.y + 22.0f * S);
            dl->AddRectFilled(rMin, rMax, IM_COL32(15, 20, 28, 175), 6.0f * S);
            drawCentered(dl, fontSmall_, 11.5f * S, rMin, rMax, IM_COL32(255, 255, 255, 240),
                         "效果");
            // Draggable divider interaction (disabled while eyedropper is active)
            if (!ui.chromaPicking) {
                ImGui::SetCursorScreenPos(ImVec2(splitX - 16.0f * S, offY));
                ImGui::InvisibleButton("##split_drag", ImVec2(32.0f * S, drawH));
                if (ImGui::IsItemHovered() || ImGui::IsItemActive()) {
                    ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeEW);
                }
                if (ImGui::IsItemActive()) {
                    ui.splitRatio =
                        bwclamp((ImGui::GetIO().MousePos.x - offX) / bwmax(1.0f, drawW), 0.05f, 0.95f);
                }
            }
        } else {
            dl->AddImage((ImTextureID)(intptr_t)frameSrv_, ImVec2(offX, offY),
                         ImVec2(offX + drawW, offY + drawH));
        }
        // Preview-only rule-of-thirds framing guide (never sent to Softcam).
        if (ui.showGrid) {
            const ImU32 gridCol = IM_COL32(255, 255, 255, 95);
            for (int k = 1; k <= 2; ++k) {
                const float gx = offX + drawW * (k / 3.0f);
                const float gy = offY + drawH * (k / 3.0f);
                dl->AddLine(ImVec2(gx, offY), ImVec2(gx, offY + drawH), gridCol, 1.0f);
                dl->AddLine(ImVec2(offX, gy), ImVec2(offX + drawW, gy), gridCol, 1.0f);
            }
            const float cx = offX + drawW * 0.5f;
            const float cy0 = offY + drawH * 0.5f;
            dl->AddLine(ImVec2(cx - 8.0f * S, cy0), ImVec2(cx + 8.0f * S, cy0),
                        IM_COL32(255, 212, 38, 170), 1.5f);
            dl->AddLine(ImVec2(cx, cy0 - 8.0f * S), ImVec2(cx, cy0 + 8.0f * S),
                        IM_COL32(255, 212, 38, 170), 1.5f);
        }
        // Interactive canvas eyedropper for Chroma Key backdrop sampling.
        if (ui.chromaPicking) {
            ImGui::SetCursorScreenPos(ImVec2(offX, offY));
            ImGui::InvisibleButton("##chroma_pick_canvas", ImVec2(drawW, drawH));
            const bool hov = ImGui::IsItemHovered();
            if (hov) {
                ImGui::SetMouseCursor(ImGuiMouseCursor_None);
                const ImVec2 mp = ImGui::GetIO().MousePos;
                dl->AddCircle(mp, 12.0f * S, IM_COL32(255, 255, 255, 235), 24, 2.0f);
                dl->AddCircle(mp, 13.5f * S, IM_COL32(20, 20, 20, 180), 24, 1.0f);
                dl->AddLine(ImVec2(mp.x - 18.0f * S, mp.y), ImVec2(mp.x + 18.0f * S, mp.y),
                            IM_COL32(255, 255, 255, 220), 1.2f);
                dl->AddLine(ImVec2(mp.x, mp.y - 18.0f * S), ImVec2(mp.x, mp.y + 18.0f * S),
                            IM_COL32(255, 255, 255, 220), 1.2f);
                if (ImGui::IsMouseClicked(0)) {
                    ui.chromaPickU = bwclamp((mp.x - offX) / bwmax(1.0f, drawW), 0.0f, 1.0f);
                    ui.chromaPickV = bwclamp((mp.y - offY) / bwmax(1.0f, drawH), 0.0f, 1.0f);
                    ui.chromaPickCommit = true;
                    ui.chromaPicking = false;
                }
            }
            if (ImGui::IsMouseClicked(1) || ImGui::IsKeyPressed(ImGuiKey_Escape)) {
                ui.chromaPicking = false;
            }
            const char* hint = "吸管取色中：点击绿幕背景任意区域（右键或 Esc 取消）";
            const float hw = fontSmall_ ? fontSmall_->CalcTextSizeA(12.5f * S, 10000.0f, 0.0f, hint).x : 260.0f;
            const ImVec2 bMin(offX + (drawW - hw) * 0.5f - 14.0f * S, offY + 14.0f * S);
            const ImVec2 bMax(offX + (drawW + hw) * 0.5f + 14.0f * S, offY + 40.0f * S);
            dl->AddRectFilled(bMin, bMax, IM_COL32(20, 24, 31, 205), 13.0f * S);
            dl->AddText(fontSmall_, 12.5f * S, ImVec2(bMin.x + 14.0f * S, bMin.y + 6.0f * S),
                        IM_COL32(255, 255, 255, 245), hint);
        }
    } else {
        // Standby canvas: camera is NOT auto-invoked on startup or in new default scenes.
        const float cx = (canvasX0 + canvasX1) * 0.5f;
        const float cy = (canvasY0 + canvasY1) * 0.5f;
        const bool hasErr = !ui.cameraAdded && !ui.cameraError.empty();
        const float cardW = bwmin(380.0f * S, bwmax(240.0f * S, (canvasX1 - canvasX0) - 48.0f * S));
        const float cardH = ui.cameraAdded ? 128.0f * S : (hasErr ? 204.0f * S : 176.0f * S);
        const ImVec2 cMin(cx - cardW * 0.5f, cy - cardH * 0.5f);
        const ImVec2 cMax(cx + cardW * 0.5f, cy + cardH * 0.5f);
        dl->AddRectFilled(cMin, cMax, IM_COL32(28, 32, 41, 235), 14.0f * S);
        dl->AddRect(cMin, cMax, IM_COL32(55, 63, 78, 220), 14.0f * S, 0, 1.2f);

        // Minimalist camera icon
        const ImVec2 ic(cx, cMin.y + 38.0f * S);
        const ImU32 icCol = ui.cameraAdded ? JellyU32(theme_.mintB) : IM_COL32(255, 212, 38, 235);
        dl->AddRect(ImVec2(ic.x - 16.0f * S, ic.y - 10.0f * S),
                    ImVec2(ic.x + 12.0f * S, ic.y + 10.0f * S), icCol, 4.0f * S, 0, 1.8f);
        dl->AddTriangle(ImVec2(ic.x + 12.0f * S, ic.y - 4.0f * S),
                        ImVec2(ic.x + 21.0f * S, ic.y - 9.0f * S),
                        ImVec2(ic.x + 21.0f * S, ic.y + 9.0f * S), icCol, 1.6f);
        dl->AddCircle(ImVec2(ic.x - 2.0f * S, ic.y), 4.5f * S, icCol, 18, 1.6f);

        const std::string curScene = ui.activeUserPreset.empty() ? "场景1" : ui.activeUserPreset;
        if (!ui.cameraAdded) {
            const char* title = hasErr ? "摄像头打开失败" : "当前场景未添加摄像头";
            const float tw = measureSize(fontBody_, 15.5f * S, title).x;
            dl->AddText(fontBody_, 15.5f * S, ImVec2(cx - tw * 0.5f, cMin.y + 62.0f * S),
                        hasErr ? IM_COL32(252, 165, 165, 250) : IM_COL32(245, 247, 252, 245),
                        title);

            std::string sub = hasErr ? ui.cameraError
                                     : ("请自主选择摄像头加入「" + curScene + "」");
            const float sw = measureSize(fontSmall_, 12.0f * S, sub.c_str()).x;
            dl->PushClipRect(ImVec2(cMin.x + 14.0f * S, cMin.y + 84.0f * S),
                             ImVec2(cMax.x - 14.0f * S, cMin.y + 132.0f * S), true);
            dl->AddText(fontSmall_, 12.0f * S,
                        ImVec2(bwmax(cMin.x + 16.0f * S, cx - sw * 0.5f), cMin.y + 88.0f * S),
                        hasErr ? IM_COL32(253, 224, 71, 235) : IM_COL32(168, 177, 194, 235),
                        sub.c_str());
            if (hasErr) {
                const char* logHint = "请检查占用/USB口，详细原因见 logs\\beauty_vcam.log";
                const float lhw = measureSize(fontSmall_, 11.0f * S, logHint).x;
                dl->AddText(fontSmall_, 11.0f * S,
                            ImVec2(bwmax(cMin.x + 16.0f * S, cx - lhw * 0.5f), cMin.y + 110.0f * S),
                            IM_COL32(148, 163, 184, 225), logHint);
            }
            dl->PopClipRect();

            const float bw = 166.0f * S;
            const float bh = 36.0f * S;
            const ImVec2 bMin(cx - bw * 0.5f, cMax.y - bh - 20.0f * S);
            const ImVec2 bMax(cx + bw * 0.5f, cMax.y - 20.0f * S);
            ImGui::SetCursorScreenPos(bMin);
            ImGui::InvisibleButton("##canvas_add_cam", ImVec2(bw, bh));
            const bool hov = ImGui::IsItemHovered();
            dl->AddRectFilled(bMin, bMax, hov ? colAccentHover : colAccent, 18.0f * S);
            drawCentered(dl, fontBody_, 13.5f * S, bMin, bMax, JellyU32(theme_.ink),
                         "+ 选择摄像头加入");
            if (ImGui::IsItemClicked()) {
                showCamPicker = true;
                camPickerOpenedThisFrame = true;
            }
        } else {
            const char* title = "正在启动摄像头…";
            const float tw =
                fontBody_ ? fontBody_->CalcTextSizeA(15.0f * S, 10000.0f, 0.0f, title).x : 120.0f;
            dl->AddText(fontBody_, 15.0f * S, ImVec2(cx - tw * 0.5f, cMin.y + 66.0f * S),
                        IM_COL32(245, 247, 252, 245), title);
            const char* dn = (ui.deviceIndex >= 0 && ui.deviceIndex < (int)ui.devices.size())
                                 ? ui.devices[ui.deviceIndex].c_str()
                                 : "";
            const float dw2 =
                fontSmall_ ? fontSmall_->CalcTextSizeA(12.0f * S, 10000.0f, 0.0f, dn).x : 100.0f;
            dl->AddText(fontSmall_, 12.0f * S, ImVec2(cx - dw2 * 0.5f, cMin.y + 92.0f * S),
                        IM_COL32(168, 177, 194, 235), dn);
        }
    }

    // ---- top bar -------------------------------------------------------
    {
        const float ty = (topH - 20.0f * S) * 0.5f;
        textBold(ImVec2(20.0f * S, ty), colInk, 20.0f * S, "清颜相机");
        const float tw = measureSize(fontBody_, 20.0f * S, "清颜相机").x;
        const ImVec2 tagMin(20.0f * S + tw + 10.0f * S, ty + 1.0f * S);
        const ImVec2 tagMax(tagMin.x + 62.0f * S, ty + 22.0f * S);
        dl->AddRectFilled(tagMin, tagMax, JellyU32(theme_.tagBg), 6.0f * S);
        drawCentered(dl, fontSmall_, 12.0f * S, tagMin, tagMax, colInkDim, "课堂模式");

        // live status pill, right aligned
        char pill[128];
        ImU32 dotCol = JellyU32(theme_.mintB);
        ImU32 txtCol = colInk;
        if (!ui.cameraAdded) {
            std::snprintf(pill, sizeof(pill), "待机 · 未添加摄像头");
            dotCol = JellyU32(theme_.amber);
            txtCol = colInkDim;
        } else if (ui.cameraReconnecting) {
            std::snprintf(pill, sizeof(pill), "摄像头断线 · 正在自动重连…");
            dotCol = JellyU32(theme_.amber);
            txtCol = IM_COL32(180, 83, 9, 255);
        } else if (!ui.captureAlive) {
            std::snprintf(pill, sizeof(pill), "采集已中断 · 请检查摄像头");
            dotCol = IM_COL32(220, 68, 68, 255);
            txtCol = IM_COL32(185, 28, 28, 255);
        } else if (ui.outW <= 0 || ui.outH <= 0) {
            std::snprintf(pill, sizeof(pill), "摄像头启动中…");
            dotCol = JellyU32(theme_.amber);
        } else {
            std::snprintf(pill, sizeof(pill), "%dx%d · %d fps", ui.outW, ui.outH,
                          (int)(ui.fps + 0.5f));
        }
        const float pw = measureSize(fontBody_, 13.0f * S, pill).x;
        const ImVec2 pMax(cw - 20.0f * S, topH * 0.5f + 13.0f * S);
        const ImVec2 pMin(pMax.x - pw - 34.0f * S, pMax.y - 26.0f * S);
        dl->AddRectFilled(pMin, pMax, JellyU32(theme_.pillBg), 13.0f * S);
        dl->AddCircleFilled(ImVec2(pMin.x + 13.0f * S, (pMin.y + pMax.y) * 0.5f), 3.5f * S, dotCol);
        drawLeftMid(dl, fontBody_, 13.0f * S, pMin.x + 22.0f * S, pMin, pMax, txtCol, pill);
    }

    // ---- left column: Scene Switcher + Live Effect Layer Tree + Save ---
    {
        const float lx = 14.0f * S;
        const float lw = leftW - 28.0f * S;
        const float saveBtnY = canvasY1 - 14.0f * S - 38.0f * S;
        float sy = topH + 14.0f * S;

        // 1) Scene switcher header (YY-style 场景方案: 新建 / 复制 / 重命名 / 导入 / Alt+1~5)
        // inlineMode: 0=none, 1=create blank default, 2=duplicate current, 3=rename existing
        static int sceneInlineMode = 0;
        static char presetNameBuf[64] = {};
        static std::string renameOldPath;
        static std::string renameOldName;

        auto suggestNextSceneName = [&](const char* prefix) {
            for (int cand = 1; cand <= 99; ++cand) {
                char tmpName[48];
                std::snprintf(tmpName, sizeof(tmpName), "%s%d", prefix, cand);
                bool exists = false;
                for (const auto& up : ui.userPresets) {
                    if (up.name == tmpName) {
                        exists = true;
                        break;
                    }
                }
                if (!exists) {
                    std::snprintf(presetNameBuf, sizeof(presetNameBuf), "%s", tmpName);
                    return;
                }
            }
            std::snprintf(presetNameBuf, sizeof(presetNameBuf), "%s100", prefix);
        };

        const std::string sceneTitle =
            ui.activeUserPreset.empty() ? "场景1" : ui.activeUserPreset;
        {
            const float impW = 34.0f * S;
            const float dupW = 22.0f * S;
            const float addW = 22.0f * S;
            const float rightReserve = impW + dupW + addW + 10.0f * S;
            dl->PushClipRect(ImVec2(lx, sy - 2.0f * S),
                             ImVec2(lx + lw - rightReserve, sy + 22.0f * S), true);
            textBold(ImVec2(lx, sy), colInk, 14.5f * S, sceneTitle.c_str());
            dl->PopClipRect();

            const ImVec2 impMin(lx + lw - impW, sy - 1.0f * S);
            const ImVec2 impMax(lx + lw, sy + 20.0f * S);
            auto ihit = probe("##up_imp", impMin, impMax);
            dl->AddRectFilled(impMin, impMax, ihit.first ? JellyU32(theme_.tagBg) : colWhite,
                              5.0f * S);
            dl->AddRect(impMin, impMax, ihit.first ? colInkDim : colLine, 5.0f * S, 0, 1.0f);
            drawCentered(dl, fontSmall_, 10.5f * S, impMin, impMax, colInkDim, "导入");
            if (ihit.first) ImGui::SetTooltip("导入 .json 场景方案");
            if (ihit.second) ui.presetImportRequested = true;

            const ImVec2 dupMin(impMin.x - dupW - 3.0f * S, sy - 1.0f * S);
            const ImVec2 dupMax(impMin.x - 3.0f * S, sy + 20.0f * S);
            auto dhit = probe("##up_dup", dupMin, dupMax);
            dl->AddRectFilled(dupMin, dupMax,
                              sceneInlineMode == 2 ? colSelBg
                                                   : (dhit.first ? JellyU32(theme_.tagBg) : colWhite),
                              5.0f * S);
            dl->AddRect(dupMin, dupMax,
                        sceneInlineMode == 2 ? colSelBorder : (dhit.first ? colInkDim : colLine),
                        5.0f * S, 0, 1.0f);
            drawDupIcon(dl, ImVec2((dupMin.x + dupMax.x) * 0.5f, (dupMin.y + dupMax.y) * 0.5f),
                        4.2f * S, sceneInlineMode == 2 ? colInk : colInkDim);
            if (dhit.first) ImGui::SetTooltip("复制当前场景全部效果为新场景");
            if (dhit.second) {
                sceneInlineMode = (sceneInlineMode == 2) ? 0 : 2;
                if (sceneInlineMode == 2) suggestNextSceneName("场景");
            }

            const ImVec2 addMin(dupMin.x - addW - 3.0f * S, sy - 1.0f * S);
            const ImVec2 addMax(dupMin.x - 3.0f * S, sy + 20.0f * S);
            auto ahit = probe("##up_add", addMin, addMax);
            dl->AddRectFilled(addMin, addMax, sceneInlineMode == 1 ? colSelBg : colWhite, 5.0f * S);
            dl->AddRect(addMin, addMax,
                        sceneInlineMode == 1 ? colSelBorder : (ahit.first ? colInkDim : colLine),
                        5.0f * S, 0, 1.0f);
            drawPlus(dl, ImVec2((addMin.x + addMax.x) * 0.5f, (addMin.y + addMax.y) * 0.5f),
                     4.2f * S, colInk, 1.4f);
            if (ahit.first) ImGui::SetTooltip("新建空白默认场景（不复制当前场景）");
            if (ahit.second) {
                sceneInlineMode = (sceneInlineMode == 1) ? 0 : 1;
                if (sceneInlineMode == 1) suggestNextSceneName("场景");
            }
        }
        sy += 26.0f * S;

        if (sceneInlineMode != 0) {
            ImGui::SetCursorScreenPos(ImVec2(lx, sy));
            ImGui::SetNextItemWidth(lw - 46.0f * S);
            ImGui::PushStyleColor(ImGuiCol_FrameBg, ImVec4(1, 1, 1, 1));
            ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.11f, 0.14f, 0.19f, 1.0f));
            ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 5.0f * S);
            ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 1.0f);
            const bool enter = ImGui::InputText("##up_name", presetNameBuf, sizeof(presetNameBuf),
                                                ImGuiInputTextFlags_EnterReturnsTrue);
            ImGui::PopStyleVar(2);
            ImGui::PopStyleColor(2);

            const char* okLbl = (sceneInlineMode == 1) ? "新建"
                              : (sceneInlineMode == 2) ? "复制"
                                                       : "改名";
            const ImVec2 okMin(lx + lw - 42.0f * S, sy);
            const ImVec2 okMax(lx + lw, sy + 24.0f * S);
            auto ohit = probe("##up_ok", okMin, okMax);
            dl->AddRectFilled(okMin, okMax, ohit.first ? colAccentHover : colAccent, 5.0f * S);
            drawCentered(dl, fontSmall_, 11.5f * S, okMin, okMax, colInk, okLbl);
            if ((enter || ohit.second) && presetNameBuf[0] != '\0') {
                if (sceneInlineMode == 1) {
                    ui.presetCreateName = presetNameBuf;
                    ui.presetCreateRequested = true;
                } else if (sceneInlineMode == 2) {
                    ui.presetDuplicateName = presetNameBuf;
                    ui.presetDuplicateRequested = true;
                } else if (sceneInlineMode == 3) {
                    ui.presetRenameOldPath = renameOldPath;
                    ui.presetRenameOldName = renameOldName;
                    ui.presetRenameNewName = presetNameBuf;
                    ui.presetRenameRequested = true;
                }
                sceneInlineMode = 0;
            }
            sy += 30.0f * S;
        }

        // Compact saved scenes list (Alt+1..5 badges, double-click/btn rename, export, delete)
        if (!ui.userPresets.empty()) {
            const float scH = bwmin(112.0f * S, (float)ui.userPresets.size() * 29.0f * S + 4.0f * S);
            ImGui::SetCursorScreenPos(ImVec2(lx, sy));
            ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
            ImGui::BeginChild("##user_presets", ImVec2(lw, scH), false,
                              ImGuiWindowFlags_NoBackground);
            ImDrawList* pdl = ImGui::GetWindowDrawList();
            float pcy = ImGui::GetCursorScreenPos().y;
            for (size_t i = 0; i < ui.userPresets.size(); ++i) {
                const UserPreset& up = ui.userPresets[i];
                const bool sel = (ui.activeUserPreset == up.name);
                const float rH = 25.0f * S;
                const float actW = 19.0f * S;
                const ImVec2 cardMin(lx, pcy);
                const ImVec2 cardMax(lx + lw - actW * 3.0f - 6.0f * S, pcy + rH);
                char cid[32];
                std::snprintf(cid, sizeof(cid), "##up_sel_%zu", i);
                ImGui::SetCursorScreenPos(cardMin);
                ImGui::InvisibleButton(cid, ImVec2(bwmax(1.0f, cardMax.x - cardMin.x), rH));
                const bool chov = ImGui::IsItemHovered();
                const bool cclk = ImGui::IsItemClicked();
                const bool cdbl = chov && ImGui::IsMouseDoubleClicked(0);
                pdl->AddRectFilled(cardMin, cardMax, sel ? colSelBg : JellyU32(theme_.pillBg),
                                   5.0f * S);
                if (sel || chov)
                    pdl->AddRect(cardMin, cardMax, sel ? colSelBorder : colLine, 5.0f * S, 0,
                                 1.2f);
                float nameX = cardMin.x + 6.0f * S;
                if (i < 5) {
                    char idxBuf[8];
                    std::snprintf(idxBuf, sizeof(idxBuf), "%zu", i + 1);
                    const ImVec2 bMin(nameX, cardMin.y + 5.0f * S);
                    const ImVec2 bMax(nameX + 14.0f * S, cardMin.y + 20.0f * S);
                    pdl->AddRectFilled(bMin, bMax, sel ? colAccent : colWhite, 3.5f * S);
                    drawCentered(pdl, fontSmall_, 9.5f * S, bMin, bMax, colInk, idxBuf);
                    nameX += 18.0f * S;
                }
                pdl->PushClipRect(ImVec2(nameX, cardMin.y), ImVec2(cardMax.x - 4.0f * S, cardMax.y),
                                  true);
                drawLeftMid(pdl, fontSmall_, 11.5f * S, nameX, cardMin, cardMax,
                            sel ? colInk : colInkDim, up.name.c_str());
                pdl->PopClipRect();
                if (chov) {
                    if (i < 5)
                        ImGui::SetTooltip("%s · 点击切换（Alt+%zu）· 双击重命名", up.name.c_str(),
                                          i + 1);
                    else
                        ImGui::SetTooltip("%s · 点击切换 · 双击重命名", up.name.c_str());
                }
                if (cdbl) {
                    sceneInlineMode = 3;
                    renameOldPath = up.fullPath;
                    renameOldName = up.name;
                    std::snprintf(presetNameBuf, sizeof(presetNameBuf), "%s", up.name.c_str());
                } else if (cclk && up.name != ui.activeUserPreset) {
                    ui.presetLoadPath = up.fullPath;
                    ui.presetLoadName = up.name;
                }

                // Rename button (vector pencil)
                const ImVec2 rnMin(cardMax.x + 2.0f * S, pcy + 1.0f * S);
                const ImVec2 rnMax(rnMin.x + actW, pcy + rH - 1.0f * S);
                std::snprintf(cid, sizeof(cid), "##up_ren_%zu", i);
                ImGui::SetCursorScreenPos(rnMin);
                ImGui::InvisibleButton(cid, ImVec2(actW, rH - 2.0f * S));
                const bool rnhov = ImGui::IsItemHovered();
                pdl->AddRectFilled(rnMin, rnMax, rnhov ? JellyU32(theme_.tagBg) : colWhite,
                                   4.0f * S);
                pdl->AddRect(rnMin, rnMax, rnhov ? colInkDim : colLine, 4.0f * S, 0, 1.0f);
                drawPencil(pdl, ImVec2((rnMin.x + rnMax.x) * 0.5f, (rnMin.y + rnMax.y) * 0.5f),
                           3.6f * S, rnhov ? colInk : colInkDim);
                if (rnhov) ImGui::SetTooltip("重命名此场景");
                if (ImGui::IsItemClicked()) {
                    sceneInlineMode = 3;
                    renameOldPath = up.fullPath;
                    renameOldName = up.name;
                    std::snprintf(presetNameBuf, sizeof(presetNameBuf), "%s", up.name.c_str());
                }

                // Export button (vector export tray+arrow)
                const ImVec2 eMin(rnMax.x + 2.0f * S, pcy + 1.0f * S);
                const ImVec2 eMax(eMin.x + actW, pcy + rH - 1.0f * S);
                std::snprintf(cid, sizeof(cid), "##up_exp_%zu", i);
                ImGui::SetCursorScreenPos(eMin);
                ImGui::InvisibleButton(cid, ImVec2(actW, rH - 2.0f * S));
                const bool ehov = ImGui::IsItemHovered();
                pdl->AddRectFilled(eMin, eMax, ehov ? JellyU32(theme_.tagBg) : colWhite, 4.0f * S);
                pdl->AddRect(eMin, eMax, ehov ? colInkDim : colLine, 4.0f * S, 0, 1.0f);
                drawExportIcon(pdl, ImVec2((eMin.x + eMax.x) * 0.5f, (eMin.y + eMax.y) * 0.5f),
                               3.6f * S, ehov ? colInk : colInkDim);
                if (ehov) ImGui::SetTooltip("导出为 .json 方案文件");
                if (ImGui::IsItemClicked()) ui.presetExportPath = up.fullPath;

                // Delete button (vector cross)
                const ImVec2 dMin(eMax.x + 2.0f * S, pcy + 1.0f * S);
                const ImVec2 dMax(lx + lw, pcy + rH - 1.0f * S);
                std::snprintf(cid, sizeof(cid), "##up_del_%zu", i);
                ImGui::SetCursorScreenPos(dMin);
                ImGui::InvisibleButton(cid, ImVec2(bwmax(1.0f, dMax.x - dMin.x), rH - 2.0f * S));
                const bool dhov = ImGui::IsItemHovered();
                pdl->AddRectFilled(dMin, dMax, dhov ? IM_COL32(254, 226, 226, 255) : colWhite,
                                   4.0f * S);
                pdl->AddRect(dMin, dMax, dhov ? IM_COL32(220, 68, 68, 255) : colLine, 4.0f * S, 0,
                             1.0f);
                drawCross(pdl, ImVec2((dMin.x + dMax.x) * 0.5f, (dMin.y + dMax.y) * 0.5f),
                          3.2f * S, dhov ? IM_COL32(185, 28, 28, 255) : colInkDim, 1.3f);
                if (dhov) ImGui::SetTooltip("删除此场景");
                if (ImGui::IsItemClicked()) ui.presetDeletePath = up.fullPath;

                pcy += rH + 4.0f * S;
            }
            ImGui::SetCursorScreenPos(ImVec2(lx, pcy));
            ImGui::Dummy(ImVec2(1.0f, 1.0f));
            ImGui::EndChild();
            ImGui::PopStyleVar();
            sy += scH + 6.0f * S;
        }

        dl->AddLine(ImVec2(lx, sy), ImVec2(lx + lw, sy), colLine, 1.0f);
        sy += 10.0f * S;

        // 2) Camera root source node (unattached by default -> "+ 添加摄像头"; attached -> switch or remove)
        if (!ui.cameraAdded) {
            const ImVec2 cbMin(lx, sy);
            const ImVec2 cbMax(lx + lw, sy + 34.0f * S);
            auto cam = probe("##camcombo", cbMin, cbMax);
            dl->AddRectFilled(cbMin, cbMax, cam.first ? colSelBg : JellyU32(theme_.pillBg),
                              7.0f * S);
            dl->AddRect(cbMin, cbMax, cam.first ? colSelBorder : colLine, 7.0f * S, 0,
                        cam.first ? 1.3f : 1.0f);
            drawCentered(dl, fontBody_, 13.0f * S, cbMin, cbMax, colInk, "+ 添加摄像头");
            if (cam.first) ImGui::SetTooltip("自主选择摄像头加入当前场景");
            if (cam.second) {
                showCamPicker = true;
                camPickerOpenedThisFrame = true;
            }
        } else {
            const float rmW = 26.0f * S;
            const ImVec2 cbMin(lx, sy);
            const ImVec2 cbMax(lx + lw - rmW - 4.0f * S, sy + 34.0f * S);
            auto cam = probe("##camcombo", cbMin, cbMax);
            dl->AddRectFilled(cbMin, cbMax, cam.first ? JellyU32(theme_.pillBg) : colWhite,
                              7.0f * S);
            dl->AddRect(cbMin, cbMax, cam.first ? colInkDim : colLine, 7.0f * S, 0, 1.0f);
            const ImU32 camDot = !ui.captureAlive ? IM_COL32(220, 68, 68, 255)
                               : (imgWidth > 0)   ? JellyU32(theme_.mintB)
                                                  : JellyU32(theme_.amber);
            dl->AddCircleFilled(ImVec2(cbMin.x + 11.0f * S, (cbMin.y + cbMax.y) * 0.5f), 4.0f * S,
                                camDot);
            const char* devName = (ui.deviceIndex >= 0 && ui.deviceIndex < (int)ui.devices.size())
                                      ? ui.devices[ui.deviceIndex].c_str()
                                      : "(摄像头)";
            const std::string camLabel = std::string("摄像头 · ") + devName;
            dl->PushClipRect(ImVec2(cbMin.x + 19.0f * S, cbMin.y),
                             ImVec2(cbMax.x - 6.0f * S, cbMax.y), true);
            drawLeftMid(dl, fontSmall_, 11.8f * S, cbMin.x + 20.0f * S, cbMin, cbMax, colInk,
                        camLabel.c_str());
            dl->PopClipRect();
            if (cam.first) ImGui::SetTooltip("点击切换摄像头 (%s)", devName);
            if (cam.second) {
                showCamPicker = true;
                camPickerOpenedThisFrame = true;
            }

            // Remove camera button (vector cross) -> stops physical camera cleanly
            const ImVec2 rMin(cbMax.x + 4.0f * S, sy);
            const ImVec2 rMax(lx + lw, sy + 34.0f * S);
            auto rhit = probe("##cam_rm", rMin, rMax);
            dl->AddRectFilled(rMin, rMax, rhit.first ? IM_COL32(254, 226, 226, 255) : colWhite,
                              7.0f * S);
            dl->AddRect(rMin, rMax, rhit.first ? IM_COL32(220, 68, 68, 255) : colLine, 7.0f * S, 0,
                        1.0f);
            drawCross(dl, ImVec2((rMin.x + rMax.x) * 0.5f, (rMin.y + rMax.y) * 0.5f), 4.0f * S,
                      rhit.first ? IM_COL32(185, 28, 28, 255) : colInkDim, 1.4f);
            if (rhit.first) ImGui::SetTooltip("从当前场景移除摄像头（关闭摄像头采集）");
            if (rhit.second) ui.cameraRemoveRequested = true;
        }
        sy += 40.0f * S;

        // 3) Live Active Effects Layer Tree (YY-style: click to jump, eye to mute, x to clear)
        const BeautyParams& p = ui.params;
        const bool hasSkin = p.smooth > 0.01f || p.white > 0.01f || p.sharpen > 0.01f ||
                             p.ruddy > 0.01f || p.darkCircle > 0.01f || p.nasolabial > 0.01f;
        const bool hasWarp = p.slimFace > 0.01f || p.bigEye > 0.01f || p.noseSlim > 0.01f ||
                             std::fabs(p.chin) > 0.01f || p.smile > 0.01f ||
                             std::fabs(p.forehead) > 0.01f || p.sculpt.AnyActive();
        const bool hasMakeup = p.lipstick > 0.01f || p.blusher > 0.01f || p.eyeshadow > 0.01f ||
                               p.eyebrow > 0.01f || p.brightEye > 0.01f || p.whitenTeeth > 0.01f;
        const bool hasFilter = p.toneStyle > 0 || (p.lutStrength > 0.01f && !p.lutPath.empty()) ||
                               p.shadowLift > 0.01f || p.highlightRoll > 0.01f ||
                               p.faceLight > 0.01f || p.softGlow > 0.01f ||
                               std::fabs(p.brightness) > 0.01f || std::fabs(p.contrast) > 0.01f ||
                               std::fabs(p.vibrance) > 0.01f || std::fabs(p.warmth) > 0.01f ||
                               std::fabs(p.tint) > 0.01f;
        const bool hasChroma = p.chromaEnabled;
        const bool hasExpr = p.exprSmile || p.exprMouth || p.exprWink || p.exprBrow ||
                             !p.stickerPath.empty();
        const bool hasAnim = p.animStyle > 0 && p.animStrength > 0.01f;
        const bool hasOverlay = !p.overlayPath.empty() && p.overlayOpacity > 0.01f;

        struct LayerRow {
            const char* id;
            std::string title;
            int targetDrawer;
            int targetSub;
            bool* mutePtr;
            int clearKind;
        };
        std::vector<LayerRow> layers;
        if (hasSkin) layers.push_back({"l_skin", "美颜 - 美肤", 1, 0, &ui.params.muteSkin, 0});
        if (hasWarp) layers.push_back({"l_warp", "美颜 - 五官整形", 1, 1, &ui.params.muteWarp, 1});
        if (hasMakeup) layers.push_back({"l_mk", "美妆 - 彩妆", 2, 0, &ui.params.muteMakeup, 2});
        if (hasFilter) {
            std::string ft = "滤镜 - ";
            if (p.toneStyle > 0) ft += ToneStyleNameZh(p.toneStyle);
            else if (!p.lutPath.empty() && p.lutStrength > 0.01f) ft += "3D LUT";
            else ft += "专业调色";
            layers.push_back({"l_flt", ft, 3, p.toneStyle > 0 || !p.lutPath.empty() ? 0 : 1,
                              &ui.params.muteFilter, 3});
        }
        if (hasChroma) {
            layers.push_back({"l_ck",
                              p.chromaKeyMode == 0 ? "抠图 - AI 前景" : "抠图 - 绿/蓝幕", 4, 0,
                              &ui.params.muteChroma, 4});
        }
        if (hasExpr) {
            layers.push_back({"l_ex",
                              !p.stickerPath.empty() ? "表情 - 贴纸/触发" : "表情 - 微表情触发",
                              5, !p.stickerPath.empty() ? 1 : 0, &ui.params.muteExpr, 5});
        }
        if (hasAnim) {
            layers.push_back({"l_an", std::string("动画 - ") + AnimStyleNameZh(p.animStyle), 6, 0,
                              &ui.params.muteAnim, 6});
        }
        if (hasOverlay)
            layers.push_back({"l_ov", "画面 - 边框水印", 7, 1, &ui.params.muteOverlay, 7});

        const float treeH = bwmax(30.0f * S, saveBtnY - sy - 10.0f * S);
        ImGui::SetCursorScreenPos(ImVec2(lx, sy));
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
        ImGui::BeginChild("##layer_tree", ImVec2(lw, treeH), false, ImGuiWindowFlags_NoBackground);
        ImDrawList* ldl = ImGui::GetWindowDrawList();
        float lcy = ImGui::GetCursorScreenPos().y;
        if (layers.empty()) {
            if (!ui.cameraAdded) {
                ldl->AddText(fontSmall_, 11.5f * S, ImVec2(lx + 10.0f * S, lcy + 8.0f * S), colInkDim,
                             "尚未添加摄像头");
                ldl->AddText(fontSmall_, 11.0f * S, ImVec2(lx + 10.0f * S, lcy + 26.0f * S), colInkDim,
                             "点上方或画布中央加入摄像头");
            } else {
                ldl->AddText(fontSmall_, 11.5f * S, ImVec2(lx + 10.0f * S, lcy + 8.0f * S), colInkDim,
                             "当前为原画状态");
                ldl->AddText(fontSmall_, 11.0f * S, ImVec2(lx + 10.0f * S, lcy + 26.0f * S), colInkDim,
                             "点右侧图标添加美颜与特效");
            }
            lcy += 48.0f * S;
        } else {
            // Vertical branch line linking child effect layers to the camera node
            const float treeLineX = lx + 8.0f * S;
            const float rowStep = 31.0f * S;
            ldl->AddLine(ImVec2(treeLineX, lcy),
                         ImVec2(treeLineX, lcy + (float)layers.size() * rowStep - 14.0f * S),
                         colLine, 1.0f);
            for (size_t i = 0; i < layers.size(); ++i) {
                const LayerRow& lr = layers[i];
                const bool muted = *lr.mutePtr;
                const float rH = 26.0f * S;
                const float indent = 16.0f * S;
                const float btnW = 22.0f * S;
                ldl->AddLine(ImVec2(treeLineX, lcy + rH * 0.5f),
                             ImVec2(lx + indent - 2.0f * S, lcy + rH * 0.5f), colLine, 1.0f);

                const ImVec2 mn(lx + indent, lcy);
                const ImVec2 mx(lx + lw - btnW * 2.0f - 4.0f * S, lcy + rH);
                char bid[40];
                std::snprintf(bid, sizeof(bid), "##%s_jmp", lr.id);
                ImGui::SetCursorScreenPos(mn);
                ImGui::InvisibleButton(bid, ImVec2(bwmax(1.0f, mx.x - mn.x), rH));
                const bool hov = ImGui::IsItemHovered();
                const bool clk = ImGui::IsItemClicked();
                const bool isCurDrawer = (ui.drawer == lr.targetDrawer);
                ldl->AddRectFilled(mn, mx,
                                   muted ? JellyU32(theme_.pillBg)
                                         : (isCurDrawer ? colSelBg : (hov ? JellyU32(theme_.tagBg) : colWhite)),
                                   5.0f * S);
                ldl->AddRect(mn, mx, isCurDrawer && !muted ? colSelBorder : colLine, 5.0f * S, 0,
                             1.0f);
                ldl->PushClipRect(ImVec2(mn.x + 6.0f * S, mn.y),
                                  ImVec2(mx.x - 4.0f * S, mx.y), true);
                drawLeftMid(ldl, fontSmall_, 11.5f * S, mn.x + 7.0f * S, mn, mx,
                            muted ? colInkDim : colInk, lr.title.c_str());
                ldl->PopClipRect();
                if (hov) ImGui::SetTooltip("点击跳转到编辑面板");
                if (clk) {
                    ui.drawer = lr.targetDrawer;
                    if (lr.targetDrawer == 1) ui.beautySubTab = lr.targetSub;
                    else if (lr.targetDrawer == 3) ui.colorSubTab = lr.targetSub;
                    else if (lr.targetDrawer == 5) ui.exprSubTab = lr.targetSub;
                    else if (lr.targetDrawer == 7) ui.frameSubTab = lr.targetSub;
                }

                // Eye mute toggle button (temporary hide without losing parameters)
                const ImVec2 eMin(mx.x + 2.0f * S, lcy + 1.0f * S);
                const ImVec2 eMax(eMin.x + btnW, lcy + rH - 1.0f * S);
                std::snprintf(bid, sizeof(bid), "##%s_eye", lr.id);
                ImGui::SetCursorScreenPos(eMin);
                ImGui::InvisibleButton(bid, ImVec2(btnW, rH - 2.0f * S));
                const bool ehov = ImGui::IsItemHovered();
                ldl->AddRectFilled(eMin, eMax,
                                   muted ? IM_COL32(254, 243, 199, 255)
                                         : (ehov ? JellyU32(theme_.tagBg) : colWhite),
                                   4.0f * S);
                ldl->AddRect(eMin, eMax, colLine, 4.0f * S, 0, 1.0f);
                const ImVec2 ec((eMin.x + eMax.x) * 0.5f, (eMin.y + eMax.y) * 0.5f);
                const ImU32 ecol = muted ? IM_COL32(180, 83, 9, 255) : colInkDim;
                ldl->AddCircle(ec, 3.6f * S, ecol, 12, 1.2f);
                if (!muted) {
                    ldl->AddCircleFilled(ec, 1.4f * S, ecol);
                } else {
                    ldl->AddLine(ImVec2(ec.x - 5.0f * S, ec.y - 4.0f * S),
                                 ImVec2(ec.x + 5.0f * S, ec.y + 4.0f * S), ecol, 1.3f);
                }
                if (ehov) ImGui::SetTooltip(muted ? "已暂关 · 点击恢复效果" : "点击临时隐藏（保留参数）");
                if (ImGui::IsItemClicked()) *lr.mutePtr = !*lr.mutePtr;

                // Clear button (vector cross)
                const ImVec2 xMin(eMax.x + 2.0f * S, lcy + 1.0f * S);
                const ImVec2 xMax(lx + lw, lcy + rH - 1.0f * S);
                std::snprintf(bid, sizeof(bid), "##%s_clr", lr.id);
                ImGui::SetCursorScreenPos(xMin);
                ImGui::InvisibleButton(bid, ImVec2(bwmax(1.0f, xMax.x - xMin.x), rH - 2.0f * S));
                const bool xhov = ImGui::IsItemHovered();
                ldl->AddRectFilled(xMin, xMax, xhov ? IM_COL32(254, 226, 226, 255) : colWhite,
                                   4.0f * S);
                ldl->AddRect(xMin, xMax, xhov ? IM_COL32(220, 68, 68, 255) : colLine, 4.0f * S, 0,
                             1.0f);
                drawCross(ldl, ImVec2((xMin.x + xMax.x) * 0.5f, (xMin.y + xMax.y) * 0.5f),
                          3.2f * S, xhov ? IM_COL32(185, 28, 28, 255) : colInkDim, 1.3f);
                if (xhov) ImGui::SetTooltip("移除并归零此效果");
                if (ImGui::IsItemClicked()) {
                    *lr.mutePtr = false;
                    if (lr.clearKind == 0) {
                        ui.params.smooth = ui.params.white = ui.params.sharpen = ui.params.ruddy =
                            ui.params.darkCircle = ui.params.nasolabial = 0.0f;
                    } else if (lr.clearKind == 1) {
                        ui.params.slimFace = ui.params.bigEye = ui.params.noseSlim =
                            ui.params.chin = ui.params.smile = ui.params.forehead = 0.0f;
                        ui.params.sculpt = FaceWarpParams{};
                    } else if (lr.clearKind == 2) {
                        ApplyMakeupPreset(0, ui.params);
                    } else if (lr.clearKind == 3) {
                        ui.params.toneStyle = 0;
                        ui.params.toneStrength = 0.0f;
                        ui.params.lutPath.clear();
                        ui.params.lutStrength = 0.0f;
                        ui.params.shadowLift = ui.params.highlightRoll = ui.params.faceLight =
                            ui.params.softGlow = ui.params.brightness = ui.params.contrast =
                                ui.params.vibrance = ui.params.warmth = ui.params.tint = 0.0f;
                    } else if (lr.clearKind == 4) {
                        ui.params.chromaEnabled = false;
                        ui.chromaPicking = false;
                    } else if (lr.clearKind == 5) {
                        ui.params.exprSmile = ui.params.exprMouth = ui.params.exprWink =
                            ui.params.exprBrow = false;
                        ui.params.stickerPath.clear();
                    } else if (lr.clearKind == 6) {
                        ui.params.animStyle = 0;
                    } else if (lr.clearKind == 7) {
                        ui.params.overlayPath.clear();
                        ui.params.overlayOpacity = 0.0f;
                    }
                }
                lcy += rowStep;
            }
        }
        ImGui::SetCursorScreenPos(ImVec2(lx, lcy + 4.0f * S));
        ImGui::Dummy(ImVec2(1.0f, 1.0f));
        ImGui::EndChild();
        ImGui::PopStyleVar();

        // Classroom hotkeys (active whenever no text input has focus)
        static double toastUntil = 0.0;
        const double nowS = (double)GetTickCount64() / 1000.0;
        if (!ImGui::GetIO().WantTextInput) {
            if (ImGui::IsKeyPressed(ImGuiKey_M, false)) ui.params.mirror = !ui.params.mirror;
            if (ImGui::IsKeyPressed(ImGuiKey_B, false)) ui.splitCompare = !ui.splitCompare;
            if (ImGui::IsKeyPressed(ImGuiKey_G, false)) ui.showGrid = !ui.showGrid;
            if (ImGui::IsKeyPressed(ImGuiKey_P, false)) ui.snapshotPngRequested = true;
            if (ImGui::IsKeyPressed(ImGuiKey_V, false)) {
                ui.params.portrait916 = !ui.params.portrait916;
                if (ui.params.portrait916) ui.params.crop43 = false;
            }
            if (ImGui::IsKeyPressed(ImGuiKey_Escape, false)) {
                ui.showHotkeysModal = false;
                showCamPicker = false;
                ui.chromaPicking = false;
            }
            if (ImGui::GetIO().KeyCtrl && ImGui::IsKeyPressed(ImGuiKey_S, false)) {
                ui.saveRequested = true;
                toastUntil = nowS + 2.0;
            }
            // Alt + 1..5 instant scene switch
            if (ImGui::GetIO().KeyAlt) {
                const ImGuiKey numKeys[5] = {ImGuiKey_1, ImGuiKey_2, ImGuiKey_3, ImGuiKey_4,
                                             ImGuiKey_5};
                for (int k = 0; k < 5 && k < (int)ui.userPresets.size(); ++k) {
                    if (ImGui::IsKeyPressed(numKeys[k], false) &&
                        ui.userPresets[(size_t)k].name != ui.activeUserPreset) {
                        ui.presetLoadPath = ui.userPresets[(size_t)k].fullPath;
                        ui.presetLoadName = ui.userPresets[(size_t)k].name;
                    }
                }
            }
        }
        const ImVec2 sbMin(lx, saveBtnY);
        const ImVec2 sbMax(lx + lw, sbMin.y + 38.0f * S);
        auto save = probe("##savecfg", sbMin, sbMax);
        dl->AddRectFilled(sbMin, sbMax, save.first ? JellyU32(theme_.pillBg) : colWhite, 8.0f * S);
        dl->AddRect(sbMin, sbMax, colLine, 8.0f * S, 0, 1.0f);
        const char* saveLbl = (nowS < toastUntil)
                                  ? (ui.saveFailed ? "保存失败" : "已保存场景与设置")
                                  : "保存当前场景与设置";
        const ImU32 saveCol = (nowS < toastUntil)
                                  ? (ui.saveFailed ? IM_COL32(220, 68, 68, 255)
                                                   : JellyU32(theme_.mintB))
                                  : colInk;
        drawCentered(dl, fontBody_, 13.0f * S, sbMin, sbMax, saveCol, saveLbl);
        if (save.first) ImGui::SetTooltip("保存当前场景及摄像头硬件/分辨率偏好 (Ctrl+S)");
        if (save.second) {
            ui.saveRequested = true;
            toastUntil = nowS + 2.0;
        }
    }

    // ---- right rail: 7 creative tools + divider + 2 device/system ------
    {
        struct RailItem {
            const char* label;
            int drawer;
            bool isProps;
        };
        const RailItem items[9] = {
            {"美颜", 1, false}, {"美妆", 2, false}, {"滤镜", 3, false}, {"抠图", 4, false},
            {"表情", 5, false}, {"动画", 6, false}, {"画面", 7, false},
            {"硬件", 9, false}, {"设置", 8, false},
        };
        const float availRailH = bwmax(320.0f, canvasY1 - topH - 22.0f * S);
        const float stepY = bwmin(52.0f * S, (availRailH - 12.0f * S) / 9.0f);
        const float tileH = bwmax(36.0f * S, stepY - 5.0f * S);
        for (int i = 0; i < 9; ++i) {
            const float extra = (i >= 7) ? 10.0f * S : 0.0f;
            const float y = topH + 8.0f * S + i * stepY + extra;
            if (i == 7) {
                dl->AddLine(ImVec2(cw - railW + 10.0f * S, y - 6.0f * S),
                            ImVec2(cw - 10.0f * S, y - 6.0f * S), colLine, 1.0f);
            }
            const ImVec2 mn(cw - railW + 5.0f * S, y);
            const ImVec2 mx(cw - 5.0f * S, y + tileH);
            char id[32];
            std::snprintf(id, sizeof(id), "##rail%d", i);
            auto hit = probe(id, mn, mx);
            const bool sel = !items[i].isProps && ui.drawer == items[i].drawer;
            if (sel) {
                dl->AddRectFilled(mn, mx, colSelBg, 7.0f * S);
                dl->AddRect(mn, mx, colSelBorder, 7.0f * S, 0, 1.2f);
            } else if (hit.first) {
                dl->AddRectFilled(mn, mx, JellyU32(theme_.pillBg), 7.0f * S);
            }

            const ImVec2 g(mn.x + (mx.x - mn.x) * 0.5f, mn.y + tileH * 0.34f);
            const ImU32 gcol = sel ? colInk : colInkDim;
            if (i == 0) {  // 美颜: smiling face
                dl->AddCircle(g, 6.8f * S, gcol, 18, 1.3f);
                dl->AddCircleFilled(ImVec2(g.x - 2.4f * S, g.y - 1.5f * S), 1.0f * S, gcol);
                dl->AddCircleFilled(ImVec2(g.x + 2.4f * S, g.y - 1.5f * S), 1.0f * S, gcol);
                dl->PathArcTo(ImVec2(g.x, g.y + 0.8f * S), 3.3f * S, 0.5f, 2.6f, 10);
                dl->PathStroke(gcol, 0, 1.2f);
            } else if (i == 1) {  // 美妆: lipstick tube + sparkle
                dl->AddRect(ImVec2(g.x - 3.0f * S, g.y - 1.0f * S),
                            ImVec2(g.x + 3.0f * S, g.y + 6.5f * S), gcol, 1.0f * S, 0, 1.3f);
                dl->AddTriangle(ImVec2(g.x - 2.2f * S, g.y - 1.0f * S),
                                ImVec2(g.x + 2.2f * S, g.y - 1.0f * S),
                                ImVec2(g.x + 1.5f * S, g.y - 6.8f * S), gcol, 1.3f);
                dl->AddCircleFilled(ImVec2(g.x + 6.0f * S, g.y - 4.0f * S), 1.2f * S, gcol);
            } else if (i == 2) {  // 滤镜: 3 slider bars
                dl->AddLine(ImVec2(g.x - 6.0f * S, g.y - 4.0f * S),
                            ImVec2(g.x + 6.0f * S, g.y - 4.0f * S), gcol, 1.3f);
                dl->AddLine(ImVec2(g.x - 6.0f * S, g.y), ImVec2(g.x + 6.0f * S, g.y), gcol, 1.3f);
                dl->AddLine(ImVec2(g.x - 6.0f * S, g.y + 4.0f * S),
                            ImVec2(g.x + 6.0f * S, g.y + 4.0f * S), gcol, 1.3f);
                dl->AddCircleFilled(ImVec2(g.x + 2.5f * S, g.y - 4.0f * S), 1.9f * S, gcol);
                dl->AddCircleFilled(ImVec2(g.x - 2.5f * S, g.y), 1.9f * S, gcol);
                dl->AddCircleFilled(ImVec2(g.x + 1.0f * S, g.y + 4.0f * S), 1.9f * S, gcol);
            } else if (i == 3) {  // 抠图: portrait bust in frame
                dl->AddRect(ImVec2(g.x - 6.5f * S, g.y - 5.5f * S),
                            ImVec2(g.x + 6.5f * S, g.y + 5.5f * S), gcol, 1.8f * S, 0, 1.3f);
                dl->AddCircle(ImVec2(g.x, g.y - 1.5f * S), 2.2f * S, gcol, 12, 1.2f);
                dl->PathArcTo(ImVec2(g.x, g.y + 5.5f * S), 4.0f * S, 3.4f, 6.0f, 10);
                dl->PathStroke(gcol, 0, 1.2f);
            } else if (i == 4) {  // 表情: wink face with star
                dl->AddCircle(g, 6.8f * S, gcol, 18, 1.3f);
                dl->AddLine(ImVec2(g.x - 3.8f * S, g.y - 1.5f * S),
                            ImVec2(g.x - 1.2f * S, g.y - 1.5f * S), gcol, 1.2f);
                dl->AddCircleFilled(ImVec2(g.x + 2.5f * S, g.y - 1.5f * S), 1.1f * S, gcol);
                dl->PathArcTo(ImVec2(g.x, g.y + 1.5f * S), 2.6f * S, 0.2f, 2.9f, 10);
                dl->PathStroke(gcol, 0, 1.2f);
            } else if (i == 5) {  // 动画: 4-pt sparkle star
                dl->AddLine(ImVec2(g.x, g.y - 6.5f * S), ImVec2(g.x, g.y + 6.5f * S), gcol, 1.4f);
                dl->AddLine(ImVec2(g.x - 6.5f * S, g.y), ImVec2(g.x + 6.5f * S, g.y), gcol, 1.4f);
                dl->AddLine(ImVec2(g.x - 3.5f * S, g.y - 3.5f * S),
                            ImVec2(g.x + 3.5f * S, g.y + 3.5f * S), gcol, 1.1f);
                dl->AddLine(ImVec2(g.x + 3.5f * S, g.y - 3.5f * S),
                            ImVec2(g.x - 3.5f * S, g.y + 3.5f * S), gcol, 1.1f);
            } else if (i == 6) {  // 画面: crop/grid box
                const float r = 6.2f * S;
                dl->AddRect(ImVec2(g.x - r, g.y - r * 0.75f), ImVec2(g.x + r, g.y + r * 0.75f),
                            gcol, 1.5f * S, 0, 1.3f);
                dl->AddLine(ImVec2(g.x - r * 0.33f, g.y - r * 0.75f),
                            ImVec2(g.x - r * 0.33f, g.y + r * 0.75f), gcol, 1.0f);
                dl->AddLine(ImVec2(g.x + r * 0.33f, g.y - r * 0.75f),
                            ImVec2(g.x + r * 0.33f, g.y + r * 0.75f), gcol, 1.0f);
            } else if (i == 7) {  // 硬件: camera body
                dl->AddRect(ImVec2(g.x - 6.8f * S, g.y - 4.5f * S),
                            ImVec2(g.x + 6.8f * S, g.y + 4.5f * S), gcol, 1.8f * S, 0, 1.3f);
                dl->AddCircle(g, 2.3f * S, gcol, 12, 1.2f);
            } else {  // 设置: gear/sliders
                dl->AddCircle(g, 5.2f * S, gcol, 14, 1.3f);
                dl->AddCircle(g, 2.0f * S, gcol, 10, 1.2f);
            }

            const float lw2 =
                fontSmall_ ? fontSmall_->CalcTextSizeA(11.0f * S, 1000.0f, 0.0f, items[i].label).x
                           : 24.0f;
            dl->AddText(fontSmall_, 11.0f * S,
                        ImVec2(mn.x + (mx.x - mn.x - lw2) * 0.5f, mx.y - 16.0f * S),
                        sel ? colInk : colInkDim, items[i].label);

            if (hit.second) {
                if (items[i].isProps) {
                    ui.nativePropsRequested = true;
                } else {
                    ui.drawer = (ui.drawer == items[i].drawer) ? 0 : items[i].drawer;
                }
            }
        }
    }

    // ---- drawer (3-level: Rail -> Sub-tab -> Collapsible Accordion) ----
    if (drawerOpen) {
        const float dx = canvasX1 + 18.0f * S;
        const float dw = drawerW - 36.0f * S;
        float dy = topH + 14.0f * S;
        const char* titles[10] = {"", "美颜", "美妆", "滤镜与调色", "智能抠图",
                                  "表情与贴纸", "氛围动画", "画面与边框", "系统设置", "硬件参数"};
        const int tIdx = (ui.drawer >= 0 && ui.drawer < 10) ? ui.drawer : 0;
        textBold(ImVec2(dx, dy), colInk, 15.5f * S, titles[tIdx]);

        // Per-page (or per-category in 五官整形) reset pill for all creative drawers (1..7)
        if (ui.drawer >= 1 && ui.drawer <= 7) {
            const bool isSculptPage = (ui.drawer == 1 && ui.beautySubTab == 1);
            const char* rstLbl = isSculptPage ? "重置本类" : "重置本页";
            const float rw = measureSize(fontSmall_, 11.5f * S, rstLbl).x + 18.0f * S;
            const ImVec2 rMin(dx + dw - rw, dy - 2.0f * S);
            const ImVec2 rMax(dx + dw, dy + 22.0f * S);
            auto rhit = probe("##drawer_reset", rMin, rMax);
            dl->AddRectFilled(rMin, rMax, rhit.first ? JellyU32(theme_.tagBg) : colWhite, 6.0f * S);
            dl->AddRect(rMin, rMax, rhit.first ? colInkDim : colLine, 6.0f * S, 0, 1.0f);
            drawCentered(dl, fontSmall_, 11.5f * S, rMin, rMax, colInkDim, rstLbl);
            if (isSculptPage && rhit.first) {
                ImGui::SetTooltip("仅重置当前分类，不影响其他分类的精修参数");
            }
            if (rhit.second) {
                if (ui.drawer == 1 && ui.beautySubTab == 0) {
                    ui.params.smooth = ui.params.white = ui.params.sharpen = ui.params.ruddy =
                        ui.params.darkCircle = ui.params.nasolabial = 0.0f;
                    ui.params.skinTexture = 6.0f;
                    ui.params.muteSkin = false;
                } else if (isSculptPage) {
                    FaceWarpParams& sc = ui.params.sculpt;
                    if (ui.sculptTab == 0) {
                        sc.headShrink = sc.crownHeight = sc.crownWidth = sc.crownWidthL =
                            sc.crownWidthR = sc.midFace = sc.philtrum = sc.lowerFace = 0.0f;
                    } else if (ui.sculptTab == 1) {
                        ui.params.slimFace = ui.params.chin = ui.params.forehead = 0.0f;
                        sc.slimFace = sc.chin = sc.forehead = 0.0f;
                        sc.vFace = sc.narrowFace = sc.cheekbone = sc.cheekboneL = sc.cheekboneR =
                            sc.jawbone = sc.jawboneL = sc.jawboneR = 0.0f;
                    } else if (ui.sculptTab == 2) {
                        ui.params.bigEye = 0.0f;
                        sc.bigEye = sc.bigEyeL = sc.bigEyeR = sc.eyeHeight = sc.eyeWidth =
                            sc.eyeDist = sc.eyePosY = sc.innerCorner = sc.innerCornerL =
                                sc.innerCornerR = sc.outerCorner = sc.outerCornerL =
                                    sc.outerCornerR = sc.eyeTilt = sc.lowerLid = sc.lowerLidL =
                                        sc.lowerLidR = 0.0f;
                    } else if (ui.sculptTab == 3) {
                        ui.params.noseSlim = 0.0f;
                        sc.noseSlim = sc.noseWing = sc.noseWingL = sc.noseWingR = sc.noseBridge =
                            sc.noseTip = sc.noseShiftX = sc.nosePosY = 0.0f;
                    } else if (ui.sculptTab == 4) {
                        ui.params.smile = 0.0f;
                        sc.smile = sc.mouthSize = sc.lipPlump = sc.lipPlumpUpper =
                            sc.lipPlumpLower = sc.mouthTilt = sc.mouthShiftX = sc.mouthPosY = 0.0f;
                    } else if (ui.sculptTab == 5) {
                        sc.browThick = sc.browLength = sc.browLengthL = sc.browLengthR =
                            sc.browDist = sc.browTilt = sc.browPosY = sc.browArch = sc.browArchL =
                                sc.browArchR = 0.0f;
                    } else {
                        ui.params.brightEye = ui.params.whitenTeeth = 0.0f;
                    }
                    ui.params.muteWarp = false;
                } else if (ui.drawer == 2) {
                    ApplyMakeupPreset(0, ui.params);
                } else if (ui.drawer == 3 && ui.colorSubTab == 0) {
                    ui.params.toneStyle = 0;
                    ui.params.toneStrength = 0.0f;
                    ui.params.lutPath.clear();
                    ui.params.lutStrength = 0.0f;
                } else if (ui.drawer == 3 && ui.colorSubTab == 1) {
                    ui.params.shadowLift = ui.params.highlightRoll = ui.params.faceLight =
                        ui.params.softGlow = ui.params.brightness = ui.params.contrast =
                            ui.params.vibrance = ui.params.warmth = ui.params.tint = 0.0f;
                } else if (ui.drawer == 4) {
                    ui.params.chromaEnabled = false;
                    ui.params.chromaKeyMode = 0;
                    ui.params.chromaKeyR = 0.13f;
                    ui.params.chromaKeyG = 0.70f;
                    ui.params.chromaKeyB = 0.30f;
                    ui.params.chromaSimilarity = 4.0f;
                    ui.params.chromaSmoothness = 2.5f;
                    ui.params.chromaSpill = 5.0f;
                    ui.params.chromaBgBlur = 6.0f;
                    ui.params.chromaBgMode = 0;
                    ui.params.chromaSolidIndex = 4;
                    ui.params.chromaBgPath.clear();
                    ui.params.muteChroma = false;
                    ui.chromaPicking = false;
                } else if (ui.drawer == 5 && ui.exprSubTab == 0) {
                    ui.params.exprSmile = ui.params.exprMouth = ui.params.exprWink =
                        ui.params.exprBrow = false;
                } else if (ui.drawer == 5 && ui.exprSubTab == 1) {
                    ui.params.stickerPath.clear();
                    ui.params.stickerScale = 1.0f;
                    ui.params.stickerOffsetY = 0.0f;
                } else if (ui.drawer == 6) {
                    ui.params.animStyle = 0;
                    ui.params.animStrength = 6.0f;
                    ui.params.animSpeed = 5.0f;
                    ui.params.muteAnim = false;
                } else if (ui.drawer == 7 && ui.frameSubTab == 0) {
                    ui.params.zoom = 1.0f;
                    ui.params.panX = 0.0f;
                    ui.params.panY = 0.0f;
                    ui.params.mirror = false;
                    ui.params.flipV = false;
                    ui.params.rotation = 0;
                    ui.params.crop43 = false;
                    ui.params.portrait916 = false;
                    ui.showGrid = false;
                } else if (ui.drawer == 7 && ui.frameSubTab == 1) {
                    ui.params.overlayPath.clear();
                    ui.params.overlayMode = 0;
                    ui.params.overlayBlend = 0;
                    ui.params.overlayOpacity = 0.0f;
                    ui.params.overlayScale = 0.18f;
                    ui.params.overlayMargin = 0.03f;
                    ui.params.muteOverlay = false;
                }
            }
        }

        dy += 28.0f * S;
        dl->AddLine(ImVec2(dx, dy), ImVec2(dx + dw, dy), colLine, 1.0f);
        dy += 10.0f * S;

        // Level-2 sub-tabs (2 clean tabs for 美颜=1, 滤镜=3, 表情=5, 画面=7)
        static int prevDrawer = -1;
        static int prevSubTab = -1;
        int curSubTab = 0;
        if (ui.drawer == 1 || ui.drawer == 3 || ui.drawer == 5 || ui.drawer == 7) {
            const char* subLabels[2] = {
                ui.drawer == 1 ? "美肤" : (ui.drawer == 3 ? "风格与 LUT" : (ui.drawer == 5 ? "表情触发" : "构图")),
                ui.drawer == 1 ? "五官整形" : (ui.drawer == 3 ? "专业调色" : (ui.drawer == 5 ? "面部贴纸" : "边框与水印"))};
            int* tabPtr = (ui.drawer == 1)
                              ? &ui.beautySubTab
                              : ((ui.drawer == 3) ? &ui.colorSubTab
                                                  : ((ui.drawer == 5) ? &ui.exprSubTab
                                                                      : &ui.frameSubTab));
            if (*tabPtr < 0 || *tabPtr >= 2) *tabPtr = 0;
            const float tabGap = 6.0f * S;
            const float tabW = (dw - tabGap) * 0.5f;
            const float tabH = 30.0f * S;
            for (int t = 0; t < 2; ++t) {
                const ImVec2 mn(dx + t * (tabW + tabGap), dy);
                const ImVec2 mx(mn.x + tabW, mn.y + tabH);
                char tid[24];
                std::snprintf(tid, sizeof(tid), "##dsub%d_%d", ui.drawer, t);
                auto thit = probe(tid, mn, mx);
                const bool sel = (*tabPtr == t);
                dl->AddRectFilled(mn, mx, sel ? colSelBg : JellyU32(theme_.pillBg), 7.0f * S);
                if (sel) dl->AddRect(mn, mx, colSelBorder, 7.0f * S, 0, 1.4f);
                drawCentered(dl, fontBody_, 13.0f * S, mn, mx, sel ? colInk : colInkDim,
                             subLabels[t]);
                if (thit.second) *tabPtr = t;
            }
            curSubTab = *tabPtr;
            dy += tabH + 8.0f * S;
        }

        const bool resetScroll = (prevDrawer != ui.drawer || prevSubTab != curSubTab);
        prevDrawer = ui.drawer;
        prevSubTab = curSubTab;

        // Scrollable drawer body
        const float bodyY0 = dy;
        const float bodyH = bwmax(1.0f, canvasY1 - bodyY0);
        ImGui::SetCursorScreenPos(ImVec2(canvasX1, bodyY0));
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
        ImGui::BeginChild("##drawer_body", ImVec2(drawerW, bodyH), false,
                          ImGuiWindowFlags_NoBackground);
        if (resetScroll) ImGui::SetScrollY(0.0f);

        ImDrawList* cdl = ImGui::GetWindowDrawList();
        const float cdx = canvasX1 + 18.0f * S;
        const float cdw = drawerW - 40.0f * S;
        float cy = ImGui::GetCursorScreenPos().y + 4.0f * S;

        auto cprobe = [&](const char* id, ImVec2 mn, ImVec2 mx) {
            ImGui::SetCursorScreenPos(mn);
            ImGui::InvisibleButton(id, ImVec2(bwmax(1.0f, mx.x - mn.x), bwmax(1.0f, mx.y - mn.y)));
            return std::make_pair(ImGui::IsItemHovered(), ImGui::IsItemClicked());
        };

        static ImGuiID sliderResetHoldId = 0;
        if (!ImGui::IsMouseDown(0)) sliderResetHoldId = 0;

        auto slider = [&](const char* id, const char* label, float* v, float lo, float hi,
                          const char* fmt, bool dimHint, float defaultVal = 0.0f) {
            const float rowH = 44.0f * S;
            const float defClamped = bwclamp(defaultVal, lo, hi);
            const bool isMod = !dimHint && std::fabs(*v - defClamped) > 0.004f;
            char val[32];
            std::snprintf(val, sizeof(val), fmt, *v);
            cdl->AddText(fontBody_, 12.5f * S, ImVec2(cdx, cy), dimHint ? colInkDim : colInk, label);
            const float vw = measureSize(fontSmall_, 11.5f * S, val).x;
            cdl->AddText(fontSmall_, 11.5f * S, ImVec2(cdx + cdw - vw, cy + 1.0f * S),
                         isMod ? colInk : colInkDim, val);

            // Inline single-item reset icon button (only shown when modified — 1 click, zero misclick)
            if (isMod) {
                const float rbSz = 16.0f * S;
                const ImVec2 rbMax(cdx + cdw - vw - 6.0f * S, cy + rbSz);
                const ImVec2 rbMin(rbMax.x - rbSz, cy);
                char rid[48];
                std::snprintf(rid, sizeof(rid), "%s_rst", id);
                auto rhit = cprobe(rid, rbMin, rbMax);
                cdl->AddRectFilled(rbMin, rbMax,
                                   rhit.first ? colSelBg : JellyU32(theme_.pillBg), 4.0f * S);
                if (rhit.first) {
                    cdl->AddRect(rbMin, rbMax, colSelBorder, 4.0f * S, 0, 1.0f);
                    ImGui::SetTooltip("点击单项恢复默认（右键滑块也可归零）");
                }
                drawResetIcon(cdl,
                              ImVec2((rbMin.x + rbMax.x) * 0.5f, (rbMin.y + rbMax.y) * 0.5f),
                              4.1f * S, rhit.first ? colInk : colInkDim);
                if (rhit.second) {
                    *v = defClamped;
                }
            }

            const float trackY = cy + 24.0f * S;
            const float trackX0 = cdx;
            const float trackX1 = cdx + cdw;
            ImGui::SetCursorScreenPos(ImVec2(trackX0, trackY - 8.0f * S));
            ImGui::InvisibleButton(id, ImVec2(trackX1 - trackX0, 18.0f * S));
            const ImGuiID curId = ImGui::GetItemID();
            const bool sHov = ImGui::IsItemHovered();
            const bool sAct = ImGui::IsItemActive();
            if (!dimHint && sHov && ImGui::IsMouseClicked(1)) {
                *v = defClamped;
            } else if (!dimHint && sHov && ImGui::IsMouseDoubleClicked(0)) {
                *v = defClamped;
                sliderResetHoldId = curId;
            } else if (!dimHint && sHov && ImGui::GetIO().KeyCtrl &&
                       std::fabs(ImGui::GetIO().MouseWheel) > 0.01f) {
                const float step = (hi - lo) * 0.02f * ImGui::GetIO().MouseWheel;
                *v = bwclamp(*v + step, lo, hi);
            } else if (sAct && !dimHint && sliderResetHoldId != curId) {
                const float mxp = ImGui::GetIO().MousePos.x;
                float t = (mxp - trackX0) / bwmax(1.0f, trackX1 - trackX0);
                t = bwclamp(t, 0.0f, 1.0f);
                *v = lo + (hi - lo) * t;
                if (ImGui::IsKeyPressed(ImGuiKey_LeftArrow, true))
                    *v = bwclamp(*v - (hi - lo) * 0.01f, lo, hi);
                if (ImGui::IsKeyPressed(ImGuiKey_RightArrow, true))
                    *v = bwclamp(*v + (hi - lo) * 0.01f, lo, hi);
            }
            const float t = bwclamp((*v - lo) / (hi - lo), 0.0f, 1.0f);
            cdl->AddRectFilled(ImVec2(trackX0, trackY - 1.6f * S),
                               ImVec2(trackX1, trackY + 1.6f * S), colLine, 2.0f * S);
            if (lo < 0.0f && hi > 0.0f) {
                const float tz = (0.0f - lo) / (hi - lo);
                const float xA = trackX0 + (trackX1 - trackX0) * (t < tz ? t : tz);
                const float xB = trackX0 + (trackX1 - trackX0) * (t > tz ? t : tz);
                cdl->AddRectFilled(ImVec2(xA, trackY - 1.6f * S), ImVec2(xB, trackY + 1.6f * S),
                                   dimHint ? colInkDim : colInk, 2.0f * S);
            } else {
                cdl->AddRectFilled(ImVec2(trackX0, trackY - 1.6f * S),
                                   ImVec2(trackX0 + (trackX1 - trackX0) * t, trackY + 1.6f * S),
                                   dimHint ? colInkDim : colInk, 2.0f * S);
            }
            const ImVec2 hp(trackX0 + (trackX1 - trackX0) * t, trackY);
            const bool emph = !dimHint && (sHov || sAct);
            if (emph) {
                cdl->AddCircleFilled(hp, 9.0f * S, IM_COL32(255, 212, 38, 60), 20);
            }
            const float kr = emph ? 6.8f * S : 5.8f * S;
            cdl->AddCircleFilled(hp, kr, colWhite, 20);
            cdl->AddCircle(hp, kr, dimHint ? colInkDim : (emph ? colSelBorder : colInk), 20,
                           emph ? 1.9f : 1.4f);
            cy += rowH;
        };

        auto sectionHdr = [&](const char* title) {
            cdl->AddText(fontSmall_, 11.5f * S, ImVec2(cdx, cy), colInkDim, title);
            cy += 20.0f * S;
        };

        // Level-3 collapsible accordion group header (step-by-step drill-down)
        auto accordion = [&](const char* id, const char* title, bool* openFlag, bool hasActive) {
            const float h = 30.0f * S;
            const ImVec2 mn(cdx, cy);
            const ImVec2 mx(cdx + cdw, cy + h);
            auto hit = cprobe(id, mn, mx);
            cdl->AddRectFilled(mn, mx, hit.first ? JellyU32(theme_.tagBg) : JellyU32(theme_.pillBg),
                               7.0f * S);
            drawChevron(cdl, ImVec2(mn.x + 13.0f * S, (mn.y + mx.y) * 0.5f), 3.6f * S, colInkDim,
                        *openFlag);
            cdl->PushClipRect(ImVec2(mn.x + 22.0f * S, mn.y),
                              ImVec2(mx.x - (hasActive ? 22.0f * S : 8.0f * S), mx.y), true);
            drawLeftMid(cdl, fontBody_, 12.5f * S, mn.x + 24.0f * S, mn, mx, colInk, title);
            cdl->PopClipRect();
            if (hasActive) {
                cdl->AddCircleFilled(ImVec2(mx.x - 12.0f * S, (mn.y + mx.y) * 0.5f), 3.5f * S,
                                     JellyU32(theme_.mintB));
            }
            if (hit.second) *openFlag = !*openFlag;
            cy += h + 8.0f * S;
            return *openFlag;
        };

        auto faceStatusPill = [&](const char* idleText, const char* lockedText) {
            const char* fStatus = idleText;
            ImU32 fDot = JellyU32(theme_.inkDim);
            if (ui.faceTrackState == 1) {
                fStatus = "正在后台加载人脸模型（不卡画面）…";
                fDot = JellyU32(theme_.amber);
            } else if (ui.faceTrackState == 2) {
                fStatus = lockedText;
                fDot = JellyU32(theme_.mintB);
            } else if (ui.faceTrackState == 3) {
                fStatus = "已启用追踪 · 请正对镜头（遮挡自动淡出）";
                fDot = JellyU32(theme_.amber);
            } else if (ui.faceTrackState == 4) {
                fStatus = "人脸模型加载失败，请检查 models\\ 目录";
                fDot = IM_COL32(220, 68, 68, 255);
            }
            const ImVec2 pMin(cdx, cy);
            const ImVec2 pMax(cdx + cdw, cy + 26.0f * S);
            cdl->AddRectFilled(pMin, pMax, JellyU32(theme_.pillBg), 6.0f * S);
            cdl->AddCircleFilled(ImVec2(pMin.x + 11.0f * S, (pMin.y + pMax.y) * 0.5f), 3.5f * S,
                                 fDot);
            cdl->AddText(fontSmall_, 11.0f * S, ImVec2(pMin.x + 20.0f * S, pMin.y + 6.5f * S),
                         colInkDim, fStatus);
            cy += 32.0f * S;
        };

        // Accordion persistent open/close states
        static bool accSkinBase = true;
        static bool accSkinDetail = false;
        static bool accWarpFace = true;
        static bool accWarpFeat = true;
        static bool accMkLipCheek = true;
        static bool accMkEyeTeeth = false;
        static bool accColLight = true;
        static bool accColTone = false;
        static bool accChromaFine = false;

        if (ui.drawer == 1 && ui.beautySubTab == 0) {
            // ---- 美颜 -> 美肤: ① 肤质快捷预设 (relocated from left bar!) -> ② 基础美肤 -> ③ 局部淡纹 ----
            sectionHdr("① 肤质快捷预设（先定基调）");
            {
                const Preset activePreset = MatchPreset(ui.params);
                const Preset kPresetButtons[4] = {Preset::Natural, Preset::Fresh,
                                                  Preset::Backlight, Preset::Original};
                const float pGap = 7.0f * S;
                const float pW = (cdw - pGap) * 0.5f;
                const float pH = 34.0f * S;
                for (int i = 0; i < 4; ++i) {
                    const int col = i % 2, row = i / 2;
                    const ImVec2 mn(cdx + col * (pW + pGap), cy + row * (pH + pGap));
                    const ImVec2 mx(mn.x + pW, mn.y + pH);
                    char pid[24];
                    std::snprintf(pid, sizeof(pid), "##skin_pre_%d", i);
                    auto hit = cprobe(pid, mn, mx);
                    const bool sel = (activePreset == kPresetButtons[i]);
                    cdl->AddRectFilled(mn, mx, sel ? colSelBg : colWhite, 7.0f * S);
                    cdl->AddRect(mn, mx, sel ? colSelBorder : (hit.first ? colInkDim : colLine),
                                 7.0f * S, 0, sel ? 1.5f : 1.0f);
                    const char* lbl = PresetLabelZh(kPresetButtons[i]);
                    drawCentered(cdl, fontBody_, 12.5f * S, mn, mx, sel ? colInk : colInkDim, lbl);
                    if (hit.second) {
                        ApplyPreset(kPresetButtons[i], ui.params);
                        ui.params.bypass = false;
                        ui.params.muteSkin = false;
                    }
                }
                cy += 2 * (pH + pGap) + 6.0f * S;
            }

            const bool baseOn = ui.params.smooth > 0.01f || ui.params.white > 0.01f ||
                                ui.params.sharpen > 0.01f || ui.params.ruddy > 0.01f;
            if (accordion("##acc_skin_b", "② 基础美肤（高低频分离）", &accSkinBase, baseOn)) {
                slider("##s_smooth", "磨皮（高低频匀肤）", &ui.params.smooth, 0.0f, 10.0f, "%.1f",
                       false, 0.0f);
                slider("##s_skintex", "质感保留（防塑料假面）", &ui.params.skinTexture, 0.0f, 10.0f,
                       "%.1f", ui.params.smooth <= 0.01f, 6.0f);
                slider("##s_white", "美白", &ui.params.white, 0.0f, 10.0f, "%.1f", false, 0.0f);
                slider("##s_sharp", "清晰锐化", &ui.params.sharpen, 0.0f, 10.0f, "%.1f", false,
                       0.0f);
                slider("##s_ruddy", "红润", &ui.params.ruddy, 0.0f, 10.0f, "%.1f", false, 0.0f);
            }

            const bool detOn = ui.params.darkCircle > 0.01f || ui.params.nasolabial > 0.01f;
            if (accordion("##acc_skin_d", "③ 局部淡纹（去疲态阴影）", &accSkinDetail, detOn)) {
                slider("##s_darkc", "祛黑眼圈", &ui.params.darkCircle, 0.0f, 10.0f, "%.1f", false);
                slider("##s_naso", "淡化法令纹", &ui.params.nasolabial, 0.0f, 10.0f, "%.1f", false);
            }
        } else if (ui.drawer == 1 && ui.beautySubTab == 1) {
            // ---- 美颜 -> 五官整形 (YY-style 7-category dense-warp sculpt + unilateral L/R) ----
            faceStatusPill("默认归零 · 拖动任意滑块自动启用 468 点人脸追踪",
                           "468 点密集网格整形已锁定 · 联动美妆与贴纸");

            FaceWarpParams& sc = ui.params.sculpt;
            auto nz = [](float v) { return std::fabs(v) > 0.004f; };
            const bool catActive[7] = {
                nz(sc.headShrink) || nz(sc.crownHeight) || nz(sc.crownWidth) ||
                    nz(sc.crownWidthL) || nz(sc.crownWidthR) || nz(sc.midFace) ||
                    nz(sc.philtrum) || nz(sc.lowerFace),
                nz(ui.params.slimFace) || nz(sc.vFace) || nz(sc.narrowFace) || nz(sc.cheekbone) ||
                    nz(sc.cheekboneL) || nz(sc.cheekboneR) || nz(sc.jawbone) || nz(sc.jawboneL) ||
                    nz(sc.jawboneR) || nz(ui.params.chin) || nz(ui.params.forehead),
                nz(ui.params.bigEye) || nz(sc.bigEyeL) || nz(sc.bigEyeR) || nz(sc.eyeHeight) ||
                    nz(sc.eyeWidth) || nz(sc.eyeDist) || nz(sc.eyePosY) || nz(sc.innerCorner) ||
                    nz(sc.innerCornerL) || nz(sc.innerCornerR) || nz(sc.outerCorner) ||
                    nz(sc.outerCornerL) || nz(sc.outerCornerR) || nz(sc.eyeTilt) ||
                    nz(sc.lowerLid) || nz(sc.lowerLidL) || nz(sc.lowerLidR),
                nz(ui.params.noseSlim) || nz(sc.noseWing) || nz(sc.noseWingL) ||
                    nz(sc.noseWingR) || nz(sc.noseBridge) || nz(sc.noseTip) ||
                    nz(sc.noseShiftX) || nz(sc.nosePosY),
                nz(sc.mouthSize) || nz(sc.lipPlump) || nz(sc.lipPlumpUpper) ||
                    nz(sc.lipPlumpLower) || nz(ui.params.smile) || nz(sc.mouthTilt) ||
                    nz(sc.mouthShiftX) || nz(sc.mouthPosY),
                nz(sc.browThick) || nz(sc.browLength) || nz(sc.browLengthL) ||
                    nz(sc.browLengthR) || nz(sc.browDist) || nz(sc.browTilt) ||
                    nz(sc.browPosY) || nz(sc.browArch) || nz(sc.browArchL) || nz(sc.browArchR),
                nz(ui.params.brightEye) || nz(ui.params.whitenTeeth) || sc.glassesProtect,
            };

            // 7 horizontal YY-style category tabs (比例 / 脸型 / 眼睛 / 鼻子 / 嘴巴 / 眉毛 / 其他)
            static const char* const kCatNames[7] = {"比例", "脸型", "眼睛", "鼻子",
                                                     "嘴巴", "眉毛", "其他"};
            if (ui.sculptTab < 0 || ui.sculptTab >= 7) ui.sculptTab = 0;
            {
                const float tabW = cdw / 7.0f;
                const float tabH = 28.0f * S;
                for (int c = 0; c < 7; ++c) {
                    const ImVec2 mn(cdx + c * tabW, cy);
                    const ImVec2 mx(mn.x + tabW, mn.y + tabH);
                    char cid[24];
                    std::snprintf(cid, sizeof(cid), "##sctab_%d", c);
                    auto hit = cprobe(cid, mn, mx);
                    const bool sel = (ui.sculptTab == c);
                    drawCentered(cdl, fontSmall_, sel ? 12.2f * S : 11.5f * S, mn, mx,
                                 sel ? colInk : (hit.first ? colInk : colInkDim), kCatNames[c]);
                    if (sel) {
                        cdl->AddRectFilled(ImVec2(mn.x + 8.0f * S, mx.y - 2.5f * S),
                                           ImVec2(mx.x - 8.0f * S, mx.y), colAccent, 1.5f * S);
                    }
                    if (catActive[c]) {
                        cdl->AddCircleFilled(ImVec2(mx.x - 5.0f * S, mn.y + 6.0f * S), 2.5f * S,
                                             JellyU32(theme_.mintB));
                    }
                    if (hit.second) ui.sculptTab = c;
                }
                cdl->AddLine(ImVec2(cdx, cy + tabH), ImVec2(cdx + cdw, cy + tabH), colLine, 1.0f);
                cy += tabH + 10.0f * S;
            }

            // YY-style slider row with crisp numeric capsule, inline 1-click reset button,
            // and optional collapsible unilateral sub-card
            auto yySliderRow = [&](const char* id, const char* label, float* v, float lo, float hi,
                                   float dispScale, bool subIndent, bool* expFlag = nullptr) {
                const float x0 = subIndent ? (cdx + 10.0f * S) : cdx;
                const float w0 = subIndent ? (cdw - 20.0f * S) : cdw;
                const float rowH = subIndent ? 38.0f * S : 42.0f * S;
                const float valBoxW = 34.0f * S;
                const float expBtnW = expFlag ? 18.0f * S : 0.0f;
                const float rightArea = valBoxW + (expFlag ? (expBtnW + 3.0f * S) : 0.0f);

                cdl->AddText(fontBody_, subIndent ? 11.8f * S : 12.4f * S, ImVec2(x0, cy),
                             subIndent ? colInkDim : colInk, label);

                // Value capsule pill (0..100 or -50..+50 integer readout)
                const bool isMod = std::fabs(*v) > 0.004f;
                const int dispVal = (int)std::lround((*v) * dispScale);
                char vbuf[16];
                if (lo < 0.0f && dispVal > 0)
                    std::snprintf(vbuf, sizeof(vbuf), "+%d", dispVal);
                else
                    std::snprintf(vbuf, sizeof(vbuf), "%d", dispVal);
                const ImVec2 vbMin(x0 + w0 - rightArea, cy - 1.0f * S);
                const ImVec2 vbMax(vbMin.x + valBoxW, cy + 16.0f * S);

                // Inline 1-click single-slider reset button (appears only when modified!)
                if (isMod) {
                    const float rbSz = 17.0f * S;
                    const ImVec2 rbMax(vbMin.x - 4.0f * S, cy + 16.0f * S);
                    const ImVec2 rbMin(rbMax.x - rbSz, cy - 1.0f * S);
                    char rid[48];
                    std::snprintf(rid, sizeof(rid), "%s_rst", id);
                    auto rhit = cprobe(rid, rbMin, rbMax);
                    cdl->AddRectFilled(rbMin, rbMax,
                                       rhit.first ? colSelBg : JellyU32(theme_.pillBg), 4.0f * S);
                    if (rhit.first) {
                        cdl->AddRect(rbMin, rbMax, colSelBorder, 4.0f * S, 0, 1.0f);
                        ImGui::SetTooltip("点击单项归零（右键滑块也可归零）");
                    }
                    drawResetIcon(cdl,
                                  ImVec2((rbMin.x + rbMax.x) * 0.5f, (rbMin.y + rbMax.y) * 0.5f),
                                  4.1f * S, rhit.first ? colInk : colInkDim);
                    if (rhit.second) {
                        *v = 0.0f;
                    }
                }

                cdl->AddRectFilled(vbMin, vbMax,
                                   dispVal != 0 ? colSelBg : JellyU32(theme_.pillBg), 4.0f * S);
                drawCentered(cdl, fontSmall_, 10.8f * S, vbMin, vbMax,
                             dispVal != 0 ? colInk : colInkDim, vbuf);

                if (expFlag) {
                    const ImVec2 ebMin(vbMax.x + 3.0f * S, cy - 1.0f * S);
                    const ImVec2 ebMax(x0 + w0, cy + 16.0f * S);
                    char eid[40];
                    std::snprintf(eid, sizeof(eid), "%s_exp", id);
                    auto ehit = cprobe(eid, ebMin, ebMax);
                    cdl->AddRectFilled(ebMin, ebMax,
                                       *expFlag ? colSelBg
                                                : (ehit.first ? JellyU32(theme_.tagBg) : colWhite),
                                       4.0f * S);
                    cdl->AddRect(ebMin, ebMax, *expFlag ? colSelBorder : colLine, 4.0f * S, 0,
                                 1.0f);
                    drawChevron(cdl,
                                ImVec2((ebMin.x + ebMax.x) * 0.5f, (ebMin.y + ebMax.y) * 0.5f),
                                3.0f * S, *expFlag ? colInk : colInkDim, *expFlag);
                    if (ehit.first) ImGui::SetTooltip("展开 / 收起单边精细微调");
                    if (ehit.second) *expFlag = !*expFlag;
                }

                const float trackY = cy + (subIndent ? 23.0f * S : 25.0f * S);
                const float tx0 = x0;
                const float tx1 = x0 + w0;
                ImGui::SetCursorScreenPos(ImVec2(tx0, trackY - 8.0f * S));
                ImGui::InvisibleButton(id, ImVec2(bwmax(1.0f, tx1 - tx0), 17.0f * S));
                const ImGuiID curId = ImGui::GetItemID();
                const bool sHov = ImGui::IsItemHovered();
                const bool sAct = ImGui::IsItemActive();
                if (sHov && ImGui::IsMouseClicked(1)) {
                    *v = 0.0f;
                } else if (sHov && ImGui::IsMouseDoubleClicked(0)) {
                    *v = 0.0f;
                    sliderResetHoldId = curId;
                } else if (sHov && ImGui::GetIO().KeyCtrl &&
                           std::fabs(ImGui::GetIO().MouseWheel) > 0.01f) {
                    *v = bwclamp(*v + (hi - lo) * 0.02f * ImGui::GetIO().MouseWheel, lo, hi);
                    ui.params.muteWarp = false;
                } else if (sAct && sliderResetHoldId != curId) {
                    const float t = bwclamp((ImGui::GetIO().MousePos.x - tx0) / bwmax(1.0f, tx1 - tx0),
                                            0.0f, 1.0f);
                    *v = lo + (hi - lo) * t;
                    ui.params.muteWarp = false;
                }
                const float t = bwclamp((*v - lo) / (hi - lo), 0.0f, 1.0f);
                cdl->AddRectFilled(ImVec2(tx0, trackY - 1.5f * S), ImVec2(tx1, trackY + 1.5f * S),
                                   colLine, 2.0f * S);
                if (lo < 0.0f && hi > 0.0f) {
                    const float tz = (0.0f - lo) / (hi - lo);
                    const float xA = tx0 + (tx1 - tx0) * (t < tz ? t : tz);
                    const float xB = tx0 + (tx1 - tx0) * (t > tz ? t : tz);
                    cdl->AddRectFilled(ImVec2(xA, trackY - 1.5f * S), ImVec2(xB, trackY + 1.5f * S),
                                       colInk, 2.0f * S);
                    // Subtle center zero tick for bidirectional sliders
                    const float zx = tx0 + (tx1 - tx0) * tz;
                    cdl->AddLine(ImVec2(zx, trackY - 4.0f * S), ImVec2(zx, trackY + 4.0f * S),
                                 colLine, 1.0f);
                } else {
                    cdl->AddRectFilled(ImVec2(tx0, trackY - 1.5f * S),
                                       ImVec2(tx0 + (tx1 - tx0) * t, trackY + 1.5f * S), colInk,
                                       2.0f * S);
                }
                const ImVec2 hp(tx0 + (tx1 - tx0) * t, trackY);
                const bool emph = sHov || sAct;
                if (emph) cdl->AddCircleFilled(hp, 8.5f * S, IM_COL32(255, 212, 38, 60), 18);
                const float kr = emph ? 6.4f * S : 5.4f * S;
                cdl->AddCircleFilled(hp, kr, colWhite, 18);
                cdl->AddCircle(hp, kr, emph ? colSelBorder : colInk, 18, emph ? 1.8f : 1.3f);
                cy += rowH;
            };

            auto yyUnilateral = [&](const char* id, const char* lbl, float* mainV, float lo,
                                    float hi, float dispScale, bool* expFlag, const char* subLblA,
                                    float* subA, const char* subLblB, float* subB) {
                yySliderRow(id, lbl, mainV, lo, hi, dispScale, false, expFlag);
                if (*expFlag) {
                    const float boxY0 = cy - 2.0f * S;
                    const float boxH = 38.0f * S * 2.0f + 12.0f * S;
                    cdl->AddRectFilled(ImVec2(cdx, boxY0), ImVec2(cdx + cdw, boxY0 + boxH),
                                       JellyU32(theme_.pillBg), 7.0f * S);
                    cdl->AddRect(ImVec2(cdx, boxY0), ImVec2(cdx + cdw, boxY0 + boxH), colLine,
                                 7.0f * S, 0, 1.0f);
                    cy += 6.0f * S;
                    char sidA[40], sidB[40];
                    std::snprintf(sidA, sizeof(sidA), "%s_a", id);
                    std::snprintf(sidB, sizeof(sidB), "%s_b", id);
                    yySliderRow(sidA, subLblA, subA, -1.0f, 1.0f, 50.0f, true);
                    yySliderRow(sidB, subLblB, subB, -1.0f, 1.0f, 50.0f, true);
                    cy += 10.0f * S;
                }
            };

            // Persistent expand states for unilateral sub-cards
            static bool expCrownW = false, expCheek = false, expJaw = false;
            static bool expBigEye = false, expInC = false, expOutC = false, expLowL = false;
            static bool expNWing = false, expLipP = false, expBLen = false, expBArch = false;

            if (ui.sculptTab == 0) {
                // 0: 比例
                yySliderRow("##sc_hs", "头包脸（发量蓬松显脸小）", &sc.headShrink, 0.0f, 1.0f,
                            100.0f, false);
                yySliderRow("##sc_ch", "高颅顶", &sc.crownHeight, -1.0f, 1.0f, 50.0f, false);
                yyUnilateral("##sc_cw", "宽颅顶", &sc.crownWidth, -1.0f, 1.0f, 50.0f, &expCrownW,
                             "宽颅顶 - 左边", &sc.crownWidthL, "宽颅顶 - 右边", &sc.crownWidthR);
                yySliderRow("##sc_mf", "中庭比例（短 / 长）", &sc.midFace, -1.0f, 1.0f, 50.0f,
                            false);
                yySliderRow("##sc_ph", "人中（短 / 长）", &sc.philtrum, -1.0f, 1.0f, 50.0f, false);
                yySliderRow("##sc_lf", "下庭比例（短 / 长）", &sc.lowerFace, -1.0f, 1.0f, 50.0f,
                            false);
            } else if (ui.sculptTab == 1) {
                // 1: 脸型
                yySliderRow("##sc_sl", "自然瘦脸", &ui.params.slimFace, 0.0f, 10.0f, 10.0f, false);
                yySliderRow("##sc_vf", "V 脸塑形", &sc.vFace, 0.0f, 1.0f, 100.0f, false);
                yySliderRow("##sc_nf", "窄脸", &sc.narrowFace, 0.0f, 1.0f, 100.0f, false);
                yyUnilateral("##sc_ck", "瘦颧骨", &sc.cheekbone, -1.0f, 1.0f, 50.0f, &expCheek,
                             "瘦颧骨 - 左边", &sc.cheekboneL, "瘦颧骨 - 右边", &sc.cheekboneR);
                yyUnilateral("##sc_jw", "瘦下颌骨", &sc.jawbone, -1.0f, 1.0f, 50.0f, &expJaw,
                             "瘦下颌骨 - 左边", &sc.jawboneL, "瘦下颌骨 - 右边", &sc.jawboneR);
                yySliderRow("##sc_cn", "下巴（短 / 长）", &ui.params.chin, -5.0f, 5.0f, 10.0f,
                            false);
                yySliderRow("##sc_fh", "发际线 / 额头（低 / 高）", &ui.params.forehead, -5.0f,
                            5.0f, 10.0f, false);
            } else if (ui.sculptTab == 2) {
                // 2: 眼睛
                yyUnilateral("##sc_be", "大眼", &ui.params.bigEye, 0.0f, 10.0f, 10.0f, &expBigEye,
                             "大眼 - 左边微调", &sc.bigEyeL, "大眼 - 右边微调", &sc.bigEyeR);
                yySliderRow("##sc_eh", "眼高", &sc.eyeHeight, -1.0f, 1.0f, 50.0f, false);
                yySliderRow("##sc_ew", "眼宽", &sc.eyeWidth, -1.0f, 1.0f, 50.0f, false);
                yySliderRow("##sc_ed", "眼距（窄 / 宽）", &sc.eyeDist, -1.0f, 1.0f, 50.0f, false);
                yySliderRow("##sc_ep", "眼位（低 / 高）", &sc.eyePosY, -1.0f, 1.0f, 50.0f, false);
                yyUnilateral("##sc_ic", "内眼角", &sc.innerCorner, -1.0f, 1.0f, 50.0f, &expInC,
                             "内眼角 - 左边", &sc.innerCornerL, "内眼角 - 右边", &sc.innerCornerR);
                yyUnilateral("##sc_oc", "外眼角", &sc.outerCorner, -1.0f, 1.0f, 50.0f, &expOutC,
                             "外眼角 - 左边", &sc.outerCornerL, "外眼角 - 右边", &sc.outerCornerR);
                yySliderRow("##sc_et", "眼倾斜（下垂 / 上扬）", &sc.eyeTilt, -1.0f, 1.0f, 50.0f,
                            false);
                yyUnilateral("##sc_ll", "眼睑下至", &sc.lowerLid, -1.0f, 1.0f, 50.0f, &expLowL,
                             "眼睑下至 - 左边", &sc.lowerLidL, "眼睑下至 - 右边", &sc.lowerLidR);
            } else if (ui.sculptTab == 3) {
                // 3: 鼻子
                yySliderRow("##sc_ns", "瘦鼻", &ui.params.noseSlim, 0.0f, 10.0f, 10.0f, false);
                yyUnilateral("##sc_nw", "瘦鼻翼", &sc.noseWing, -1.0f, 1.0f, 50.0f, &expNWing,
                             "瘦鼻翼 - 左边", &sc.noseWingL, "瘦鼻翼 - 右边", &sc.noseWingR);
                yySliderRow("##sc_nb", "窄鼻梁", &sc.noseBridge, -1.0f, 1.0f, 50.0f, false);
                yySliderRow("##sc_nt", "鼻尖精致", &sc.noseTip, -1.0f, 1.0f, 50.0f, false);
                yySliderRow("##sc_nx", "正鼻（左 / 右纠偏）", &sc.noseShiftX, -1.0f, 1.0f, 50.0f,
                            false);
                yySliderRow("##sc_ny", "鼻位（长 / 短）", &sc.nosePosY, -1.0f, 1.0f, 50.0f, false);
            } else if (ui.sculptTab == 4) {
                // 4: 嘴巴
                yySliderRow("##sc_ms", "嘴巴大小", &sc.mouthSize, -1.0f, 1.0f, 50.0f, false);
                yyUnilateral("##sc_lp", "丰唇", &sc.lipPlump, -1.0f, 1.0f, 50.0f, &expLipP,
                             "丰唇 - 上唇", &sc.lipPlumpUpper, "丰唇 - 下唇", &sc.lipPlumpLower);
                yySliderRow("##sc_sm", "微笑唇", &ui.params.smile, 0.0f, 10.0f, 10.0f, false);
                yySliderRow("##sc_mt", "嘴倾斜", &sc.mouthTilt, -1.0f, 1.0f, 50.0f, false);
                yySliderRow("##sc_mx", "嘴平移（左 / 右）", &sc.mouthShiftX, -1.0f, 1.0f, 50.0f,
                            false);
                yySliderRow("##sc_my", "嘴位（下 / 上）", &sc.mouthPosY, -1.0f, 1.0f, 50.0f, false);
            } else if (ui.sculptTab == 5) {
                // 5: 眉毛
                yySliderRow("##sc_bt", "眉粗", &sc.browThick, -1.0f, 1.0f, 50.0f, false);
                yyUnilateral("##sc_bl", "眉长", &sc.browLength, -1.0f, 1.0f, 50.0f, &expBLen,
                             "眉长 - 左边", &sc.browLengthL, "眉长 - 右边", &sc.browLengthR);
                yySliderRow("##sc_bd", "眉距（近 / 远）", &sc.browDist, -1.0f, 1.0f, 50.0f, false);
                yySliderRow("##sc_bi", "眉倾斜", &sc.browTilt, -1.0f, 1.0f, 50.0f, false);
                yySliderRow("##sc_bp", "眉位（低 / 高）", &sc.browPosY, -1.0f, 1.0f, 50.0f, false);
                yyUnilateral("##sc_ba", "眉峰", &sc.browArch, -1.0f, 1.0f, 50.0f, &expBArch,
                             "眉峰 - 左边", &sc.browArchL, "眉峰 - 右边", &sc.browArchR);
            } else {
                // 6: 其他 (亮眼 / 美牙 / 眼镜防畸变保护开关)
                yySliderRow("##sc_o_be", "亮眼提神", &ui.params.brightEye, 0.0f, 10.0f, 10.0f,
                            false);
                yySliderRow("##sc_o_wt", "牙齿美白", &ui.params.whitenTeeth, 0.0f, 10.0f, 10.0f,
                            false);

                cy += 4.0f * S;
                const ImVec2 gMin(cdx, cy);
                const ImVec2 gMax(cdx + cdw, cy + 44.0f * S);
                auto ghit = cprobe("##sc_glasses", gMin, gMax);
                const bool gOn = sc.glassesProtect;
                cdl->AddRectFilled(gMin, gMax, gOn ? colSelBg : colWhite, 8.0f * S);
                cdl->AddRect(gMin, gMax, gOn ? colSelBorder : (ghit.first ? colInkDim : colLine),
                             8.0f * S, 0, gOn ? 1.5f : 1.0f);
                cdl->AddCircleFilled(ImVec2(gMin.x + 14.0f * S, gMin.y + 16.0f * S), 4.5f * S,
                                     gOn ? JellyU32(theme_.mintB) : colLine);
                cdl->AddText(fontBody_, 12.5f * S, ImVec2(gMin.x + 26.0f * S, gMin.y + 8.0f * S),
                             colInk, gOn ? "戴眼镜防畸变保护（已开启）" : "戴眼镜防畸变保护");
                cdl->AddText(fontSmall_, 10.8f * S, ImVec2(gMin.x + 26.0f * S, gMin.y + 26.0f * S),
                             colInkDim, "开启后收敛眼周与颧骨外缘半径，防止镜框弯曲");
                if (ghit.second) sc.glassesProtect = !sc.glassesProtect;
                cy += 52.0f * S;
            }
            cdl->AddText(fontSmall_, 10.6f * S, ImVec2(cdx, cy + 2.0f * S), colInkDim,
                         "点数值旁复位图标或右键滑块单项归零 · Ctrl+滚轮微调");
            cy += 20.0f * S;
            const bool anySculptOn =
                catActive[0] || catActive[1] || catActive[2] || catActive[3] || catActive[4] ||
                catActive[5];
            if (anySculptOn) {
                const ImVec2 aMin(cdx, cy + 2.0f * S);
                const ImVec2 aMax(cdx + cdw, cy + 28.0f * S);
                auto ahit = cprobe("##sc_reset_all", aMin, aMax);
                cdl->AddRectFilled(aMin, aMax, ahit.first ? JellyU32(theme_.tagBg) : colWhite,
                                   6.0f * S);
                cdl->AddRect(aMin, aMax, ahit.first ? colInkDim : colLine, 6.0f * S, 0, 1.0f);
                drawCentered(cdl, fontSmall_, 11.5f * S, aMin, aMax, colInkDim,
                             "全部五官整形归零");
                if (ahit.second) {
                    ui.params.slimFace = ui.params.bigEye = ui.params.noseSlim = ui.params.chin =
                        ui.params.smile = ui.params.forehead = 0.0f;
                    const bool keepG = ui.params.sculpt.glassesProtect;
                    ui.params.sculpt = FaceWarpParams{};
                    ui.params.sculpt.glassesProtect = keepG;
                    ui.params.muteWarp = false;
                }
                cy += 34.0f * S;
            }
        } else if (ui.drawer == 2) {
            // ---- 美妆 (Dedicated 1st-level drawer: 一键风格妆容 + 唇颊 + 眼眉与美牙) ----
            faceStatusPill("选择妆容或拖动滑块自动启用人脸追踪",
                           "人脸追踪已锁定 · 精准唇形与肤色门控中");

            sectionHdr("① 一键风格妆容");
            {
                const float gGap = 6.0f * S;
                const float mH = 30.0f * S;
                // Row 1: 4 styles (2x2), Row 2: 一键卸妆
                const float mW = (cdw - gGap) * 0.5f;
                for (int i = 1; i <= 4; ++i) {
                    const int col = (i - 1) % 2, row = (i - 1) / 2;
                    const ImVec2 mn(cdx + col * (mW + gGap), cy + row * (mH + gGap));
                    const ImVec2 mx(mn.x + mW, mn.y + mH);
                    char id[24];
                    std::snprintf(id, sizeof(id), "##mkpre%d", i);
                    auto hit = cprobe(id, mn, mx);
                    cdl->AddRectFilled(mn, mx, hit.first ? colSelBg : colWhite, 7.0f * S);
                    cdl->AddRect(mn, mx, hit.first ? colSelBorder : colLine, 7.0f * S, 0, 1.0f);
                    const char* nm = MakeupPresetNameZh(i);
                    drawCentered(cdl, fontBody_, 12.5f * S, mn, mx, colInk, nm);
                    if (hit.second) ApplyMakeupPreset(i, ui.params);
                }
                cy += 2 * (mH + gGap);
                const ImVec2 cMin(cdx, cy);
                const ImVec2 cMax(cdx + cdw, cy + 28.0f * S);
                auto chit = cprobe("##mkpre0", cMin, cMax);
                cdl->AddRectFilled(cMin, cMax, chit.first ? JellyU32(theme_.tagBg) : colWhite,
                                   6.0f * S);
                cdl->AddRect(cMin, cMax, chit.first ? colInkDim : colLine, 6.0f * S, 0, 1.0f);
                drawCentered(cdl, fontSmall_, 12.0f * S, cMin, cMax, colInkDim,
                             MakeupPresetNameZh(0));
                if (chit.second) ApplyMakeupPreset(0, ui.params);
                cy += 36.0f * S;
            }

            const bool lcOn = ui.params.lipstick > 0.01f || ui.params.blusher > 0.01f;
            if (accordion("##acc_mklc", "② 唇妆与腮红", &accMkLipCheek, lcOn)) {
                slider("##s_lip", "口红浓度", &ui.params.lipstick, 0.0f, 10.0f, "%.1f", false);
                const float gGap = 7.0f * S;
                const float cW = (cdw - gGap) * 0.5f;
                const float cH = 30.0f * S;
                for (int i = 0; i < kLipShadeCount; ++i) {
                    const int col = i % 2, row = i / 2;
                    const ImVec2 mn(cdx + col * (cW + gGap), cy + row * (cH + gGap));
                    const ImVec2 mx(mn.x + cW, mn.y + cH);
                    char id[24];
                    std::snprintf(id, sizeof(id), "##lipc%d", i);
                    auto hit = cprobe(id, mn, mx);
                    const bool sel = (ui.params.lipstickColor == i);
                    cdl->AddRectFilled(mn, mx, sel ? colSelBg : colWhite, 7.0f * S);
                    cdl->AddRect(mn, mx, sel ? colSelBorder : (hit.first ? colInkDim : colLine),
                                 7.0f * S, 0, sel ? 1.5f : 1.0f);
                    const LipShade& sh = GetLipShade(i);
                    cdl->AddCircleFilled(ImVec2(mn.x + 13.0f * S, (mn.y + mx.y) * 0.5f), 5.0f * S,
                                         IM_COL32((int)(sh.r * 255), (int)(sh.g * 255),
                                                  (int)(sh.b * 255), 255));
                    cdl->AddText(fontBody_, 12.0f * S, ImVec2(mn.x + 24.0f * S, mn.y + 7.5f * S),
                                 sel ? colInk : colInkDim, sh.nameZh);
                    if (hit.second) {
                        ui.params.lipstickColor = i;
                        if (ui.params.lipstick < 0.5f) ui.params.lipstick = 4.0f;
                    }
                }
                cy += ((kLipShadeCount + 1) / 2) * (cH + gGap) + 8.0f * S;

                slider("##s_blush", "腮红浓度", &ui.params.blusher, 0.0f, 10.0f, "%.1f", false);
                const float bGap = 6.0f * S;
                const float bW = (cdw - bGap * 2.0f) / 3.0f;
                const float bH = 28.0f * S;
                for (int i = 0; i < kBlushStyleCount; ++i) {
                    const ImVec2 mn(cdx + i * (bW + bGap), cy);
                    const ImVec2 mx(mn.x + bW, mn.y + bH);
                    char id[24];
                    std::snprintf(id, sizeof(id), "##blst%d", i);
                    auto hit = cprobe(id, mn, mx);
                    const bool sel = (ui.params.blusherStyle == i);
                    cdl->AddRectFilled(mn, mx, sel ? colSelBg : colWhite, 6.0f * S);
                    cdl->AddRect(mn, mx, sel ? colSelBorder : (hit.first ? colInkDim : colLine),
                                 6.0f * S, 0, sel ? 1.5f : 1.0f);
                    const char* nm = BlushStyleNameZh(i);
                    drawCentered(cdl, fontSmall_, 11.5f * S, mn, mx, sel ? colInk : colInkDim, nm);
                    if (hit.second) {
                        ui.params.blusherStyle = i;
                        if (ui.params.blusher < 0.5f) ui.params.blusher = 4.0f;
                    }
                }
                cy += bH + 12.0f * S;
            }

            const bool etOn = ui.params.eyeshadow > 0.01f || ui.params.eyebrow > 0.01f ||
                              ui.params.brightEye > 0.01f || ui.params.whitenTeeth > 0.01f;
            if (accordion("##acc_mket", "③ 眼影、画眉与美牙", &accMkEyeTeeth, etOn)) {
                slider("##s_eshadow", "自然眼影", &ui.params.eyeshadow, 0.0f, 10.0f, "%.1f", false);
                const float eGap = 7.0f * S;
                const float eW = (cdw - eGap) * 0.5f;
                const float eH = 28.0f * S;
                for (int i = 0; i < kEyeshadowShadeCount; ++i) {
                    const int col = i % 2, row = i / 2;
                    const ImVec2 mn(cdx + col * (eW + eGap), cy + row * (eH + eGap));
                    const ImVec2 mx(mn.x + eW, mn.y + eH);
                    char id[24];
                    std::snprintf(id, sizeof(id), "##eshc%d", i);
                    auto hit = cprobe(id, mn, mx);
                    const bool sel = (ui.params.eyeshadowColor == i);
                    cdl->AddRectFilled(mn, mx, sel ? colSelBg : colWhite, 6.0f * S);
                    cdl->AddRect(mn, mx, sel ? colSelBorder : (hit.first ? colInkDim : colLine),
                                 6.0f * S, 0, sel ? 1.5f : 1.0f);
                    const LipShade& sh = GetEyeshadowShade(i);
                    cdl->AddCircleFilled(ImVec2(mn.x + 13.0f * S, (mn.y + mx.y) * 0.5f), 4.8f * S,
                                         IM_COL32((int)(sh.r * 255), (int)(sh.g * 255),
                                                  (int)(sh.b * 255), 255));
                    cdl->AddText(fontSmall_, 12.0f * S, ImVec2(mn.x + 24.0f * S, mn.y + 7.0f * S),
                                 sel ? colInk : colInkDim, sh.nameZh);
                    if (hit.second) {
                        ui.params.eyeshadowColor = i;
                        if (ui.params.eyeshadow < 0.5f) ui.params.eyeshadow = 3.5f;
                    }
                }
                cy += 2 * (eH + eGap) + 8.0f * S;

                slider("##s_brow", "自然画眉", &ui.params.eyebrow, 0.0f, 10.0f, "%.1f", false);
                slider("##s_beye", "亮眼提神", &ui.params.brightEye, 0.0f, 10.0f, "%.1f", false);
                slider("##s_teeth", "牙齿美白", &ui.params.whitenTeeth, 0.0f, 10.0f, "%.1f", false);
            }
        } else if (ui.drawer == 3 && ui.colorSubTab == 0) {
            // ---- 滤镜 -> 风格与 LUT ----
            slider("##s_tonestr", "风格强度", &ui.params.toneStrength, 0.0f, 10.0f, "%.1f",
                   ui.params.toneStyle == 0);

            sectionHdr("内置人像滤镜（10 套）");
            static const ImU32 kSwatches[kToneStyleCount] = {
                IM_COL32(209, 213, 219, 255), IM_COL32(191, 219, 254, 255),
                IM_COL32(251, 207, 232, 255), IM_COL32(156, 163, 175, 255),
                IM_COL32(254, 243, 199, 255), IM_COL32(186, 230, 253, 255),
                IM_COL32(254, 215, 170, 255), IM_COL32(199, 210, 254, 255),
                IM_COL32(217, 179, 130, 255), IM_COL32(167, 243, 208, 255),
            };
            const float gGap = 7.0f * S;
            const float cW = (cdw - gGap) * 0.5f;
            const float cH = 32.0f * S;
            for (int i = 0; i < kToneStyleCount; ++i) {
                const int col = i % 2, row = i / 2;
                const ImVec2 mn(cdx + col * (cW + gGap), cy + row * (cH + gGap));
                const ImVec2 mx(mn.x + cW, mn.y + cH);
                char id[32];
                std::snprintf(id, sizeof(id), "##tone%d", i);
                auto hit = cprobe(id, mn, mx);
                const bool sel = (ui.params.toneStyle == i);
                cdl->AddRectFilled(mn, mx, sel ? colSelBg : colWhite, 7.0f * S);
                cdl->AddRect(mn, mx, sel ? colSelBorder : (hit.first ? colInkDim : colLine),
                             7.0f * S, 0, sel ? 1.5f : 1.0f);
                cdl->AddCircleFilled(ImVec2(mn.x + 13.0f * S, (mn.y + mx.y) * 0.5f), 5.0f * S,
                                     kSwatches[i]);
                cdl->AddCircle(ImVec2(mn.x + 13.0f * S, (mn.y + mx.y) * 0.5f), 5.0f * S,
                               IM_COL32(0, 0, 0, 35), 16, 1.0f);
                cdl->AddText(fontBody_, 12.0f * S, ImVec2(mn.x + 24.0f * S, mn.y + 8.5f * S),
                             sel ? colInk : colInkDim, ToneStyleNameZh(i));
                if (hit.second) {
                    ui.params.toneStyle = i;
                    if (i != 0 && ui.params.toneStrength < 1.0f) ui.params.toneStrength = 6.0f;
                    if (i == 0) ui.params.toneStrength = 0.0f;
                }
            }
            cy += ((kToneStyleCount + 1) / 2) * (cH + gGap) + 10.0f * S;

            cdl->AddLine(ImVec2(cdx, cy), ImVec2(cdx + cdw, cy), colLine, 1.0f);
            cy += 10.0f * S;
            cdl->AddText(fontSmall_, 11.5f * S, ImVec2(cdx, cy + 3.0f * S), colInkDim,
                         "自定义 .cube 3D LUT");
            {
                const float impW = 52.0f * S;
                const float refW = 40.0f * S;
                const ImVec2 impMin(cdx + cdw - impW, cy);
                const ImVec2 impMax(cdx + cdw, cy + 22.0f * S);
                auto ihit = cprobe("##lut_imp", impMin, impMax);
                cdl->AddRectFilled(impMin, impMax, ihit.first ? JellyU32(theme_.tagBg) : colWhite,
                                   5.0f * S);
                cdl->AddRect(impMin, impMax, ihit.first ? colInkDim : colLine, 5.0f * S, 0, 1.0f);
                drawCentered(cdl, fontSmall_, 11.5f * S, impMin, impMax, colInk, "导入…");
                if (ihit.second) ui.lutImportRequested = true;

                const ImVec2 refMin(impMin.x - refW - 6.0f * S, cy);
                const ImVec2 refMax(impMin.x - 6.0f * S, cy + 22.0f * S);
                auto rhit = cprobe("##lut_ref", refMin, refMax);
                cdl->AddRectFilled(refMin, refMax, rhit.first ? JellyU32(theme_.tagBg) : colWhite,
                                   5.0f * S);
                cdl->AddRect(refMin, refMax, rhit.first ? colInkDim : colLine, 5.0f * S, 0, 1.0f);
                drawCentered(cdl, fontSmall_, 11.5f * S, refMin, refMax, colInkDim, "刷新");
                if (rhit.second) ui.lutRefreshRequested = true;
            }
            cy += 28.0f * S;
            slider("##s_lutstr", "LUT 强度", &ui.params.lutStrength, 0.0f, 10.0f, "%.1f",
                   ui.params.lutPath.empty());
            {
                const ImVec2 mn(cdx, cy);
                const ImVec2 mx(cdx + cdw, cy + 28.0f * S);
                auto hit = cprobe("##lut_none", mn, mx);
                const bool sel = ui.params.lutPath.empty();
                cdl->AddRectFilled(mn, mx, sel ? colSelBg : colWhite, 6.0f * S);
                cdl->AddRect(mn, mx, sel ? colSelBorder : (hit.first ? colInkDim : colLine),
                             6.0f * S, 0, sel ? 1.5f : 1.0f);
                cdl->AddText(fontBody_, 12.0f * S, ImVec2(mn.x + 10.0f * S, mn.y + 6.5f * S),
                             sel ? colInk : colInkDim, "不使用外部 LUT");
                if (hit.second) {
                    ui.params.lutPath.clear();
                    ui.params.lutStrength = 0.0f;
                }
                cy += 34.0f * S;
            }
            bool activeListed = ui.params.lutPath.empty();
            for (size_t i = 0; i < ui.luts.size(); ++i) {
                const LutEntry& e = ui.luts[i];
                const bool sel = (ui.params.lutPath == e.fullPath);
                if (sel) activeListed = true;
                const ImVec2 mn(cdx, cy);
                const ImVec2 mx(cdx + cdw, cy + 28.0f * S);
                char lid[32];
                std::snprintf(lid, sizeof(lid), "##lut_%zu", i);
                auto hit = cprobe(lid, mn, mx);
                cdl->AddRectFilled(mn, mx, sel ? colSelBg : colWhite, 6.0f * S);
                cdl->AddRect(mn, mx, sel ? colSelBorder : (hit.first ? colInkDim : colLine),
                             6.0f * S, 0, sel ? 1.5f : 1.0f);
                cdl->AddText(fontBody_, 12.0f * S, ImVec2(mn.x + 10.0f * S, mn.y + 6.5f * S),
                             sel ? colInk : colInkDim, e.name.c_str());
                if (hit.second) {
                    ui.params.lutPath = e.fullPath;
                    if (ui.params.lutStrength < 1.0f) ui.params.lutStrength = 6.0f;
                }
                cy += 34.0f * S;
            }
            if (!activeListed && !ui.params.lutPath.empty()) {
                std::string label = ui.params.lutPath;
                const size_t slash = label.find_last_of("\\/");
                if (slash != std::string::npos) label = label.substr(slash + 1);
                const ImVec2 mn(cdx, cy);
                const ImVec2 mx(cdx + cdw, cy + 28.0f * S);
                cdl->AddRectFilled(mn, mx, colSelBg, 6.0f * S);
                cdl->AddRect(mn, mx, colSelBorder, 6.0f * S, 0, 1.5f);
                cdl->AddText(fontBody_, 12.0f * S, ImVec2(mn.x + 10.0f * S, mn.y + 6.5f * S),
                             colInk, label.c_str());
                cy += 34.0f * S;
            }
        } else if (ui.drawer == 3 && ui.colorSubTab == 1) {
            // ---- 滤镜 -> 专业调色 (Accordion: 光影补光 / 色彩校准) ----
            const bool ltOn = ui.params.shadowLift > 0.01f || ui.params.highlightRoll > 0.01f ||
                              ui.params.faceLight > 0.01f || ui.params.softGlow > 0.01f ||
                              std::fabs(ui.params.brightness) > 0.01f;
            if (accordion("##acc_clt", "① 光影补光", &accColLight, ltOn)) {
                slider("##s_shadow", "阴影补光", &ui.params.shadowLift, 0.0f, 10.0f, "%.1f", false);
                slider("##s_hiroll", "高光抑制（压白板）", &ui.params.highlightRoll, 0.0f, 10.0f,
                       "%.1f", false);
                slider("##s_facelt", "虚拟补光灯", &ui.params.faceLight, 0.0f, 10.0f, "%.1f", false);
                slider("##s_glow", "柔光美肤", &ui.params.softGlow, 0.0f, 10.0f, "%.1f", false);
                slider("##s_bright", "曝光亮度", &ui.params.brightness, -1.0f, 1.0f, "%.2f", false);
            }
            const bool tnOn = std::fabs(ui.params.contrast) > 0.01f ||
                              std::fabs(ui.params.vibrance) > 0.01f ||
                              std::fabs(ui.params.warmth) > 0.01f ||
                              std::fabs(ui.params.tint) > 0.01f;
            if (accordion("##acc_ctn", "② 色彩校准", &accColTone, tnOn)) {
                slider("##s_contrast", "对比度", &ui.params.contrast, -5.0f, 5.0f, "%.1f", false);
                slider("##s_vibrance", "自然饱和度", &ui.params.vibrance, -5.0f, 5.0f, "%.1f", false);
                slider("##s_warm", "色温（冷↔暖）", &ui.params.warmth, -5.0f, 5.0f, "%.1f", false);
                slider("##s_tint", "色调（绿↔粉）", &ui.params.tint, -5.0f, 5.0f, "%.1f", false);
            }
        } else if (ui.drawer == 7 && ui.frameSubTab == 0) {
            // ---- 画面 -> 构图: zoom / pan / flip / rotate / 4:3 / 9:16 / preview grid ----
            sectionHdr("数字变焦与移位");
            slider("##s_zoom", "画面缩放", &ui.params.zoom, 1.0f, 2.0f, "%.2fx", false, 1.0f);
            const bool canPan = ui.params.zoom > 1.01f;
            slider("##s_panx", "左右移位", &ui.params.panX, -1.0f, 1.0f, "%.2f", !canPan, 0.0f);
            slider("##s_pany", "上下移位", &ui.params.panY, -1.0f, 1.0f, "%.2f", !canPan, 0.0f);

            cy += 4.0f * S;
            cdl->AddLine(ImVec2(cdx, cy), ImVec2(cdx + cdw, cy), colLine, 1.0f);
            cy += 12.0f * S;

            sectionHdr("旋转方向");
            const char* rotLabels[4] = {"0°", "90°", "180°", "270°"};
            const float rGap = 6.0f * S;
            const float rW = (cdw - rGap * 3.0f) * 0.25f;
            const float rH = 30.0f * S;
            for (int r = 0; r < 4; ++r) {
                const ImVec2 mn(cdx + r * (rW + rGap), cy);
                const ImVec2 mx(mn.x + rW, mn.y + rH);
                char rid[24];
                std::snprintf(rid, sizeof(rid), "##rot%d", r);
                auto hit = cprobe(rid, mn, mx);
                const bool sel = ((ui.params.rotation & 3) == r);
                cdl->AddRectFilled(mn, mx, sel ? colSelBg : colWhite, 6.0f * S);
                cdl->AddRect(mn, mx, sel ? colSelBorder : (hit.first ? colInkDim : colLine),
                             6.0f * S, 0, sel ? 1.5f : 1.0f);
                drawCentered(cdl, fontSmall_, 12.0f * S, mn, mx, sel ? colInk : colInkDim,
                             rotLabels[r]);
                if (hit.second) ui.params.rotation = r;
            }
            cy += rH + 14.0f * S;

            sectionHdr("画幅与辅助");
            auto toggleTile = [&](const char* id, const char* lbl, bool* flag, int col, int row) {
                const float gap2 = 8.0f * S;
                const float tw2 = (cdw - gap2) * 0.5f;
                const float th2 = 34.0f * S;
                const ImVec2 mn(cdx + col * (tw2 + gap2), cy + row * (th2 + gap2));
                const ImVec2 mx(mn.x + tw2, mn.y + th2);
                auto hit = cprobe(id, mn, mx);
                const bool on = *flag;
                cdl->AddRectFilled(mn, mx, on ? colSelBg : colWhite, 7.0f * S);
                cdl->AddRect(mn, mx, on ? colSelBorder : (hit.first ? colInkDim : colLine),
                             7.0f * S, 0, on ? 1.5f : 1.0f);
                drawCentered(cdl, fontBody_, 12.5f * S, mn, mx, on ? colInk : colInkDim, lbl);
                if (hit.second) *flag = !*flag;
            };
            toggleTile("##tg_mir", "水平镜像", &ui.params.mirror, 0, 0);
            toggleTile("##tg_flv", "垂直翻转", &ui.params.flipV, 1, 0);
            const bool old43 = ui.params.crop43;
            const bool old916 = ui.params.portrait916;
            toggleTile("##tg_43", "4:3 课堂画幅", &ui.params.crop43, 0, 1);
            toggleTile("##tg_916", "9:16 竖屏直播", &ui.params.portrait916, 1, 1);
            if (ui.params.crop43 && !old43) ui.params.portrait916 = false;
            if (ui.params.portrait916 && !old916) ui.params.crop43 = false;
            toggleTile("##tg_grd", "九宫格参考线", &ui.showGrid, 0, 2);
            cy += 3 * (34.0f * S + 8.0f * S) + 4.0f * S;
            if (ui.params.portrait916) {
                sectionHdr("9:16 竖屏推流输出模式");
                const char* pModes[2] = {"原生竖屏 1080x1920", "16:9 兼容黑边"};
                const float pmGap = 6.0f * S;
                const float pmW = (cdw - pmGap) * 0.5f;
                const float pmH = 30.0f * S;
                for (int pm = 0; pm < 2; ++pm) {
                    const ImVec2 mn(cdx + pm * (pmW + pmGap), cy);
                    const ImVec2 mx(mn.x + pmW, mn.y + pmH);
                    char pmid[24];
                    std::snprintf(pmid, sizeof(pmid), "##pmode_%d", pm);
                    auto hit = cprobe(pmid, mn, mx);
                    const bool sel = (pm == 0) ? ui.params.portraitNative : !ui.params.portraitNative;
                    cdl->AddRectFilled(mn, mx, sel ? colSelBg : colWhite, 6.0f * S);
                    cdl->AddRect(mn, mx, sel ? colSelBorder : (hit.first ? colInkDim : colLine),
                                 6.0f * S, 0, sel ? 1.5f : 1.0f);
                    drawCentered(cdl, fontSmall_, 11.2f * S, mn, mx, sel ? colInk : colInkDim,
                                 pModes[pm]);
                    if (hit.second) ui.params.portraitNative = (pm == 0);
                }
                cy += pmH + 8.0f * S;
                cdl->AddText(fontSmall_, 11.0f * S, ImVec2(cdx, cy), colInkDim,
                             ui.params.portraitNative
                                 ? "抖音/视频号/OBS 推荐原生竖屏，满像素无黑边。"
                                 : "兼容仅支持 16:9 的老旧会议/授课软件。");
                cy += 18.0f * S;
            }
            cdl->AddText(fontSmall_, 11.0f * S, ImVec2(cdx, cy), colInkDim,
                         "提示：九宫格仅显示在预览区，不会推流给授课软件。");
            cy += 20.0f * S;
        } else if (ui.drawer == 7 && ui.frameSubTab == 1) {
            // ---- 画面 -> 边框与水印: 6 HD broadcast frames (2-col thumbnails) + corner Logo ----
            cdl->AddText(fontSmall_, 11.5f * S, ImVec2(cdx, cy + 3.0f * S), colInkDim,
                         "演播室边框 & 机构 Logo 水印");
            {
                const float impW = 56.0f * S;
                const float refW = 42.0f * S;
                const ImVec2 impMin(cdx + cdw - impW, cy);
                const ImVec2 impMax(cdx + cdw, cy + 22.0f * S);
                auto ihit = cprobe("##ov_imp", impMin, impMax);
                cdl->AddRectFilled(impMin, impMax, ihit.first ? JellyU32(theme_.tagBg) : colWhite,
                                   5.0f * S);
                cdl->AddRect(impMin, impMax, ihit.first ? colInkDim : colLine, 5.0f * S, 0, 1.0f);
                drawCentered(cdl, fontSmall_, 11.5f * S, impMin, impMax, colInk, "导入…");
                if (ihit.first) ImGui::SetTooltip("导入自定义透明 PNG 边框或机构 Logo 水印");
                if (ihit.second) ui.overlayImportRequested = true;

                const ImVec2 refMin(impMin.x - refW - 6.0f * S, cy);
                const ImVec2 refMax(impMin.x - 6.0f * S, cy + 22.0f * S);
                auto rhit = cprobe("##ov_ref", refMin, refMax);
                cdl->AddRectFilled(refMin, refMax, rhit.first ? JellyU32(theme_.tagBg) : colWhite,
                                   5.0f * S);
                cdl->AddRect(refMin, refMax, rhit.first ? colInkDim : colLine, 5.0f * S, 0, 1.0f);
                drawCentered(cdl, fontSmall_, 11.5f * S, refMin, refMax, colInkDim, "刷新");
                if (rhit.second) {
                    ReleaseStickerThumbs();
                    ui.overlayRefreshRequested = true;
                }
            }
            cy += 28.0f * S;

            {
                const ImVec2 mn(cdx, cy);
                const ImVec2 mx(cdx + cdw, cy + 30.0f * S);
                auto hit = cprobe("##ov_none", mn, mx);
                const bool sel = ui.params.overlayPath.empty();
                cdl->AddRectFilled(mn, mx, sel ? colSelBg : colWhite, 6.0f * S);
                cdl->AddRect(mn, mx, sel ? colSelBorder : (hit.first ? colInkDim : colLine),
                             6.0f * S, 0, sel ? 1.5f : 1.0f);
                drawCentered(cdl, fontBody_, 12.5f * S, mn, mx, sel ? colInk : colInkDim,
                             "不使用边框 / 水印");
                if (hit.second) {
                    ui.params.overlayPath.clear();
                    ui.params.overlayOpacity = 0.0f;
                }
                cy += 38.0f * S;
            }

            // 2-column dark-canvas 16:9 thumbnail cards so bright/gold/neon frames pop immediately
            bool ovListed = ui.params.overlayPath.empty();
            const float ovGap = 8.0f * S;
            const float ovW = (cdw - ovGap) * 0.5f;
            const float ovH = 92.0f * S;
            for (size_t i = 0; i < ui.overlays.size(); ++i) {
                const OverlayEntry& e = ui.overlays[i];
                const bool sel = (ui.params.overlayPath == e.fullPath);
                if (sel) ovListed = true;
                const int col = (int)(i % 2);
                const int row = (int)(i / 2);
                const ImVec2 mn(cdx + col * (ovW + ovGap), cy + row * (ovH + ovGap));
                const ImVec2 mx(mn.x + ovW, mn.y + ovH);
                char oid[32];
                std::snprintf(oid, sizeof(oid), "##ov_%zu", i);
                auto hit = cprobe(oid, mn, mx);
                cdl->AddRectFilled(mn, mx, sel ? colSelBg : colWhite, 8.0f * S);
                cdl->AddRect(mn, mx, sel ? colSelBorder : (hit.first ? colInkDim : colLine),
                             8.0f * S, 0, sel ? 1.6f : 1.0f);

                const float pad = 5.0f * S;
                const ImVec2 pMin(mn.x + pad, mn.y + pad);
                const ImVec2 pMax(mx.x - pad, mn.y + 64.0f * S);
                cdl->AddRectFilled(pMin, pMax, IM_COL32(36, 43, 56, 255), 5.0f * S);
                // Subtle portrait silhouette hint inside the dark 16:9 preview box
                const float pcx = (pMin.x + pMax.x) * 0.5f;
                cdl->AddCircleFilled(ImVec2(pcx, pMin.y + 24.0f * S), 10.0f * S,
                                     IM_COL32(68, 79, 98, 180), 16);
                cdl->AddRectFilled(ImVec2(pcx - 16.0f * S, pMin.y + 38.0f * S),
                                   ImVec2(pcx + 16.0f * S, pMax.y - 2.0f * S),
                                   IM_COL32(62, 74, 94, 170), 8.0f * S);

                const StickerThumb* th = GetOrLoadStickerThumb(e.fullPath);
                if (th && th->srv && th->w > 0 && th->h > 0) {
                    const float boxW = bwmax(1.0f, pMax.x - pMin.x);
                    const float boxH = bwmax(1.0f, pMax.y - pMin.y);
                    const float asp = (float)th->w / (float)th->h;
                    float iw = boxW, ih = iw / asp;
                    if (ih > boxH) {
                        ih = boxH;
                        iw = ih * asp;
                    }
                    const ImVec2 iMin((pMin.x + pMax.x - iw) * 0.5f,
                                      (pMin.y + pMax.y - ih) * 0.5f);
                    const ImVec2 iMax(iMin.x + iw, iMin.y + ih);
                    cdl->AddImage((ImTextureID)(intptr_t)th->srv, iMin, iMax);
                }

                if (sel) {
                    const ImVec2 ck(pMax.x - 9.0f * S, pMin.y + 9.0f * S);
                    cdl->AddCircleFilled(ck, 7.0f * S, JellyU32(theme_.mintB), 16);
                    drawCheckmark(cdl, ck, 3.6f * S, colWhite);
                }

                const ImVec2 lMin(mn.x + 4.0f * S, pMax.y + 1.0f * S);
                const ImVec2 lMax(mx.x - 4.0f * S, mx.y - 2.0f * S);
                cdl->PushClipRect(lMin, lMax, true);
                drawCentered(cdl, fontSmall_, 11.0f * S, lMin, lMax, sel ? colInk : colInkDim,
                             e.name.c_str());
                cdl->PopClipRect();

                if (hit.first) ImGui::SetTooltip("%s", e.name.c_str());
                if (hit.second) {
                    ui.params.overlayPath = e.fullPath;
                    ui.params.overlayBlend = 0;  // crisp normal alpha (never washed-out filter look)
                    ui.params.muteOverlay = false;
                    if (ui.params.overlayOpacity < 1.0f) ui.params.overlayOpacity = 9.5f;
                }
            }
            if (!ui.overlays.empty()) {
                const int rows = (int)((ui.overlays.size() + 1) / 2);
                cy += rows * (ovH + ovGap) + 4.0f * S;
            }
            if (!ovListed && !ui.params.overlayPath.empty()) {
                std::string label = ui.params.overlayPath;
                const size_t slash = label.find_last_of("\\/");
                if (slash != std::string::npos) label = label.substr(slash + 1);
                const ImVec2 mn(cdx, cy);
                const ImVec2 mx(cdx + cdw, cy + 30.0f * S);
                cdl->AddRectFilled(mn, mx, colSelBg, 6.0f * S);
                cdl->AddRect(mn, mx, colSelBorder, 6.0f * S, 0, 1.5f);
                drawLeftMid(cdl, fontBody_, 12.5f * S, mn.x + 12.0f * S, mn, mx, colInk,
                            label.c_str());
                cy += 36.0f * S;
            }

            cdl->AddLine(ImVec2(cdx, cy), ImVec2(cdx + cdw, cy), colLine, 1.0f);
            cy += 10.0f * S;

            slider("##s_ovop", "边框 / 水印不透明度", &ui.params.overlayOpacity, 0.0f, 10.0f,
                   "%.1f", ui.params.overlayPath.empty(), 9.5f);

            sectionHdr("摆放位置（全屏边框 / 四角 Logo 水印）");
            const float mGap = 6.0f * S;
            const float mW = (cdw - mGap * 2.0f) / 3.0f;
            const float mH = 28.0f * S;
            for (int m = 0; m < kOverlayModeCount; ++m) {
                const int col = m % 3;
                const int row = m / 3;
                const ImVec2 mn(cdx + col * (mW + mGap), cy + row * (mH + mGap));
                const ImVec2 mx(mn.x + mW, mn.y + mH);
                char mid[24];
                std::snprintf(mid, sizeof(mid), "##ovm%d", m);
                auto hit = cprobe(mid, mn, mx);
                const bool sel = (ui.params.overlayMode == m);
                cdl->AddRectFilled(mn, mx, sel ? colSelBg : colWhite, 6.0f * S);
                cdl->AddRect(mn, mx, sel ? colSelBorder : (hit.first ? colInkDim : colLine),
                             6.0f * S, 0, sel ? 1.5f : 1.0f);
                const char* nm = (m == 0) ? "全屏边框" : OverlayModeNameZh(m);
                drawCentered(cdl, fontSmall_, 11.2f * S, mn, mx, sel ? colInk : colInkDim, nm);
                if (hit.second) ui.params.overlayMode = m;
            }
            cy += 2 * (mH + mGap) + 8.0f * S;

            const bool isCorner = (ui.params.overlayMode != 0);
            if (isCorner) {
                slider("##s_ovsc", "Logo 角标大小", &ui.params.overlayScale, 0.05f, 0.60f, "%.2f",
                       false, 0.18f);
                slider("##s_ovmg", "边缘留白间距", &ui.params.overlayMargin, 0.0f, 0.12f, "%.2f",
                       false, 0.03f);
            }
            cdl->AddText(fontSmall_, 11.0f * S, ImVec2(cdx, cy + 2.0f * S), colInkDim,
                         "提示：将透明 PNG 放入 overlays\\ 自动识别。");
            cy += 22.0f * S;
        } else if (ui.drawer == 4) {
            // ---- 抠图 (Dedicated 1st-level drawer: AI Portrait + Green/Blue Screen) ----
            {
                const ImVec2 mn(cdx, cy);
                const ImVec2 mx(cdx + cdw, cy + 36.0f * S);
                auto hit = cprobe("##ck_toggle", mn, mx);
                const bool on = ui.params.chromaEnabled;
                cdl->AddRectFilled(mn, mx, on ? colSelBg : colWhite, 8.0f * S);
                cdl->AddRect(mn, mx, on ? colSelBorder : (hit.first ? colInkDim : colLine),
                             8.0f * S, 0, on ? 1.5f : 1.0f);
                cdl->AddCircleFilled(ImVec2(mn.x + 15.0f * S, (mn.y + mx.y) * 0.5f), 4.5f * S,
                                     on ? JellyU32(theme_.mintB) : colLine);
                const char* tLbl = on ? (ui.params.chromaKeyMode == 0 ? "AI 前景抠图已开启"
                                                                      : "绿/蓝幕抠图已开启")
                                      : "开启智能抠图（支持无绿幕）";
                cdl->AddText(fontBody_, 13.5f * S, ImVec2(mn.x + 28.0f * S, mn.y + 9.0f * S),
                             colInk, tLbl);
                if (hit.second) {
                    ui.params.chromaEnabled = !ui.params.chromaEnabled;
                    if (!ui.params.chromaEnabled) ui.chromaPicking = false;
                }
                cy += 44.0f * S;
            }

            // Mode switch: AI 前景抠图 (no green screen) vs 绿/蓝幕抠图
            {
                const char* kmLbls[2] = {"AI 前景抠图（无绿幕）", "绿/蓝幕抠图"};
                const float kmGap = 6.0f * S;
                const float kmW = (cdw - kmGap) * 0.5f;
                const float kmH = 30.0f * S;
                for (int km = 0; km < 2; ++km) {
                    const ImVec2 mn(cdx + km * (kmW + kmGap), cy);
                    const ImVec2 mx(mn.x + kmW, mn.y + kmH);
                    char kmid[24];
                    std::snprintf(kmid, sizeof(kmid), "##ck_km%d", km);
                    auto hit = cprobe(kmid, mn, mx);
                    const bool sel = (ui.params.chromaKeyMode == km);
                    cdl->AddRectFilled(mn, mx, sel ? colSelBg : colWhite, 6.0f * S);
                    cdl->AddRect(mn, mx, sel ? colSelBorder : (hit.first ? colInkDim : colLine),
                                 6.0f * S, 0, sel ? 1.5f : 1.0f);
                    drawCentered(cdl, fontSmall_, 11.5f * S, mn, mx, sel ? colInk : colInkDim,
                                 kmLbls[km]);
                    if (hit.second) {
                        ui.params.chromaKeyMode = km;
                        if (km == 0) ui.chromaPicking = false;
                    }
                }
                cy += kmH + 10.0f * S;
            }

            if (ui.params.chromaKeyMode == 0) {
                // --- AI Engine selector: Fast MediaPipe (256p) vs RVM HD Hair (512p temporal) ---
                sectionHdr("AI 分割引擎");
                {
                    const char* engLbls[2] = {"流畅模式 (256p)", "发丝高清 RVM (时序)"};
                    const float egGap = 6.0f * S;
                    const float egW = (cdw - egGap) * 0.5f;
                    const float egH = 30.0f * S;
                    for (int eg = 0; eg < 2; ++eg) {
                        const ImVec2 mn(cdx + eg * (egW + egGap), cy);
                        const ImVec2 mx(mn.x + egW, mn.y + egH);
                        char egid[24];
                        std::snprintf(egid, sizeof(egid), "##ck_eng%d", eg);
                        auto hit = cprobe(egid, mn, mx);
                        const bool disabled = (eg == 1 && !ui.hasRvmModel);
                        const bool sel = (ui.params.chromaAiModel == eg) && !disabled;
                        cdl->AddRectFilled(mn, mx, sel ? colSelBg : colWhite, 6.0f * S);
                        cdl->AddRect(mn, mx,
                                     sel ? colSelBorder : (hit.first && !disabled ? colInkDim : colLine),
                                     6.0f * S, 0, sel ? 1.5f : 1.0f);
                        drawCentered(cdl, fontSmall_, 11.0f * S, mn, mx,
                                     disabled ? colLine : (sel ? colInk : colInkDim), engLbls[eg]);
                        if (hit.first && disabled)
                            ImGui::SetTooltip("缺少 models\\rvm_mobilenetv3_fp32.onnx");
                        else if (hit.first && eg == 1)
                            ImGui::SetTooltip("带帧间时序记忆的高清发丝抠图，碎发与细镜框更稳");
                        if (hit.second && !disabled) ui.params.chromaAiModel = eg;
                    }
                    cy += egH + 8.0f * S;
                }

                // --- AI Portrait Matting status badge + controls ---
                if (ui.params.chromaEnabled) {
                    const ImVec2 sMin(cdx, cy);
                    const ImVec2 sMax(cdx + cdw, cy + 26.0f * S);
                    ImU32 bgC = JellyU32(theme_.tagBg);
                    ImU32 txC = colInkDim;
                    char sBuf[128] = "AI 人像分割待命";
                    if (ui.segState == 1) {
                        bgC = IM_COL32(254, 243, 199, 255);
                        txC = IM_COL32(146, 64, 14, 255);
                        std::snprintf(sBuf, sizeof(sBuf), "AI 抠图模型后台加载中…");
                    } else if (ui.segState == 2) {
                        const bool slowRvm = (ui.params.chromaAiModel == 1 && ui.segAvgMs > 42.0f);
                        bgC = slowRvm ? IM_COL32(254, 243, 199, 255) : IM_COL32(220, 252, 231, 255);
                        txC = slowRvm ? IM_COL32(146, 64, 14, 255) : IM_COL32(22, 101, 52, 255);
                        if (ui.params.chromaAiModel == 1) {
                            if (slowRvm)
                                std::snprintf(sBuf, sizeof(sBuf),
                                              "RVM 耗时 %.0fms（CPU 偏忙可切流畅模式）", ui.segAvgMs);
                            else if (ui.segAvgMs > 0.5f)
                                std::snprintf(sBuf, sizeof(sBuf), "RVM 发丝高清运行中 · %.1fms",
                                              ui.segAvgMs);
                            else
                                std::snprintf(sBuf, sizeof(sBuf), "RVM 发丝高清运行中 · 时序稳帧");
                        } else if (ui.segAvgMs > 0.5f) {
                            std::snprintf(sBuf, sizeof(sBuf), "AI 流畅抠图运行中 · %.1fms",
                                          ui.segAvgMs);
                        } else {
                            std::snprintf(sBuf, sizeof(sBuf), "AI 前景抠图运行中 · 无需绿幕");
                        }
                    } else if (ui.segState == 3) {
                        bgC = IM_COL32(254, 226, 226, 255);
                        txC = IM_COL32(153, 27, 27, 255);
                        std::snprintf(sBuf, sizeof(sBuf),
                                      "缺少模型 models\\selfie_segmentation_landscape.onnx");
                    }
                    cdl->AddRectFilled(sMin, sMax, bgC, 6.0f * S);
                    cdl->AddText(fontSmall_, 11.0f * S,
                                 ImVec2(sMin.x + 8.0f * S, sMin.y + 6.5f * S), txC, sBuf);
                    cy += 32.0f * S;
                }

                if (accordion("##acc_ck_fine", "精细调节（阈值 / 柔化 / 去白边）", &accChromaFine,
                              ui.params.chromaEnabled)) {
                    slider("##s_cksim", "前景范围（紧致度）", &ui.params.chromaSimilarity, 0.0f,
                           10.0f, "%.1f", !ui.params.chromaEnabled, 4.0f);
                    slider("##s_cksmo", "边缘柔化（发丝羽化）", &ui.params.chromaSmoothness, 0.0f,
                           10.0f, "%.1f", !ui.params.chromaEnabled, 2.5f);
                    slider("##s_ckspl", "边缘去白边（防泛白）", &ui.params.chromaSpill, 0.0f, 10.0f,
                           "%.1f", !ui.params.chromaEnabled, 5.0f);
                }
            } else {
                // --- Classic Green / Blue Screen Chroma Key ---
                sectionHdr("幕布取色");
                {
                    const ImU32 keyCol = IM_COL32((int)(ui.params.chromaKeyR * 255.0f),
                                                  (int)(ui.params.chromaKeyG * 255.0f),
                                                  (int)(ui.params.chromaKeyB * 255.0f), 255);
                    const float swW = 34.0f * S;
                    const float btnH = 32.0f * S;
                    const float gap = 6.0f * S;
                    const float bW = (cdw - swW - gap * 2.0f) * 0.5f;

                    cdl->AddRectFilled(ImVec2(cdx, cy), ImVec2(cdx + swW, cy + btnH), keyCol,
                                       7.0f * S);
                    cdl->AddRect(ImVec2(cdx, cy), ImVec2(cdx + swW, cy + btnH), colLine, 7.0f * S,
                                 0, 1.0f);

                    const ImVec2 pMin(cdx + swW + gap, cy);
                    const ImVec2 pMax(pMin.x + bW, cy + btnH);
                    auto phit = cprobe("##ck_pick", pMin, pMax);
                    cdl->AddRectFilled(pMin, pMax, ui.chromaPicking ? colSelBg : colWhite, 7.0f * S);
                    cdl->AddRect(pMin, pMax,
                                 ui.chromaPicking ? colSelBorder
                                                  : (phit.first ? colInkDim : colLine),
                                 7.0f * S, 0, ui.chromaPicking ? 1.5f : 1.0f);
                    const char* pLbl = ui.chromaPicking ? "点击画面中…" : "吸管取色";
                    drawCentered(cdl, fontBody_, 12.5f * S, pMin, pMax, colInk, pLbl);
                    if (phit.second) ui.chromaPicking = !ui.chromaPicking;

                    const ImVec2 aMin(pMax.x + gap, cy);
                    const ImVec2 aMax(cdx + cdw, cy + btnH);
                    auto ahit = cprobe("##ck_auto", aMin, aMax);
                    cdl->AddRectFilled(aMin, aMax, ahit.first ? JellyU32(theme_.tagBg) : colWhite,
                                       7.0f * S);
                    cdl->AddRect(aMin, aMax, ahit.first ? colInkDim : colLine, 7.0f * S, 0, 1.0f);
                    drawCentered(cdl, fontBody_, 12.5f * S, aMin, aMax, colInk, "自动采样");
                    if (ahit.second) {
                        ui.chromaPicking = false;
                        ui.chromaAutoSampleRequested = true;
                    }
                    cy += btnH + 8.0f * S;

                    const float qW = (cdw - gap) * 0.5f;
                    const float qH = 28.0f * S;
                    struct QuickKey {
                        const char* lbl;
                        float r, g, b;
                    };
                    const QuickKey qk[2] = {{"标准绿幕", 0.13f, 0.70f, 0.30f},
                                            {"标准蓝幕", 0.12f, 0.33f, 0.78f}};
                    for (int q = 0; q < 2; ++q) {
                        const ImVec2 mn(cdx + q * (qW + gap), cy);
                        const ImVec2 mx(mn.x + qW, mn.y + qH);
                        char qid[24];
                        std::snprintf(qid, sizeof(qid), "##ck_qk%d", q);
                        auto qhit = cprobe(qid, mn, mx);
                        cdl->AddRectFilled(mn, mx, qhit.first ? JellyU32(theme_.tagBg) : colWhite,
                                           6.0f * S);
                        cdl->AddRect(mn, mx, qhit.first ? colInkDim : colLine, 6.0f * S, 0, 1.0f);
                        cdl->AddCircleFilled(ImVec2(mn.x + 14.0f * S, (mn.y + mx.y) * 0.5f),
                                             4.5f * S,
                                             IM_COL32((int)(qk[q].r * 255), (int)(qk[q].g * 255),
                                                      (int)(qk[q].b * 255), 255));
                        cdl->AddText(fontSmall_, 11.5f * S,
                                     ImVec2(mn.x + 25.0f * S, mn.y + 6.5f * S), colInkDim,
                                     qk[q].lbl);
                        if (qhit.second) {
                            ui.params.chromaKeyR = qk[q].r;
                            ui.params.chromaKeyG = qk[q].g;
                            ui.params.chromaKeyB = qk[q].b;
                            ui.params.chromaEnabled = true;
                        }
                    }
                    cy += qH + 12.0f * S;
                }

                {
                    const float kMax = bwmax(ui.params.chromaKeyR,
                                             bwmax(ui.params.chromaKeyG, ui.params.chromaKeyB));
                    const float kMin =
                        ui.params.chromaKeyR < ui.params.chromaKeyG
                            ? (ui.params.chromaKeyR < ui.params.chromaKeyB ? ui.params.chromaKeyR
                                                                           : ui.params.chromaKeyB)
                            : (ui.params.chromaKeyG < ui.params.chromaKeyB ? ui.params.chromaKeyG
                                                                           : ui.params.chromaKeyB);
                    if (ui.params.chromaEnabled && (kMax - kMin) < 0.14f) {
                        const ImVec2 wMin(cdx, cy);
                        const ImVec2 wMax(cdx + cdw, cy + 28.0f * S);
                        cdl->AddRectFilled(wMin, wMax, IM_COL32(254, 243, 199, 255), 6.0f * S);
                        cdl->AddText(fontSmall_, 11.0f * S,
                                     ImVec2(wMin.x + 8.0f * S, wMin.y + 7.5f * S),
                                     IM_COL32(146, 64, 14, 255),
                                     "无绿幕建议切换左侧「AI 前景抠图」");
                        cy += 34.0f * S;
                    }
                }

                sectionHdr("抠图精细调节");
                slider("##s_cksim", "相似度（抠除范围）", &ui.params.chromaSimilarity, 0.0f, 10.0f,
                       "%.1f", !ui.params.chromaEnabled);
                slider("##s_cksmo", "边缘平滑（发丝柔边）", &ui.params.chromaSmoothness, 0.0f, 10.0f,
                       "%.1f", !ui.params.chromaEnabled);
                slider("##s_ckspl", "去绿边（溢色抑制）", &ui.params.chromaSpill, 0.0f, 10.0f,
                       "%.1f", !ui.params.chromaEnabled);
            }

            cdl->AddLine(ImVec2(cdx, cy), ImVec2(cdx + cdw, cy), colLine, 1.0f);
            cy += 12.0f * S;

            sectionHdr("虚拟背景");
            {
                const char* mLbls[3] = {"纯色背景", "虚拟图片", "背景虚化"};
                const float mGap = 6.0f * S;
                const float mW = (cdw - mGap * 2.0f) / 3.0f;
                const float mH = 30.0f * S;
                for (int m = 0; m < 3; ++m) {
                    const ImVec2 mn(cdx + m * (mW + mGap), cy);
                    const ImVec2 mx(mn.x + mW, mn.y + mH);
                    char mid[24];
                    std::snprintf(mid, sizeof(mid), "##ck_bm%d", m);
                    auto hit = cprobe(mid, mn, mx);
                    const bool sel = (ui.params.chromaBgMode == m);
                    cdl->AddRectFilled(mn, mx, sel ? colSelBg : colWhite, 6.0f * S);
                    cdl->AddRect(mn, mx, sel ? colSelBorder : (hit.first ? colInkDim : colLine),
                                 6.0f * S, 0, sel ? 1.5f : 1.0f);
                    drawCentered(cdl, fontSmall_, 11.5f * S, mn, mx, sel ? colInk : colInkDim,
                                 mLbls[m]);
                    if (hit.second) ui.params.chromaBgMode = m;
                }
                cy += mH + 10.0f * S;
            }

            if (ui.params.chromaBgMode == 0) {
                const float gGap = 8.0f * S;
                const float cW = (cdw - gGap) * 0.5f;
                const float cH = 32.0f * S;
                for (int i = 0; i < kSolidBgCount; ++i) {
                    const int col = i % 2, row = i / 2;
                    const ImVec2 mn(cdx + col * (cW + gGap), cy + row * (cH + gGap));
                    const ImVec2 mx(mn.x + cW, mn.y + cH);
                    char sid[24];
                    std::snprintf(sid, sizeof(sid), "##ck_sol%d", i);
                    auto hit = cprobe(sid, mn, mx);
                    const bool sel = (ui.params.chromaSolidIndex == i);
                    cdl->AddRectFilled(mn, mx, sel ? colSelBg : colWhite, 7.0f * S);
                    cdl->AddRect(mn, mx, sel ? colSelBorder : (hit.first ? colInkDim : colLine),
                                 7.0f * S, 0, sel ? 1.5f : 1.0f);
                    const SolidBgPreset& sb = GetSolidBgPreset(i);
                    cdl->AddCircleFilled(ImVec2(mn.x + 14.0f * S, (mn.y + mx.y) * 0.5f), 5.5f * S,
                                         IM_COL32((int)(sb.r * 255), (int)(sb.g * 255),
                                                  (int)(sb.b * 255), 255));
                    cdl->AddCircle(ImVec2(mn.x + 14.0f * S, (mn.y + mx.y) * 0.5f), 5.5f * S,
                                   IM_COL32(0, 0, 0, 35), 16, 1.0f);
                    cdl->AddText(fontBody_, 12.5f * S, ImVec2(mn.x + 26.0f * S, mn.y + 8.0f * S),
                                 sel ? colInk : colInkDim, sb.nameZh);
                    if (hit.second) ui.params.chromaSolidIndex = i;
                }
                cy += ((kSolidBgCount + 1) / 2) * (cH + gGap) + 6.0f * S;
            } else if (ui.params.chromaBgMode == 2) {
                slider("##s_bgblur", "背景虚化强度（景深）", &ui.params.chromaBgBlur, 0.0f, 10.0f,
                       "%.1f", !ui.params.chromaEnabled);
                cdl->AddText(fontSmall_, 11.0f * S, ImVec2(cdx, cy), colInkDim,
                             "提示：自然虚化教室白板与杂物，突出人像主体。");
                cy += 22.0f * S;
            } else {
                cdl->AddText(fontSmall_, 11.5f * S, ImVec2(cdx, cy + 3.0f * S), colInkDim,
                             "背景图库（自动铺满裁切）");
                {
                    const float impW = 54.0f * S;
                    const float refW = 42.0f * S;
                    const ImVec2 impMin(cdx + cdw - impW, cy);
                    const ImVec2 impMax(cdx + cdw, cy + 22.0f * S);
                    auto ihit = cprobe("##bg_imp", impMin, impMax);
                    cdl->AddRectFilled(impMin, impMax,
                                       ihit.first ? JellyU32(theme_.tagBg) : colWhite, 5.0f * S);
                    cdl->AddRect(impMin, impMax, ihit.first ? colInkDim : colLine, 5.0f * S, 0,
                                 1.0f);
                    drawCentered(cdl, fontSmall_, 11.5f * S, impMin, impMax, colInk, "导入…");
                    if (ihit.second) ui.bgImportRequested = true;

                    const ImVec2 refMin(impMin.x - refW - 6.0f * S, cy);
                    const ImVec2 refMax(impMin.x - 6.0f * S, cy + 22.0f * S);
                    auto rhit = cprobe("##bg_ref", refMin, refMax);
                    cdl->AddRectFilled(refMin, refMax,
                                       rhit.first ? JellyU32(theme_.tagBg) : colWhite, 5.0f * S);
                    cdl->AddRect(refMin, refMax, rhit.first ? colInkDim : colLine, 5.0f * S, 0,
                                 1.0f);
                    drawCentered(cdl, fontSmall_, 11.5f * S, refMin, refMax, colInkDim, "刷新");
                    if (rhit.second) ui.bgRefreshRequested = true;
                }
                cy += 28.0f * S;

                bool bgListed = ui.params.chromaBgPath.empty();
                for (size_t i = 0; i < ui.backgrounds.size(); ++i) {
                    const BgEntry& e = ui.backgrounds[i];
                    const bool sel = (ui.params.chromaBgPath == e.fullPath);
                    if (sel) bgListed = true;
                    const ImVec2 mn(cdx, cy);
                    const ImVec2 mx(cdx + cdw, cy + 30.0f * S);
                    char bid[32];
                    std::snprintf(bid, sizeof(bid), "##bg_%zu", i);
                    auto hit = cprobe(bid, mn, mx);
                    cdl->AddRectFilled(mn, mx, sel ? colSelBg : colWhite, 6.0f * S);
                    cdl->AddRect(mn, mx, sel ? colSelBorder : (hit.first ? colInkDim : colLine),
                                 6.0f * S, 0, sel ? 1.5f : 1.0f);
                    cdl->AddText(fontBody_, 12.5f * S, ImVec2(mn.x + 12.0f * S, mn.y + 7.0f * S),
                                 sel ? colInk : colInkDim, e.name.c_str());
                    if (hit.second) {
                        ui.params.chromaBgPath = e.fullPath;
                        ui.params.chromaBgMode = 1;
                        ui.params.chromaEnabled = true;
                    }
                    cy += 36.0f * S;
                }
                if (!bgListed && !ui.params.chromaBgPath.empty()) {
                    std::string label = ui.params.chromaBgPath;
                    const size_t slash = label.find_last_of("\\/");
                    if (slash != std::string::npos) label = label.substr(slash + 1);
                    const ImVec2 mn(cdx, cy);
                    const ImVec2 mx(cdx + cdw, cy + 30.0f * S);
                    cdl->AddRectFilled(mn, mx, colSelBg, 6.0f * S);
                    cdl->AddRect(mn, mx, colSelBorder, 6.0f * S, 0, 1.5f);
                    cdl->AddText(fontBody_, 12.5f * S, ImVec2(mn.x + 12.0f * S, mn.y + 7.0f * S),
                                 colInk, label.c_str());
                    cy += 36.0f * S;
                }
                cdl->AddText(fontSmall_, 11.0f * S, ImVec2(cdx, cy + 2.0f * S), colInkDim,
                             "提示：将任意 PNG/JPG 放入 backgrounds\\ 自动识别。");
                cy += 22.0f * S;
            }
        } else if (ui.drawer == 5 && ui.exprSubTab == 0) {
            // ---- 表情 -> 表情触发 (468-pt real-time micro-expression bursts) ----
            faceStatusPill("开启下方任意表情触发时自动启用人脸追踪",
                           "人脸追踪已锁定 · 做表情实时触发特效");

            sectionHdr("微表情特效开关（零新增模型）");
            struct ExprCard {
                const char* id;
                const char* title;
                const char* desc;
                bool* flag;
                bool live;
            };
            ExprCard cards[4] = {
                {"##ex_sm", "微笑触发", "嘴角微笑 -> 脸颊飘起粉红爱心", &ui.params.exprSmile,
                 ui.liveExpr.smile},
                {"##ex_mo", "张嘴惊讶", "张大嘴巴 -> 屏幕边缘星光礼花爆发", &ui.params.exprMouth,
                 ui.liveExpr.mouthOpen},
                {"##ex_wk", "眨眼 Wink", "单眼眨眼 -> 眼周闪耀金色星芒", &ui.params.exprWink,
                 ui.liveExpr.wink},
                {"##ex_br", "挑眉触发", "抬起眉毛 -> 头顶浮现金色聚光星环", &ui.params.exprBrow,
                 ui.liveExpr.browRaise},
            };
            for (int i = 0; i < 4; ++i) {
                const float cH = 50.0f * S;
                const ImVec2 mn(cdx, cy);
                const ImVec2 mx(cdx + cdw, cy + cH);
                auto hit = cprobe(cards[i].id, mn, mx);
                const bool on = *cards[i].flag;
                cdl->AddRectFilled(mn, mx, on ? colSelBg : colWhite, 8.0f * S);
                cdl->AddRect(mn, mx, on ? colSelBorder : (hit.first ? colInkDim : colLine),
                             8.0f * S, 0, on ? 1.5f : 1.0f);
                const ImU32 dotC = cards[i].live
                                       ? IM_COL32(34, 197, 94, 255)
                                       : (on ? JellyU32(theme_.mintB) : colLine);
                cdl->AddCircleFilled(ImVec2(mn.x + 14.0f * S, mn.y + 18.0f * S), 4.5f * S, dotC);
                cdl->AddText(fontBody_, 13.0f * S, ImVec2(mn.x + 26.0f * S, mn.y + 10.0f * S),
                             colInk, cards[i].title);
                if (cards[i].live) {
                    const ImVec2 tMin(mx.x - 52.0f * S, mn.y + 8.0f * S);
                    const ImVec2 tMax(mx.x - 8.0f * S, mn.y + 24.0f * S);
                    cdl->AddRectFilled(tMin, tMax, IM_COL32(220, 252, 231, 255), 5.0f * S);
                    cdl->AddText(fontSmall_, 10.5f * S, ImVec2(tMin.x + 6.0f * S, tMin.y + 2.5f * S),
                                 IM_COL32(22, 101, 52, 255), "已触发");
                }
                cdl->AddText(fontSmall_, 11.0f * S, ImVec2(mn.x + 26.0f * S, mn.y + 29.0f * S),
                             colInkDim, cards[i].desc);
                if (hit.second) {
                    *cards[i].flag = !*cards[i].flag;
                    if (*cards[i].flag) ui.params.muteExpr = false;
                }
                cy += cH + 8.0f * S;
            }
        } else if (ui.drawer == 5 && ui.exprSubTab == 1) {
            // ---- 表情 -> 面部贴纸 (face-anchored transparent PNG) ----
            faceStatusPill("选择贴纸自动跟随 468 点头部位置与倾角",
                           "人脸追踪已锁定 · 贴纸实时跟随中");

            slider("##s_stsc", "贴纸大小", &ui.params.stickerScale, 0.4f, 2.2f, "%.2fx",
                   ui.params.stickerPath.empty(), 1.0f);
            slider("##s_stoy", "上下高度偏移", &ui.params.stickerOffsetY, -0.5f, 0.5f, "%+.2f",
                   ui.params.stickerPath.empty(), 0.0f);

            cdl->AddLine(ImVec2(cdx, cy), ImVec2(cdx + cdw, cy), colLine, 1.0f);
            cy += 10.0f * S;

            cdl->AddText(fontSmall_, 11.5f * S, ImVec2(cdx, cy + 3.0f * S), colInkDim,
                         "透明 PNG 跟随贴纸");
            {
                const float impW = 52.0f * S;
                const float refW = 40.0f * S;
                const ImVec2 impMin(cdx + cdw - impW, cy);
                const ImVec2 impMax(cdx + cdw, cy + 22.0f * S);
                auto ihit = cprobe("##st_imp", impMin, impMax);
                cdl->AddRectFilled(impMin, impMax, ihit.first ? JellyU32(theme_.tagBg) : colWhite,
                                   5.0f * S);
                cdl->AddRect(impMin, impMax, ihit.first ? colInkDim : colLine, 5.0f * S, 0, 1.0f);
                drawCentered(cdl, fontSmall_, 11.5f * S, impMin, impMax, colInk, "导入…");
                if (ihit.second) ui.stickerImportRequested = true;

                const ImVec2 refMin(impMin.x - refW - 6.0f * S, cy);
                const ImVec2 refMax(impMin.x - 6.0f * S, cy + 22.0f * S);
                auto rhit = cprobe("##st_ref", refMin, refMax);
                cdl->AddRectFilled(refMin, refMax, rhit.first ? JellyU32(theme_.tagBg) : colWhite,
                                   5.0f * S);
                cdl->AddRect(refMin, refMax, rhit.first ? colInkDim : colLine, 5.0f * S, 0, 1.0f);
                drawCentered(cdl, fontSmall_, 11.5f * S, refMin, refMax, colInkDim, "刷新");
                if (rhit.second) {
                    ReleaseStickerThumbs();
                    ui.stickerRefreshRequested = true;
                }
            }
            cy += 28.0f * S;

            {
                const ImVec2 mn(cdx, cy);
                const ImVec2 mx(cdx + cdw, cy + 30.0f * S);
                auto hit = cprobe("##st_none", mn, mx);
                const bool sel = ui.params.stickerPath.empty();
                cdl->AddRectFilled(mn, mx, sel ? colSelBg : colWhite, 6.0f * S);
                cdl->AddRect(mn, mx, sel ? colSelBorder : (hit.first ? colInkDim : colLine),
                             6.0f * S, 0, sel ? 1.5f : 1.0f);
                drawCentered(cdl, fontBody_, 12.5f * S, mn, mx, sel ? colInk : colInkDim,
                             "不使用面部贴纸");
                if (hit.second) ui.params.stickerPath.clear();
                cy += 38.0f * S;
            }

            // 2-column thumbnail preview grid with subtle checkerboard for transparent PNGs
            bool stListed = ui.params.stickerPath.empty();
            const float stGap = 8.0f * S;
            const float stW = (cdw - stGap) * 0.5f;
            const float stH = 88.0f * S;
            for (size_t i = 0; i < ui.stickers.size(); ++i) {
                const StickerEntry& e = ui.stickers[i];
                const bool sel = (ui.params.stickerPath == e.fullPath);
                if (sel) stListed = true;
                const int col = (int)(i % 2);
                const int row = (int)(i / 2);
                const ImVec2 mn(cdx + col * (stW + stGap), cy + row * (stH + stGap));
                const ImVec2 mx(mn.x + stW, mn.y + stH);
                char sid[32];
                std::snprintf(sid, sizeof(sid), "##st_%zu", i);
                auto hit = cprobe(sid, mn, mx);
                cdl->AddRectFilled(mn, mx, sel ? colSelBg : colWhite, 8.0f * S);
                cdl->AddRect(mn, mx, sel ? colSelBorder : (hit.first ? colInkDim : colLine),
                             8.0f * S, 0, sel ? 1.6f : 1.0f);

                // Preview box with light checkerboard so white/gold stickers stand out cleanly
                const float pad = 5.0f * S;
                const ImVec2 pMin(mn.x + pad, mn.y + pad);
                const ImVec2 pMax(mx.x - pad, mn.y + 58.0f * S);
                cdl->AddRectFilled(pMin, pMax, IM_COL32(246, 248, 251, 255), 5.0f * S);
                cdl->PushClipRect(pMin, pMax, true);
                const float cell = 8.0f * S;
                for (float gy = pMin.y; gy < pMax.y; gy += cell) {
                    const int ry = (int)((gy - pMin.y) / cell + 0.1f);
                    for (float gx = pMin.x; gx < pMax.x; gx += cell) {
                        const int rx = (int)((gx - pMin.x) / cell + 0.1f);
                        if (((rx + ry) & 1) == 1) {
                            cdl->AddRectFilled(ImVec2(gx, gy), ImVec2(gx + cell, gy + cell),
                                               IM_COL32(235, 238, 244, 255));
                        }
                    }
                }
                const StickerThumb* th = GetOrLoadStickerThumb(e.fullPath);
                if (th && th->srv && th->w > 0 && th->h > 0) {
                    const float boxW = bwmax(1.0f, pMax.x - pMin.x - 8.0f * S);
                    const float boxH = bwmax(1.0f, pMax.y - pMin.y - 6.0f * S);
                    const float asp = (float)th->w / (float)th->h;
                    float iw = boxW, ih = iw / asp;
                    if (ih > boxH) {
                        ih = boxH;
                        iw = ih * asp;
                    }
                    const ImVec2 iMin((pMin.x + pMax.x - iw) * 0.5f,
                                      (pMin.y + pMax.y - ih) * 0.5f);
                    const ImVec2 iMax(iMin.x + iw, iMin.y + ih);
                    cdl->AddImage((ImTextureID)(intptr_t)th->srv, iMin, iMax);
                }
                cdl->PopClipRect();

                if (sel) {
                    const ImVec2 ck(pMax.x - 9.0f * S, pMin.y + 9.0f * S);
                    cdl->AddCircleFilled(ck, 7.0f * S, JellyU32(theme_.mintB), 16);
                    drawCheckmark(cdl, ck, 3.6f * S, colWhite);
                }

                const ImVec2 lMin(mn.x + 4.0f * S, pMax.y + 1.0f * S);
                const ImVec2 lMax(mx.x - 4.0f * S, mx.y - 2.0f * S);
                cdl->PushClipRect(lMin, lMax, true);
                drawCentered(cdl, fontSmall_, 11.2f * S, lMin, lMax, sel ? colInk : colInkDim,
                             e.name.c_str());
                cdl->PopClipRect();

                if (hit.first) {
                    ImGui::SetTooltip("%s · %s", e.name.c_str(), StickerAnchorHintZh(e.name));
                }
                if (hit.second) {
                    ui.params.stickerPath = e.fullPath;
                    ui.params.muteExpr = false;
                }
            }
            if (!ui.stickers.empty()) {
                const int rows = (int)((ui.stickers.size() + 1) / 2);
                cy += rows * (stH + stGap) + 2.0f * S;
            }
            if (!stListed && !ui.params.stickerPath.empty()) {
                std::string label = ui.params.stickerPath;
                const size_t slash = label.find_last_of("\\/");
                if (slash != std::string::npos) label = label.substr(slash + 1);
                const ImVec2 mn(cdx, cy);
                const ImVec2 mx(cdx + cdw, cy + 30.0f * S);
                cdl->AddRectFilled(mn, mx, colSelBg, 6.0f * S);
                cdl->AddRect(mn, mx, colSelBorder, 6.0f * S, 0, 1.5f);
                drawLeftMid(cdl, fontBody_, 12.5f * S, mn.x + 12.0f * S, mn, mx, colInk,
                            label.c_str());
                cy += 36.0f * S;
            }
            cdl->AddText(fontSmall_, 11.0f * S, ImVec2(cdx, cy + 2.0f * S), colInkDim,
                         "提示：将透明 PNG 放入 stickers\\ 自动识别。");
            cy += 22.0f * S;
        } else if (ui.drawer == 6) {
            // ---- 动画 (6 pure-GPU real-time ambient animations, 0 CPU overhead) ----
            sectionHdr("纯 GPU 氛围动效（实时进推流）");
            static const ImU32 kAnimDots[kAnimStyleCount] = {
                IM_COL32(209, 213, 219, 255),  // 0 关闭
                IM_COL32(250, 204, 21, 255),   // 1 星光
                IM_COL32(249, 168, 212, 255),  // 2 樱花
                IM_COL32(244, 114, 182, 255),  // 3 爱心
                IM_COL32(186, 230, 253, 255),  // 4 飘雪
                IM_COL32(165, 180, 252, 255),  // 5 气泡
                IM_COL32(253, 224, 71, 255),   // 6 追光
            };
            const float gGap = 8.0f * S;
            const float cW = (cdw - gGap) * 0.5f;
            const float cH = 36.0f * S;
            for (int i = 0; i < kAnimStyleCount; ++i) {
                const int col = i % 2, row = i / 2;
                const ImVec2 mn(cdx + col * (cW + gGap), cy + row * (cH + gGap));
                const ImVec2 mx(mn.x + cW, mn.y + cH);
                char aid[24];
                std::snprintf(aid, sizeof(aid), "##anim_%d", i);
                auto hit = cprobe(aid, mn, mx);
                const bool sel = (ui.params.animStyle == i);
                cdl->AddRectFilled(mn, mx, sel ? colSelBg : colWhite, 7.0f * S);
                cdl->AddRect(mn, mx, sel ? colSelBorder : (hit.first ? colInkDim : colLine),
                             7.0f * S, 0, sel ? 1.5f : 1.0f);
                cdl->AddCircleFilled(ImVec2(mn.x + 14.0f * S, (mn.y + mx.y) * 0.5f), 5.0f * S,
                                     kAnimDots[i]);
                cdl->AddText(fontBody_, 12.5f * S, ImVec2(mn.x + 26.0f * S, mn.y + 9.5f * S),
                             sel ? colInk : colInkDim, AnimStyleNameZh(i));
                if (hit.second) {
                    ui.params.animStyle = i;
                    ui.params.muteAnim = false;
                    if (i > 0 && ui.params.animStrength < 1.0f) ui.params.animStrength = 6.0f;
                }
            }
            cy += ((kAnimStyleCount + 1) / 2) * (cH + gGap) + 12.0f * S;

            cdl->AddLine(ImVec2(cdx, cy), ImVec2(cdx + cdw, cy), colLine, 1.0f);
            cy += 12.0f * S;
            sectionHdr("动效参数");
            slider("##s_anstr", "动效强度（亮度 / 透明度）", &ui.params.animStrength, 0.0f, 10.0f,
                   "%.1f", ui.params.animStyle == 0, 6.0f);
            slider("##s_anspd", "运动速度", &ui.params.animSpeed, 0.0f, 10.0f, "%.1f",
                   ui.params.animStyle == 0, 5.0f);
        } else if (ui.drawer == 8) {
            char res[96];
            std::snprintf(res, sizeof(res), "当前采集 %dx%d · %d fps", imgWidth, imgHeight,
                          (int)(ui.fps + 0.5f));
            cdl->AddText(fontSmall_, 12.0f * S, ImVec2(cdx, cy), colInkDim, res);
            cy += 26.0f * S;

            struct ResOpt {
                const char* label;
                int w, h;
            };
            const ResOpt opts[2] = {{"1080p  1920x1080", 1920, 1080}, {"720p  1280x720", 1280, 720}};
            for (int i = 0; i < 2; ++i) {
                const ImVec2 bMin(cdx, cy);
                const ImVec2 bMax(cdx + cdw, cy + 34.0f * S);
                char id[32];
                std::snprintf(id, sizeof(id), "##res%d", i);
                auto hit = cprobe(id, bMin, bMax);
                const bool sel = (ui.capW == opts[i].w && ui.capH == opts[i].h);
                if (sel) {
                    cdl->AddRectFilled(bMin, bMax, colSelBg, 8.0f * S);
                    cdl->AddRect(bMin, bMax, colSelBorder, 8.0f * S, 0, 1.5f);
                } else {
                    cdl->AddRectFilled(bMin, bMax, colWhite, 8.0f * S);
                    cdl->AddRect(bMin, bMax, hit.first ? colInkDim : colLine, 8.0f * S, 0, 1.0f);
                }
                cdl->AddText(fontBody_, 13.0f * S, ImVec2(bMin.x + 12.0f * S, bMin.y + 8.0f * S),
                             colInk, opts[i].label);
                if (hit.second && !sel) {
                    ui.capW = opts[i].w;
                    ui.capH = opts[i].h;
                    ui.restartNeeded = true;
                    ui.saveRequested = true;
                }
                cy += 40.0f * S;
            }
            if (ui.saveFailed) {
                cdl->AddText(fontSmall_, 11.0f * S, ImVec2(cdx, cy), IM_COL32(220, 68, 68, 255),
                             "无法写入 config.json，请检查目录权限。");
                cy += 18.0f * S;
            } else if (ui.restartNeeded) {
                cdl->AddText(fontSmall_, 11.0f * S, ImVec2(cdx, cy), JellyU32(theme_.mintB),
                             "已保存到 config.json，重启程序生效。");
                cy += 16.0f * S;
                cdl->AddText(fontSmall_, 11.0f * S, ImVec2(cdx, cy), colInkDim,
                             "同一进程无法重开摄像头，必须重启。");
                cy += 18.0f * S;
            } else {
                cdl->AddText(fontSmall_, 11.0f * S, ImVec2(cdx, cy), colInkDim,
                             "修改会写入 config.json，重启后生效。");
                cy += 18.0f * S;
            }

            // Boot-restore Softcam driver check + 1-click repair
            cy += 8.0f * S;
            cdl->AddLine(ImVec2(cdx, cy), ImVec2(cdx + cdw, cy), colLine, 1.0f);
            cy += 12.0f * S;
            sectionHdr("虚拟摄像头驱动状态");
            {
                const ImVec2 pMin(cdx, cy);
                const ImVec2 pMax(cdx + cdw, cy + 32.0f * S);
                cdl->AddRectFilled(pMin, pMax,
                                   ui.softcamRegistered ? JellyU32(theme_.pillBg)
                                                        : IM_COL32(254, 243, 199, 255),
                                   7.0f * S);
                cdl->AddCircleFilled(ImVec2(pMin.x + 12.0f * S, (pMin.y + pMax.y) * 0.5f),
                                     3.5f * S,
                                     ui.softcamRegistered ? JellyU32(theme_.mintB)
                                                          : JellyU32(theme_.amber));
                cdl->AddText(fontSmall_, 11.5f * S, ImVec2(pMin.x + 22.0f * S, pMin.y + 9.0f * S),
                             colInk,
                             ui.softcamRegistered ? "DirectShow 驱动已注册 (x64+x86)"
                                                  : "驱动未注册（还原卡重启常见）");
                cy += 38.0f * S;

                const ImVec2 rMin(cdx, cy);
                const ImVec2 rMax(cdx + cdw, cy + 32.0f * S);
                auto rhit = cprobe("##reg_softcam", rMin, rMax);
                cdl->AddRectFilled(rMin, rMax,
                                   ui.softcamRegistered ? (rhit.first ? JellyU32(theme_.tagBg) : colWhite)
                                                        : colAccent,
                                   7.0f * S);
                cdl->AddRect(rMin, rMax, rhit.first ? colInkDim : colLine, 7.0f * S, 0, 1.0f);
                const char* rLbl = ui.softcamRegistered ? "重新注册虚拟摄像头驱动" : "一键注册虚拟摄像头驱动";
                drawCentered(cdl, fontBody_, 12.5f * S, rMin, rMax, colInk, rLbl);
                if (rhit.second) ui.registerSoftcamRequested = true;
                cy += 42.0f * S;
            }

            // Classroom shortcuts quick reference
            cdl->AddLine(ImVec2(cdx, cy), ImVec2(cdx + cdw, cy), colLine, 1.0f);
            cy += 12.0f * S;
            sectionHdr("常用快捷键");
            static const char* const kShortcuts[9] = {
                "Space（按住）  对比原画",
                "B              左右分屏对比",
                "M              水平镜像",
                "G              九宫格参考线",
                "P              高清 PNG 拍照截图",
                "V              横屏 16:9 / 竖屏 9:16",
                "Alt + 1~5      一键切换场景",
                "Ctrl + 滚轮    滑块精细微调",
                "Ctrl + S       保存当前场景与设置",
            };
            for (const char* line : kShortcuts) {
                cdl->AddText(fontSmall_, 11.5f * S, ImVec2(cdx + 2.0f * S, cy), colInkDim, line);
                cy += 18.0f * S;
            }
        } else if (ui.drawer == 9) {
            // ---- 硬件参数 (Option A: Built-in live UVC sliders + 1-click native driver sheet) ----
            {
                const ImVec2 nMin(cdx, cy);
                const ImVec2 nMax(cdx + cdw, cy + 36.0f * S);
                auto nhit = cprobe("##hw_native_sheet", nMin, nMax);
                cdl->AddRectFilled(nMin, nMax, nhit.first ? colAccentHover : colAccent, 8.0f * S);
                drawCentered(cdl, fontBody_, 12.6f * S, nMin, nMax, colInk,
                             "打开系统原厂属性页（罗技 / 驱动弹窗）…");
                if (nhit.first) ImGui::SetTooltip("调用当前摄像头的 Windows 原厂驱动属性对话框");
                if (nhit.second) ui.nativePropsRequested = true;
                cy += 44.0f * S;
            }

            if (!ui.cameraAdded || !ui.props || !ui.props->Attached()) {
                const ImVec2 eMin(cdx, cy);
                const ImVec2 eMax(cdx + cdw, cy + 56.0f * S);
                cdl->AddRectFilled(eMin, eMax, JellyU32(theme_.pillBg), 8.0f * S);
                drawCentered(cdl, fontSmall_, 12.0f * S, eMin, eMax, colInkDim,
                             ui.cameraAdded ? "当前摄像头未暴露内置 UVC 调节接口"
                                            : "请先添加摄像头后再调节硬件参数");
                cy += 64.0f * S;
            } else {
                // Header summary + Reset All Defaults button
                char hinfo[96];
                std::snprintf(hinfo, sizeof(hinfo), "已识别 %d 项可调硬件参数",
                              ui.props->WritableCount());
                cdl->AddText(fontSmall_, 11.5f * S, ImVec2(cdx, cy + 4.0f * S), colInkDim, hinfo);
                const float rbW = 68.0f * S;
                const ImVec2 rbMin(cdx + cdw - rbW, cy);
                const ImVec2 rbMax(cdx + cdw, cy + 22.0f * S);
                auto rbhit = cprobe("##hw_rst_all", rbMin, rbMax);
                cdl->AddRectFilled(rbMin, rbMax, rbhit.first ? JellyU32(theme_.tagBg) : colWhite,
                                   5.0f * S);
                cdl->AddRect(rbMin, rbMax, rbhit.first ? colInkDim : colLine, 5.0f * S, 0, 1.0f);
                drawCentered(cdl, fontSmall_, 11.0f * S, rbMin, rbMax, colInkDim, "恢复默认");
                if (rbhit.second) ui.props->ResetAll();
                cy += 28.0f * S;
                cdl->AddLine(ImVec2(cdx, cy), ImVec2(cdx + cdw, cy), colLine, 1.0f);
                cy += 10.0f * S;

                auto drawHwProp = [&](CamProp prop) {
                    const CameraPropInfo& info = ui.props->Info(prop);
                    if (!info.supported || !info.writable) return;

                    // Special 3-way selector for PowerlineFreq (0=关, 1=50Hz, 2=60Hz)
                    if (prop == CamProp::PowerlineFreq) {
                        cdl->AddText(fontBody_, 12.4f * S, ImVec2(cdx, cy), colInk,
                                     CameraProps::LabelZh(prop));
                        cy += 20.0f * S;
                        const char* flbls[3] = {"关闭", "50Hz (国内)", "60Hz"};
                        const long fvals[3] = {0, 1, 2};
                        const float fGap = 6.0f * S;
                        const float fW = (cdw - fGap * 2.0f) / 3.0f;
                        const float fH = 26.0f * S;
                        for (int k = 0; k < 3; ++k) {
                            const ImVec2 mn(cdx + k * (fW + fGap), cy);
                            const ImVec2 mx(mn.x + fW, mn.y + fH);
                            char fid[24];
                            std::snprintf(fid, sizeof(fid), "##hw_plf_%d", k);
                            auto hit = cprobe(fid, mn, mx);
                            const bool sel = (info.currentValue == fvals[k]);
                            cdl->AddRectFilled(mn, mx, sel ? colSelBg : colWhite, 6.0f * S);
                            cdl->AddRect(mn, mx,
                                         sel ? colSelBorder : (hit.first ? colInkDim : colLine),
                                         6.0f * S, 0, sel ? 1.5f : 1.0f);
                            drawCentered(cdl, fontSmall_, 11.0f * S, mn, mx,
                                         sel ? colInk : colInkDim, flbls[k]);
                            if (hit.second) ui.props->SetValue(prop, fvals[k], false);
                        }
                        cy += fH + 12.0f * S;
                        return;
                    }

                    // Special toggle row for binary 0/1 controls (BacklightComp / LowLight)
                    if (info.minValue == 0 && info.maxValue == 1 && !info.canAuto) {
                        const ImVec2 mn(cdx, cy);
                        const ImVec2 mx(cdx + cdw, cy + 30.0f * S);
                        char tid[32];
                        std::snprintf(tid, sizeof(tid), "##hw_tg_%d", (int)prop);
                        auto hit = cprobe(tid, mn, mx);
                        const bool on = (info.currentValue != 0);
                        cdl->AddRectFilled(mn, mx, on ? colSelBg : colWhite, 6.0f * S);
                        cdl->AddRect(mn, mx, on ? colSelBorder : (hit.first ? colInkDim : colLine),
                                     6.0f * S, 0, on ? 1.4f : 1.0f);
                        cdl->AddCircleFilled(ImVec2(mn.x + 12.0f * S, (mn.y + mx.y) * 0.5f),
                                             3.8f * S, on ? JellyU32(theme_.mintB) : colLine);
                        drawLeftMid(cdl, fontBody_, 12.2f * S, mn.x + 22.0f * S, mn, mx, colInk,
                                    CameraProps::LabelZh(prop));
                        drawCentered(cdl, fontSmall_, 11.0f * S,
                                     ImVec2(mx.x - 42.0f * S, mn.y), mx,
                                     on ? colInk : colInkDim, on ? "已开" : "关闭");
                        if (hit.second) ui.props->SetValue(prop, on ? 0 : 1, false);
                        cy += 36.0f * S;
                        return;
                    }

                    // Standard numeric hardware slider with optional "自动" pill
                    const float rowH = 44.0f * S;
                    const bool isAuto = info.canAuto && info.autoMode;
                    cdl->AddText(fontBody_, 12.4f * S, ImVec2(cdx, cy),
                                 isAuto ? colInkDim : colInk, CameraProps::LabelZh(prop));

                    float rxEnd = cdx + cdw;
                    if (info.canAuto) {
                        const float autoW = 36.0f * S;
                        const ImVec2 aMin(rxEnd - autoW, cy - 1.0f * S);
                        const ImVec2 aMax(rxEnd, cy + 16.0f * S);
                        char aid[32];
                        std::snprintf(aid, sizeof(aid), "##hw_auto_%d", (int)prop);
                        auto ahit = cprobe(aid, aMin, aMax);
                        cdl->AddRectFilled(aMin, aMax,
                                           isAuto ? colSelBg : JellyU32(theme_.pillBg), 4.0f * S);
                        cdl->AddRect(aMin, aMax,
                                     isAuto ? colSelBorder : (ahit.first ? colInkDim : colLine),
                                     4.0f * S, 0, 1.0f);
                        drawCentered(cdl, fontSmall_, 10.5f * S, aMin, aMax,
                                     isAuto ? colInk : colInkDim, "自动");
                        if (ahit.second) {
                            ui.props->SetValue(prop, info.currentValue, !isAuto);
                        }
                        rxEnd = aMin.x - 5.0f * S;
                    }

                    char vbuf[24];
                    std::snprintf(vbuf, sizeof(vbuf), "%ld", info.currentValue);
                    const float vw = measureSize(fontSmall_, 11.0f * S, vbuf).x;
                    const bool hwMod = (info.currentValue != info.defaultValue) ||
                                       (info.canAuto && !info.autoMode);
                    if (hwMod) {
                        const float rbSz = 16.0f * S;
                        const ImVec2 rbMax(rxEnd - vw - 6.0f * S, cy + rbSz);
                        const ImVec2 rbMin(rbMax.x - rbSz, cy);
                        char rid[32];
                        std::snprintf(rid, sizeof(rid), "##hw_rst_%d", (int)prop);
                        auto rhit = cprobe(rid, rbMin, rbMax);
                        cdl->AddRectFilled(rbMin, rbMax,
                                           rhit.first ? colSelBg : JellyU32(theme_.pillBg),
                                           4.0f * S);
                        if (rhit.first) {
                            cdl->AddRect(rbMin, rbMax, colSelBorder, 4.0f * S, 0, 1.0f);
                            ImGui::SetTooltip("点击恢复出厂默认（右键滑块也可恢复）");
                        }
                        drawResetIcon(cdl,
                                      ImVec2((rbMin.x + rbMax.x) * 0.5f,
                                             (rbMin.y + rbMax.y) * 0.5f),
                                      4.0f * S, rhit.first ? colInk : colInkDim);
                        if (rhit.second) {
                            ui.props->ResetToDefault(prop);
                        }
                    }
                    cdl->AddText(fontSmall_, 11.0f * S, ImVec2(rxEnd - vw, cy + 1.0f * S),
                                 hwMod ? colInk : colInkDim, vbuf);

                    const float trackY = cy + 25.0f * S;
                    const float tx0 = cdx, tx1 = cdx + cdw;
                    char sid[32];
                    std::snprintf(sid, sizeof(sid), "##hw_sl_%d", (int)prop);
                    ImGui::SetCursorScreenPos(ImVec2(tx0, trackY - 8.0f * S));
                    ImGui::InvisibleButton(sid, ImVec2(bwmax(1.0f, tx1 - tx0), 17.0f * S));
                    const ImGuiID curId = ImGui::GetItemID();
                    const bool sHov = ImGui::IsItemHovered();
                    const bool sAct = ImGui::IsItemActive();
                    const long lo = info.minValue;
                    const long hi = (info.maxValue > lo) ? info.maxValue : (lo + 1);
                    const long step = info.step > 0 ? info.step : 1;

                    if (sHov && ImGui::IsMouseClicked(1)) {
                        ui.props->ResetToDefault(prop);
                    } else if (sHov && ImGui::IsMouseDoubleClicked(0)) {
                        ui.props->ResetToDefault(prop);
                        sliderResetHoldId = curId;
                    } else if (sAct && sliderResetHoldId != curId) {
                        const float t = bwclamp((ImGui::GetIO().MousePos.x - tx0) /
                                                    bwmax(1.0f, tx1 - tx0),
                                                0.0f, 1.0f);
                        long nv = lo + (long)std::lround((double)(hi - lo) * t);
                        nv = lo + ((nv - lo + step / 2) / step) * step;
                        if (nv < lo) nv = lo;
                        if (nv > hi) nv = hi;
                        ui.props->SetValue(prop, nv, false);
                    }

                    const float t = bwclamp((float)(info.currentValue - lo) / (float)(hi - lo),
                                            0.0f, 1.0f);
                    cdl->AddRectFilled(ImVec2(tx0, trackY - 1.5f * S),
                                       ImVec2(tx1, trackY + 1.5f * S), colLine, 2.0f * S);
                    cdl->AddRectFilled(ImVec2(tx0, trackY - 1.5f * S),
                                       ImVec2(tx0 + (tx1 - tx0) * t, trackY + 1.5f * S),
                                       isAuto ? colInkDim : colInk, 2.0f * S);
                    const ImVec2 hp(tx0 + (tx1 - tx0) * t, trackY);
                    const bool emph = sHov || sAct;
                    if (emph) cdl->AddCircleFilled(hp, 8.5f * S, IM_COL32(255, 212, 38, 55), 18);
                    const float kr = emph ? 6.4f * S : 5.4f * S;
                    cdl->AddCircleFilled(hp, kr, colWhite, 18);
                    cdl->AddCircle(hp, kr, isAuto ? colInkDim : (emph ? colSelBorder : colInk), 18,
                                   emph ? 1.8f : 1.3f);
                    cy += rowH;
                };

                static bool accHwColor = true, accHwExp = true;
                if (accordion("##acc_hw_c", "① 画面、白平衡与防闪烁", &accHwColor, false)) {
                    drawHwProp(CamProp::Brightness);
                    drawHwProp(CamProp::Contrast);
                    drawHwProp(CamProp::Saturation);
                    drawHwProp(CamProp::Sharpness);
                    drawHwProp(CamProp::WhiteBalance);
                    drawHwProp(CamProp::Gamma);
                    drawHwProp(CamProp::Hue);
                    drawHwProp(CamProp::BacklightComp);
                    drawHwProp(CamProp::PowerlineFreq);
                }
                if (accordion("##acc_hw_e", "② 曝光、增益与镜头控制", &accHwExp, false)) {
                    drawHwProp(CamProp::Exposure);
                    drawHwProp(CamProp::Gain);
                    drawHwProp(CamProp::LowLight);
                    drawHwProp(CamProp::Zoom);
                    drawHwProp(CamProp::Focus);
                    drawHwProp(CamProp::Iris);
                    drawHwProp(CamProp::Pan);
                    drawHwProp(CamProp::Tilt);
                    drawHwProp(CamProp::Roll);
                }
                cdl->AddText(fontSmall_, 10.8f * S, ImVec2(cdx, cy + 2.0f * S), colInkDim,
                             "说明：调节立即生效；点左下角「保存」下次自动回写。");
                cy += 20.0f * S;
            }
        }

        ImGui::SetCursorScreenPos(ImVec2(cdx, cy + 12.0f * S));
        ImGui::Dummy(ImVec2(1.0f, 1.0f));
        ImGui::EndChild();
        ImGui::PopStyleVar();
    }

    // ---- bottom quick control bar (YY-style) ---------------------------
    {
        const float by = canvasY1;
        const float bh = botH;
        const bool spaceHold = !ImGui::GetIO().WantTextInput && ImGui::IsKeyDown(ImGuiKey_Space);
        bool btnHold = false;

        // Transient bottom-canvas toast banner (e.g. screenshot saved)
        const double nowMs = (double)GetTickCount64();
        if (!ui.toastText.empty() && nowMs < ui.toastUntilMs) {
            const float tw = fontSmall_
                                 ? fontSmall_->CalcTextSizeA(12.0f * S, 10000.0f, 0.0f,
                                                             ui.toastText.c_str())
                                       .x
                                 : 220.0f;
            const float cx = (canvasX0 + canvasX1) * 0.5f;
            const ImVec2 tMin(cx - tw * 0.5f - 14.0f * S, canvasY1 - 38.0f * S);
            const ImVec2 tMax(cx + tw * 0.5f + 14.0f * S, canvasY1 - 12.0f * S);
            dl->AddRectFilled(tMin, tMax, IM_COL32(20, 24, 31, 215), 13.0f * S);
            dl->AddText(fontSmall_, 12.0f * S, ImVec2(tMin.x + 14.0f * S, tMin.y + 6.0f * S),
                        IM_COL32(255, 255, 255, 245), ui.toastText.c_str());
        }

        // Left tool buttons: 弹出窗口 | 快捷键 | 横竖屏 (with subtle vector icons + exact centering)
        auto botPill = [&](const char* id, int iconKind, const char* lbl, float& xCur, bool active,
                           const char* tip) {
            const float fsz = 12.5f * S;
            const ImVec2 ts = measureSize(fontBody_, fsz, lbl);
            const float iconW = 13.0f * S;
            const float gapI = 5.0f * S;
            const float padX = 11.0f * S;
            const float w2 = padX * 2.0f + iconW + gapI + ts.x;
            const ImVec2 mn(xCur, by + 11.0f * S);
            const ImVec2 mx(xCur + w2, by + bh - 11.0f * S);
            auto hit = probe(id, mn, mx);
            if (active) dl->AddRectFilled(mn, mx, colSelBg, 8.0f * S);
            else if (hit.first) dl->AddRectFilled(mn, mx, JellyU32(theme_.pillBg), 8.0f * S);
            dl->AddRect(mn, mx, active ? colSelBorder : (hit.first ? colInkDim : colLine),
                        8.0f * S, 0, active ? 1.3f : 1.0f);
            const ImU32 fg = active ? colInk : colInkDim;
            const float cyMid = (mn.y + mx.y) * 0.5f;
            drawBottomIcon(dl, iconKind, ImVec2(mn.x + padX + iconW * 0.5f, cyMid), 5.2f * S, fg);
            dl->AddText(fontBody_, fsz,
                        ImVec2(mn.x + padX + iconW + gapI, cyMid - ts.y * 0.5f), fg, lbl);
            if (hit.first && tip) ImGui::SetTooltip("%s", tip);
            xCur += w2 + 8.0f * S;
            return hit;
        };

        float bx = 14.0f * S;
        if (botPill("##bot_pop", 0, ui.popupOpen ? "关闭悬浮窗" : "弹出窗口", bx, ui.popupOpen,
                    "弹出可置顶悬浮预览小窗（全屏讲 PPT 时随时看画面）")
                .second) {
            ui.popupToggleRequested = true;
        }
        if (botPill("##bot_keys", 1, "快捷键", bx, ui.showHotkeysModal, "查看全部课堂快捷键")
                .second) {
            ui.showHotkeysModal = !ui.showHotkeysModal;
            if (ui.showHotkeysModal) hotkeysOpenedThisFrame = true;
        }
        const char* oriLbl = ui.params.portrait916 ? "竖屏 9:16" : "横屏 16:9";
        if (botPill("##bot_ori", 2, oriLbl, bx, ui.params.portrait916,
                    "一键切换 16:9 横屏 / 9:16 竖屏直播画幅 (V)")
                .second) {
            ui.params.portrait916 = !ui.params.portrait916;
            if (ui.params.portrait916) ui.params.crop43 = false;
        }

        // Right group: 分屏 | 镜像 | 拍照 | 按住对比 | 黄色主推流按钮 (with live status dot)
        const char* pushLbl = !ui.pushEnabled   ? "已暂停推流"
                              : ui.pushConnected ? "推流中 · 已连接"
                                                 : "推流中 · 等待连接";
        const float pushFsz = 13.0f * S;
        const ImVec2 pushTs = measureSize(fontBody_, pushFsz, pushLbl);
        const float dotSpace = 14.0f * S;
        const float pw = pushTs.x + dotSpace + 32.0f * S;
        const ImVec2 pMin(cw - 14.0f * S - pw, by + 9.0f * S);
        const ImVec2 pMax(cw - 14.0f * S, by + bh - 9.0f * S);
        auto phit = probe("##push", pMin, pMax);
        const ImU32 pcol = !ui.pushEnabled ? JellyU32(theme_.pillBg)
                          : phit.first     ? colAccentHover
                                           : colAccent;
        dl->AddRectFilled(pMin, pMax, pcol, 18.0f * S);
        if (!ui.pushEnabled) dl->AddRect(pMin, pMax, colLine, 18.0f * S, 0, 1.0f);
        const float pMidY = (pMin.y + pMax.y) * 0.5f;
        const float contentW = dotSpace + pushTs.x;
        const float contentX = pMin.x + (pw - contentW) * 0.5f;
        const ImU32 pDot = !ui.pushEnabled    ? colInkDim
                           : ui.pushConnected ? IM_COL32(22, 163, 74, 255)
                                              : IM_COL32(180, 83, 9, 255);
        dl->AddCircleFilled(ImVec2(contentX + 4.0f * S, pMidY), 3.8f * S, pDot);
        dl->AddText(fontBody_, pushFsz, ImVec2(contentX + dotSpace, pMidY - pushTs.y * 0.5f),
                    !ui.pushEnabled ? colInkDim : JellyU32(theme_.ink), pushLbl);
        if (phit.second) ui.pushEnabled = !ui.pushEnabled;

        // Right-aligned compact utility pills next to the yellow streaming pill
        float rx = pMin.x - 10.0f * S;
        auto rightPill = [&](const char* id, int iconKind, const char* lbl, bool active,
                             const char* tip, bool* isHeldOut = nullptr) {
            const float fsz = 12.5f * S;
            const ImVec2 ts = measureSize(fontBody_, fsz, lbl);
            const float iconW = 13.0f * S;
            const float gapI = 5.0f * S;
            const float padX = 10.0f * S;
            const float w2 = padX * 2.0f + iconW + gapI + ts.x;
            const ImVec2 mn(rx - w2, by + 11.0f * S);
            const ImVec2 mx(rx, by + bh - 11.0f * S);
            auto hit = probe(id, mn, mx);
            if (active) dl->AddRectFilled(mn, mx, colSelBg, 8.0f * S);
            else if (hit.first) dl->AddRectFilled(mn, mx, JellyU32(theme_.pillBg), 8.0f * S);
            dl->AddRect(mn, mx, active ? colSelBorder : (hit.first ? colInkDim : colLine),
                        8.0f * S, 0, active ? 1.3f : 1.0f);
            const ImU32 fg = active ? colInk : colInkDim;
            const float cyMid = (mn.y + mx.y) * 0.5f;
            drawBottomIcon(dl, iconKind, ImVec2(mn.x + padX + iconW * 0.5f, cyMid), 5.2f * S, fg);
            dl->AddText(fontBody_, fsz,
                        ImVec2(mn.x + padX + iconW + gapI, cyMid - ts.y * 0.5f), fg, lbl);
            if (hit.first && tip) ImGui::SetTooltip("%s", tip);
            if (isHeldOut) *isHeldOut = ImGui::IsItemActive();
            rx -= w2 + 8.0f * S;
            return hit;
        };

        rightPill("##bot_hold", 6, "按住对比", ui.params.bypass, "按住查看原画，松开恢复 (Space)",
                  &btnHold);
        if (rightPill("##bot_shot", 5, "拍照", false,
                      "保存当前 1080p 高清 PNG 到 screenshots\\ (P)")
                .second) {
            ui.snapshotPngRequested = true;
        }
        if (rightPill("##bot_mir", 4, "镜像", ui.params.mirror, "水平镜像 (M)").second) {
            ui.params.mirror = !ui.params.mirror;
        }
        if (rightPill("##bot_spl", 3, "分屏", ui.splitCompare, "左右拖动分屏前后对比 (B)")
                .second) {
            ui.splitCompare = !ui.splitCompare;
        }
        ui.params.bypass = btnHold || spaceHold;
    }

    ImGui::End();
    ImGui::PopStyleVar(2);

    // ---- Modern Floating Camera Picker Card Modal (top-most overlay) ---
    if (showCamPicker) {
        ImGui::SetNextWindowPos(ImVec2(0, 0));
        ImGui::SetNextWindowSize(ImVec2(cw, ch));
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
        ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
        ImGui::Begin("##cam_picker_overlay", nullptr,
                     ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize |
                         ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoScrollbar |
                         ImGuiWindowFlags_NoScrollWithMouse | ImGuiWindowFlags_NoBackground |
                         ImGuiWindowFlags_NoSavedSettings);
        ImDrawList* mdl = ImGui::GetWindowDrawList();

        // Partition non-Softcam devices into Physical (first) vs Virtual (second)
        std::vector<int> physIdx;
        std::vector<int> virtIdx;
        for (int i = 0; i < (int)ui.devices.size(); ++i) {
            if (ui.devices[i].find("DirectShow Softcam") != std::string::npos) continue;
            if (IsVirtualCameraName(ui.devices[i]))
                virtIdx.push_back(i);
            else
                physIdx.push_back(i);
        }

        const bool hasBoth = !physIdx.empty() && !virtIdx.empty();
        const int totalRows = (int)(physIdx.size() + virtIdx.size());
        const float rowH = 44.0f * S;
        const float rowGap = 6.0f * S;
        float listH = 0.0f;
        if (totalRows == 0) {
            listH = 68.0f * S;
        } else {
            if (!physIdx.empty()) listH += 20.0f * S + (float)physIdx.size() * (rowH + rowGap);
            if (!virtIdx.empty()) listH += 20.0f * S + (float)virtIdx.size() * (rowH + rowGap);
            if (hasBoth) listH += 6.0f * S;
        }
        const float maxListH = bwmin(340.0f * S, ch - 190.0f * S);
        const float shownListH = bwmin(listH, bwmax(80.0f * S, maxListH));

        const float cardW = bwmin(404.0f * S, cw - 40.0f * S);
        const float hdrH = 58.0f * S;
        const float ftrH = 56.0f * S;
        const float cardH = hdrH + shownListH + ftrH + 16.0f * S;
        const ImVec2 mMin((cw - cardW) * 0.5f, (ch - cardH) * 0.5f);
        const ImVec2 mMax(mMin.x + cardW, mMin.y + cardH);

        // Dimmed backdrop + soft multi-layer card drop shadow
        mdl->AddRectFilled(ImVec2(0, 0), ImVec2(cw, ch), IM_COL32(15, 20, 28, 118));
        mdl->AddRectFilled(ImVec2(mMin.x - 4.0f * S, mMin.y + 4.0f * S),
                           ImVec2(mMax.x + 4.0f * S, mMax.y + 12.0f * S),
                           IM_COL32(15, 23, 42, 22), 16.0f * S);
        mdl->AddRectFilled(ImVec2(mMin.x - 1.0f * S, mMin.y + 2.0f * S),
                           ImVec2(mMax.x + 1.0f * S, mMax.y + 6.0f * S),
                           IM_COL32(15, 23, 42, 34), 14.0f * S);

        // Solid opaque white card
        mdl->AddRectFilled(mMin, mMax, colWhite, 12.0f * S);
        mdl->AddRect(mMin, mMax, colLine, 12.0f * S, 0, 1.2f);

        // Header
        mdl->AddText(fontBody_, 15.5f * S, ImVec2(mMin.x + 20.0f * S, mMin.y + 15.0f * S), colInk,
                     "选择要加入的摄像头");
        mdl->AddText(fontBody_, 15.5f * S, ImVec2(mMin.x + 20.7f * S, mMin.y + 15.0f * S), colInk,
                     "选择要加入的摄像头");
        mdl->AddText(fontSmall_, 11.5f * S, ImVec2(mMin.x + 20.0f * S, mMin.y + 37.0f * S),
                     colInkDim, "优先展示本机物理摄像头，点击即加入当前场景");

        // Close button (vector cross)
        const ImVec2 clMin(mMax.x - 42.0f * S, mMin.y + 14.0f * S);
        const ImVec2 clMax(mMax.x - 16.0f * S, mMin.y + 40.0f * S);
        ImGui::SetCursorScreenPos(clMin);
        ImGui::InvisibleButton("##cp_close", ImVec2(clMax.x - clMin.x, clMax.y - clMin.y));
        const bool clHov = ImGui::IsItemHovered();
        const bool clClk = ImGui::IsItemClicked();
        mdl->AddRectFilled(clMin, clMax, clHov ? JellyU32(theme_.tagBg) : colWhite, 7.0f * S);
        drawCross(mdl, ImVec2((clMin.x + clMax.x) * 0.5f, (clMin.y + clMax.y) * 0.5f), 4.5f * S,
                  clHov ? colInk : colInkDim, 1.5f);

        mdl->AddLine(ImVec2(mMin.x + 18.0f * S, mMin.y + hdrH),
                     ImVec2(mMax.x - 18.0f * S, mMin.y + hdrH), colLine, 1.0f);

        // Scrollable device list body
        const float bodyX = mMin.x + 16.0f * S;
        const float bodyW = cardW - 32.0f * S;
        ImGui::SetCursorScreenPos(ImVec2(bodyX, mMin.y + hdrH + 8.0f * S));
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
        ImGui::BeginChild("##cp_list", ImVec2(bodyW, shownListH), false,
                          ImGuiWindowFlags_NoBackground);
        ImDrawList* cpl = ImGui::GetWindowDrawList();
        float rcy = ImGui::GetCursorScreenPos().y;

        auto drawCamGroup = [&](const char* grpTitle, const std::vector<int>& idxs, bool isVirt) {
            if (idxs.empty()) return;
            cpl->AddText(fontSmall_, 11.2f * S, ImVec2(bodyX + 4.0f * S, rcy + 2.0f * S),
                         colInkDim, grpTitle);
            rcy += 20.0f * S;
            for (int devIdx : idxs) {
                const std::string& dname = ui.devices[devIdx];
                const bool isCur = ui.cameraAdded && (devIdx == ui.deviceIndex);
                const ImVec2 rMin(bodyX, rcy);
                const ImVec2 rMax(bodyX + bodyW - 4.0f * S, rcy + rowH);
                char rid[32];
                std::snprintf(rid, sizeof(rid), "##cp_dev_%d", devIdx);
                ImGui::SetCursorScreenPos(rMin);
                ImGui::InvisibleButton(rid, ImVec2(bwmax(1.0f, rMax.x - rMin.x), rowH));
                const bool hov = ImGui::IsItemHovered();
                const bool clk = ImGui::IsItemClicked();

                const ImU32 fillC = isCur ? colSelBg : (hov ? JellyU32(theme_.pillBg) : colWhite);
                const ImU32 brdC = isCur ? colSelBorder : (hov ? colInkDim : colLine);
                cpl->AddRectFilled(rMin, rMax, fillC, 9.0f * S);
                cpl->AddRect(rMin, rMax, brdC, 9.0f * S, 0, isCur ? 1.5f : 1.0f);

                const float midY = (rMin.y + rMax.y) * 0.5f;
                // Left circular icon badge
                const ImVec2 icPos(rMin.x + 22.0f * S, midY);
                cpl->AddCircleFilled(icPos, 13.0f * S,
                                     isCur ? colAccent : JellyU32(theme_.tagBg), 20);
                drawCameraGlyph(cpl, icPos, 5.4f * S, isCur ? colInk : colInkDim);

                // Right-side badge ("物理" or "虚拟") + checkmark if active
                float rightEdge = rMax.x - 10.0f * S;
                if (isCur) {
                    const ImVec2 ckC(rightEdge - 7.0f * S, midY);
                    cpl->AddCircleFilled(ckC, 8.5f * S, JellyU32(theme_.mintB), 16);
                    drawCheckmark(cpl, ckC, 4.2f * S, colWhite);
                    rightEdge -= 24.0f * S;
                }
                const char* badgeTxt = isVirt ? "虚拟" : "物理";
                const float badgeW = 34.0f * S;
                const ImVec2 bMin(rightEdge - badgeW, midY - 10.0f * S);
                const ImVec2 bMax(rightEdge, midY + 10.0f * S);
                cpl->AddRectFilled(bMin, bMax,
                                   isVirt ? JellyU32(theme_.pillBg) : IM_COL32(220, 252, 231, 255),
                                   5.0f * S);
                drawCentered(cpl, fontSmall_, 10.5f * S, bMin, bMax,
                             isVirt ? colInkDim : IM_COL32(22, 101, 52, 255), badgeTxt);

                // Device name (clipped so long driver names never touch badges)
                const float textX = rMin.x + 44.0f * S;
                const float textMaxX = bMin.x - 8.0f * S;
                cpl->PushClipRect(ImVec2(textX, rMin.y), ImVec2(textMaxX, rMax.y), true);
                drawLeftMid(cpl, fontBody_, 13.0f * S, textX, rMin, rMax, colInk, dname.c_str());
                cpl->PopClipRect();

                if (hov) ImGui::SetTooltip("%s", dname.c_str());
                if (clk) {
                    if (!isCur) {
                        ui.deviceIndex = devIdx;
                        ui.deviceChanged = true;
                    }
                    showCamPicker = false;
                }
                rcy += rowH + rowGap;
            }
        };

        if (totalRows == 0) {
            const ImVec2 eMin(bodyX, rcy + 8.0f * S);
            const ImVec2 eMax(bodyX + bodyW, rcy + 56.0f * S);
            cpl->AddRectFilled(eMin, eMax, JellyU32(theme_.pillBg), 8.0f * S);
            drawCentered(cpl, fontBody_, 13.0f * S, eMin, eMax, colInkDim,
                         "未检测到可用摄像头，请插入设备后点击下方刷新");
            rcy += 62.0f * S;
        } else {
            drawCamGroup("物理摄像头", physIdx, false);
            if (hasBoth) rcy += 6.0f * S;
            drawCamGroup("第三方虚拟摄像头", virtIdx, true);
        }
        ImGui::SetCursorScreenPos(ImVec2(bodyX, rcy));
        ImGui::Dummy(ImVec2(1.0f, 1.0f));
        ImGui::EndChild();
        ImGui::PopStyleVar();

        // Footer divider + Refresh button
        const float ftrY = mMax.y - ftrH;
        mdl->AddLine(ImVec2(mMin.x + 18.0f * S, ftrY),
                     ImVec2(mMax.x - 18.0f * S, ftrY), colLine, 1.0f);
        const ImVec2 rfMin(mMin.x + 18.0f * S, ftrY + 11.0f * S);
        const ImVec2 rfMax(mMax.x - 18.0f * S, mMax.y - 11.0f * S);
        ImGui::SetCursorScreenPos(rfMin);
        ImGui::InvisibleButton("##cp_refresh", ImVec2(rfMax.x - rfMin.x, rfMax.y - rfMin.y));
        const bool rfHov = ImGui::IsItemHovered();
        const bool rfClk = ImGui::IsItemClicked();
        mdl->AddRectFilled(rfMin, rfMax, rfHov ? JellyU32(theme_.tagBg) : JellyU32(theme_.pillBg),
                           8.0f * S);
        mdl->AddRect(rfMin, rfMax, rfHov ? colInkDim : colLine, 8.0f * S, 0, 1.0f);
        const char* rfLbl = "刷新摄像头列表";
        const float rfFsz = 12.8f * S;
        const ImVec2 rfTs = measureSize(fontBody_, rfFsz, rfLbl);
        const float rfMidY = (rfMin.y + rfMax.y) * 0.5f;
        const float rfSpan = 16.0f * S + rfTs.x;
        const float rfX = (rfMin.x + rfMax.x - rfSpan) * 0.5f;
        drawRefreshGlyph(mdl, ImVec2(rfX + 5.0f * S, rfMidY), 5.0f * S,
                         rfHov ? colInk : colInkDim);
        mdl->AddText(fontBody_, rfFsz, ImVec2(rfX + 16.0f * S, rfMidY - rfTs.y * 0.5f),
                     rfHov ? colInk : colInkDim, rfLbl);
        if (rfClk) ui.deviceRefreshRequested = true;

        if (clClk || ImGui::IsKeyPressed(ImGuiKey_Escape, false) ||
            (!camPickerOpenedThisFrame && ImGui::IsMouseClicked(ImGuiMouseButton_Left) &&
             !ImGui::IsMouseHoveringRect(mMin, mMax))) {
            showCamPicker = false;
        }
        ImGui::End();
        ImGui::PopStyleVar(2);
    }

    // ---- Centered Hotkeys Modal Overlay (top-most overlay) ------------
    if (ui.showHotkeysModal) {
        ImGui::SetNextWindowPos(ImVec2(0, 0));
        ImGui::SetNextWindowSize(ImVec2(cw, ch));
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
        ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
        ImGui::Begin("##hotkeys_overlay", nullptr,
                     ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize |
                         ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoScrollbar |
                         ImGuiWindowFlags_NoScrollWithMouse | ImGuiWindowFlags_NoBackground |
                         ImGuiWindowFlags_NoSavedSettings);
        ImDrawList* hdl = ImGui::GetWindowDrawList();
        hdl->AddRectFilled(ImVec2(0, 0), ImVec2(cw, ch), IM_COL32(15, 20, 28, 110));
        const float mw = 376.0f * S;
        const float mh = 352.0f * S;
        const ImVec2 mMin((cw - mw) * 0.5f, (ch - mh) * 0.5f);
        const ImVec2 mMax(mMin.x + mw, mMin.y + mh);
        hdl->AddRectFilled(ImVec2(mMin.x - 3.0f * S, mMin.y + 4.0f * S),
                           ImVec2(mMax.x + 3.0f * S, mMax.y + 10.0f * S),
                           IM_COL32(15, 23, 42, 26), 15.0f * S);
        hdl->AddRectFilled(mMin, mMax, colWhite, 12.0f * S);
        hdl->AddRect(mMin, mMax, colLine, 12.0f * S, 0, 1.2f);
        hdl->AddText(fontBody_, 15.0f * S, ImVec2(mMin.x + 20.0f * S, mMin.y + 18.0f * S), colInk,
                     "课堂与直播快捷键");
        hdl->AddText(fontBody_, 15.0f * S, ImVec2(mMin.x + 20.7f * S, mMin.y + 18.0f * S), colInk,
                     "课堂与直播快捷键");
        const ImVec2 clMin(mMax.x - 42.0f * S, mMin.y + 14.0f * S);
        const ImVec2 clMax(mMax.x - 16.0f * S, mMin.y + 40.0f * S);
        ImGui::SetCursorScreenPos(clMin);
        ImGui::InvisibleButton("##hk_close", ImVec2(clMax.x - clMin.x, clMax.y - clMin.y));
        const bool clHov = ImGui::IsItemHovered();
        const bool clClk = ImGui::IsItemClicked();
        hdl->AddRectFilled(clMin, clMax, clHov ? JellyU32(theme_.tagBg) : colWhite, 6.0f * S);
        drawCross(hdl, ImVec2((clMin.x + clMax.x) * 0.5f, (clMin.y + clMax.y) * 0.5f), 4.5f * S,
                  clHov ? colInk : colInkDim, 1.5f);
        if (clClk || ImGui::IsKeyPressed(ImGuiKey_Escape, false) ||
            (!hotkeysOpenedThisFrame && ImGui::IsMouseClicked(ImGuiMouseButton_Left) &&
             !ImGui::IsMouseHoveringRect(mMin, mMax))) {
            ui.showHotkeysModal = false;
        }

        hdl->AddLine(ImVec2(mMin.x + 18.0f * S, mMin.y + 48.0f * S),
                     ImVec2(mMax.x - 18.0f * S, mMin.y + 48.0f * S), colLine, 1.0f);

        struct HkRow { const char* key; const char* desc; };
        const HkRow rows[9] = {
            {"Space（按住）", "临时对比原画，松开恢复"},
            {"B", "开启 / 关闭左右拖动分屏对比"},
            {"M", "水平镜像翻转"},
            {"G", "预览九宫格构图参考线"},
            {"P", "一键保存 1080p 高清 PNG 截图"},
            {"V", "一键切换 16:9 横屏 / 9:16 竖屏"},
            {"Alt + 1~5", "一键快捷切换 1~5 号场景"},
            {"Ctrl + 滚轮", "悬停滑块微调（点复位图标或右键单项归零）"},
            {"Ctrl + S", "保存当前场景与系统偏好"},
        };
        float hy = mMin.y + 62.0f * S;
        for (int i = 0; i < 9; ++i) {
            const ImVec2 kMin(mMin.x + 20.0f * S, hy);
            const ImVec2 kMax(mMin.x + 124.0f * S, hy + 24.0f * S);
            hdl->AddRectFilled(kMin, kMax, JellyU32(theme_.pillBg), 5.0f * S);
            drawCentered(hdl, fontSmall_, 11.5f * S, kMin, kMax, colInk, rows[i].key);
            drawLeftMid(hdl, fontSmall_, 12.0f * S, kMax.x + 12.0f * S, kMin, kMax, colInkDim,
                        rows[i].desc);
            hy += 30.0f * S;
        }
        ImGui::End();
        ImGui::PopStyleVar(2);
    }

    ImGui::Render();

    const float clearColor[4] = {0.08f, 0.08f, 0.09f, 1.0f};
    context_->OMSetRenderTargets(1, &renderTarget_, nullptr);
    context_->ClearRenderTargetView(renderTarget_, clearColor);
    ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());

    swapChain_->Present(1, 0);

    // Diagnostic: how often the UI actually presents. The capture thread runs at
    // 30 fps; if this number is lower the preview (not the camera) looks choppy.
    {
        static int pumpFrames = 0;
        static double pumpStart = 0.0;
        static double lastPumpLog = 0.0;
        ++pumpFrames;
        const double nowS = (double)GetTickCount64() / 1000.0;
        if (pumpStart == 0.0) pumpStart = nowS;
        if (nowS - pumpStart >= 5.0) {
            Logf("[UI] pump=%.1f fps  imgui=%.1f fps", pumpFrames / (nowS - pumpStart),
                 ImGui::GetIO().Framerate);
            pumpFrames = 0;
            pumpStart = nowS;
            lastPumpLog = nowS;
        }
        (void)lastPumpLog;
    }
    return true;
}

void PreviewWindow::Destroy() {
    if (closed_) return;

    RemoveTrayIcon();

    if (imguiReady_) {
        ImGui_ImplDX11_Shutdown();
        ImGui_ImplWin32_Shutdown();
        ImGui::DestroyContext();
        imguiReady_ = false;
    }

    ReleaseStickerThumbs();
    if (rawSrv_) { rawSrv_->Release(); rawSrv_ = nullptr; }
    if (rawTexture_) { rawTexture_->Release(); rawTexture_ = nullptr; }
    if (frameSrv_) { frameSrv_->Release(); frameSrv_ = nullptr; }
    if (frameTexture_) { frameTexture_->Release(); frameTexture_ = nullptr; }
    ReleaseRenderTarget();
    if (swapChain_) { swapChain_->Release(); swapChain_ = nullptr; }
    if (context_) { context_->Release(); context_ = nullptr; }
    if (device_) { device_->Release(); device_ = nullptr; }
    if (hwnd_) {
        HWND h = hwnd_;
        hwnd_ = nullptr;
        SetWindowLongPtrW(h, GWLP_USERDATA, 0);
        DestroyWindow(h);
    }
    closed_ = true;
}
