// ------------------------------------------------------------------
// preview_window.cc
// ------------------------------------------------------------------
#include "ui/preview_window.h"

#include <d3dcompiler.h>
#include <dxgi.h>

#include <algorithm>
#include <cfloat>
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
    // Full CJK coverage: the panel shows driver-supplied camera names that the
    // "common 2500" subset would render as "?".
    const ImWchar* ranges = io.Fonts->GetGlyphRangesChineseFull();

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
    auto bwmax = [](float a, float b) { return a > b ? a : b; };
    auto bwclamp = [](float v, float lo, float hi) { return v < lo ? lo : (v > hi ? hi : v); };
    const float S = theme_.s;
    const float topH = 48.0f * S;
    const float botH = 54.0f * S;
    const float leftW = 220.0f * S;
    const float railW = 56.0f * S;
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

    // ---- video, fitted inside the canvas and centred -------------------
    if (frameSrv_ && imgWidth > 0 && imgHeight > 0) {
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
            dl->AddText(fontSmall_, 12.0f * S, ImVec2(hPos.x - 8.0f * S, hPos.y - 6.5f * S),
                        IM_COL32(30, 35, 45, 230), "< >");
            // Corner badges: 原画 / 效果
            const ImVec2 lMin(offX + 10.0f * S, offY + 10.0f * S);
            dl->AddRectFilled(lMin, ImVec2(lMin.x + 42.0f * S, lMin.y + 22.0f * S),
                              IM_COL32(15, 20, 28, 175), 6.0f * S);
            dl->AddText(fontSmall_, 11.5f * S, ImVec2(lMin.x + 9.0f * S, lMin.y + 4.0f * S),
                        IM_COL32(255, 255, 255, 240), "原画");
            const ImVec2 rMin(offX + drawW - 52.0f * S, offY + 10.0f * S);
            dl->AddRectFilled(rMin, ImVec2(rMin.x + 42.0f * S, rMin.y + 22.0f * S),
                              IM_COL32(15, 20, 28, 175), 6.0f * S);
            dl->AddText(fontSmall_, 11.5f * S, ImVec2(rMin.x + 9.0f * S, rMin.y + 4.0f * S),
                        IM_COL32(255, 255, 255, 240), "效果");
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
    }

    // ---- helpers -------------------------------------------------------
    auto probe = [&](const char* id, ImVec2 mn, ImVec2 mx) {
        ImGui::SetCursorScreenPos(mn);
        ImGui::InvisibleButton(id, ImVec2(bwmax(1.0f, mx.x - mn.x), bwmax(1.0f, mx.y - mn.y)));
        return std::make_pair(ImGui::IsItemHovered(), ImGui::IsItemClicked());
    };
    auto textAt = [&](ImVec2 p, ImU32 col, const char* s) {
        dl->AddText(fontBody_, 15.0f * S, p, col, s);
    };
    auto textW = [&](const char* s) {
        return fontBody_ ? fontBody_->CalcTextSizeA(15.0f * S, 10000.0f, 0.0f, s).x : 0.0f;
    };
    // Fake bold: the atlas has a single weight, so paint the glyphs twice with a
    // half-pixel offset instead of shipping another font.
    auto textBold = [&](ImVec2 p, ImU32 col, float size, const char* s) {
        dl->AddText(fontBody_, size, p, col, s);
        dl->AddText(fontBody_, size, ImVec2(p.x + 0.7f, p.y), col, s);
    };

    // ---- top bar -------------------------------------------------------
    {
        const float ty = (topH - 20.0f * S) * 0.5f;
        textBold(ImVec2(20.0f * S, ty), colInk, 20.0f * S, "清颜相机");
        const float tw = textW("清颜相机") * 1.34f;
        const ImVec2 tagMin(20.0f * S + tw + 10.0f * S, ty + 2.0f * S);
        const ImVec2 tagMax(tagMin.x + 62.0f * S, ty + 23.0f * S);
        dl->AddRectFilled(tagMin, tagMax, JellyU32(theme_.tagBg), 6.0f * S);
        dl->AddText(fontSmall_, 12.0f * S, ImVec2(tagMin.x + 10.0f * S, tagMin.y + 4.0f * S),
                    colInkDim, "课堂模式");

        // live status pill, right aligned
        char pill[128];
        if (!ui.captureAlive) {
            std::snprintf(pill, sizeof(pill), "采集已中断 · 请检查摄像头");
        } else {
            std::snprintf(pill, sizeof(pill), "%dx%d · %d fps", ui.outW > 0 ? ui.outW : imgWidth,
                          ui.outH > 0 ? ui.outH : imgHeight, (int)(ui.fps + 0.5f));
        }
        const float pw = textW(pill);
        const ImVec2 pMax(cw - 20.0f * S, topH * 0.5f + 13.0f * S);
        const ImVec2 pMin(pMax.x - pw - 28.0f * S, pMax.y - 26.0f * S);
        dl->AddRectFilled(pMin, pMax, JellyU32(theme_.pillBg), 13.0f * S);
        const ImU32 dotCol = ui.captureAlive ? JellyU32(theme_.mintB) : IM_COL32(220, 68, 68, 255);
        dl->AddCircleFilled(ImVec2(pMin.x + 13.0f * S, (pMin.y + pMax.y) * 0.5f), 3.5f * S, dotCol);
        dl->AddText(fontBody_, 13.0f * S, ImVec2(pMin.x + 22.0f * S, pMin.y + 6.0f * S),
                    ui.captureAlive ? colInk : IM_COL32(185, 28, 28, 255), pill);
    }

    // ---- left column: camera, presets, save ----------------------------
    {
        const float lx = 18.0f * S;
        const float lw = leftW - 36.0f * S;
        dl->AddText(fontSmall_, 12.0f * S, ImVec2(lx, topH + 16.0f * S), colInkDim, "当前摄像头");

        const ImVec2 cbMin(lx, topH + 38.0f * S);
        const ImVec2 cbMax(lx + lw, topH + 76.0f * S);
        auto cam = probe("##camcombo", cbMin, cbMax);
        dl->AddRectFilled(cbMin, cbMax, colWhite, 8.0f * S);
        dl->AddRect(cbMin, cbMax, cam.first ? colInkDim : colLine, 8.0f * S, 0, 1.0f);
        const char* devName = (ui.deviceIndex >= 0 && ui.deviceIndex < (int)ui.devices.size())
                                  ? ui.devices[ui.deviceIndex].c_str()
                                  : "(未找到摄像头)";
        dl->AddText(fontBody_, 13.0f * S, ImVec2(cbMin.x + 12.0f * S, cbMin.y + 9.0f * S), colInk,
                    devName);
        const ImU32 camDot = !ui.captureAlive ? IM_COL32(220, 68, 68, 255)
                           : (imgWidth > 0)   ? JellyU32(theme_.mintB)
                                              : JellyU32(theme_.inkDim);
        dl->AddCircleFilled(ImVec2(cbMax.x - 14.0f * S, (cbMin.y + cbMax.y) * 0.5f), 4.0f * S,
                            camDot);
        if (cam.second) ImGui::OpenPopup("##devlist");
        if (ImGui::BeginPopup("##devlist")) {
            for (int i = 0; i < (int)ui.devices.size(); ++i) {
                if (ImGui::Selectable(ui.devices[i].c_str(), i == ui.deviceIndex)) {
                    if (i != ui.deviceIndex) {
                        ui.deviceIndex = i;
                        ui.deviceChanged = true;
                    }
                }
            }
            ImGui::EndPopup();
        }

        dl->AddText(fontSmall_, 12.0f * S, ImVec2(lx, topH + 96.0f * S), colInkDim, "快捷预设");

        const Preset activePreset = MatchPreset(ui.params);
        const Preset kPresetButtons[] = {Preset::Natural, Preset::Fresh, Preset::Backlight,
                                         Preset::Original};
        const float gap = 10.0f * S;
        const float cardW = (lw - gap) * 0.5f;
        const float cardH = 72.0f * S;
        for (int i = 0; i < 4; ++i) {
            const int cx = i % 2, cy = i / 2;
            const ImVec2 mn(lx + cx * (cardW + gap), topH + 116.0f * S + cy * (cardH + gap));
            const ImVec2 mx(mn.x + cardW, mn.y + cardH);
            char id[32];
            std::snprintf(id, sizeof(id), "##preset%d", i);
            auto hit = probe(id, mn, mx);
            const bool sel = (activePreset == kPresetButtons[i]);
            if (sel) {
                dl->AddRectFilled(mn, mx, colSelBg, 8.0f * S);
                dl->AddRect(mn, mx, colSelBorder, 8.0f * S, 0, 1.5f);
            } else {
                dl->AddRectFilled(mn, mx, colWhite, 8.0f * S);
                dl->AddRect(mn, mx, hit.first ? colInkDim : colLine, 8.0f * S, 0, 1.0f);
            }
            const char* lbl = PresetLabelZh(kPresetButtons[i]);
            if (lbl && lbl[0]) {
                const float w2 = textW(lbl);
                dl->AddText(fontBody_, 14.0f * S,
                            ImVec2(mn.x + (cardW - w2) * 0.5f, mn.y + cardH * 0.5f - 9.0f * S),
                            colInk, lbl);
            }
            if (hit.second) {
                ApplyPreset(kPresetButtons[i], ui.params);
                ui.params.bypass = false;
                ui.activeUserPreset.clear();
            }
        }

        // ---- Custom Scene Presets (YY-style 场景方案) ----
        const float spY0 = topH + 116.0f * S + 2 * (cardH + gap) + 6.0f * S;
        const float saveBtnY = canvasY1 - 18.0f * S - 40.0f * S;
        dl->AddLine(ImVec2(lx, spY0), ImVec2(lx + lw, spY0), colLine, 1.0f);
        float sy = spY0 + 10.0f * S;

        static bool addingPreset = false;
        static char presetNameBuf[64] = {};

        dl->AddText(fontSmall_, 12.0f * S, ImVec2(lx, sy + 2.0f * S), colInkDim, "场景方案");
        {
            const float impW = 36.0f * S;
            const float addW = 44.0f * S;
            const ImVec2 impMin(lx + lw - impW, sy);
            const ImVec2 impMax(lx + lw, sy + 20.0f * S);
            auto ihit = probe("##up_imp", impMin, impMax);
            dl->AddRectFilled(impMin, impMax, ihit.first ? JellyU32(theme_.tagBg) : colWhite,
                              5.0f * S);
            dl->AddRect(impMin, impMax, ihit.first ? colInkDim : colLine, 5.0f * S, 0, 1.0f);
            dl->AddText(fontSmall_, 11.0f * S, ImVec2(impMin.x + 7.0f * S, impMin.y + 3.0f * S),
                        colInkDim, "导入");
            if (ihit.second) ui.presetImportRequested = true;

            const ImVec2 addMin(impMin.x - addW - 4.0f * S, sy);
            const ImVec2 addMax(impMin.x - 4.0f * S, sy + 20.0f * S);
            auto ahit = probe("##up_add", addMin, addMax);
            dl->AddRectFilled(addMin, addMax, addingPreset ? colSelBg : colWhite, 5.0f * S);
            dl->AddRect(addMin, addMax, addingPreset ? colSelBorder : (ahit.first ? colInkDim : colLine),
                        5.0f * S, 0, 1.0f);
            dl->AddText(fontSmall_, 11.0f * S, ImVec2(addMin.x + 6.0f * S, addMin.y + 3.0f * S),
                        colInk, "+ 保存");
            if (ahit.second) {
                addingPreset = !addingPreset;
                if (addingPreset) {
                    std::snprintf(presetNameBuf, sizeof(presetNameBuf), "场景%zu",
                                  ui.userPresets.size() + 1);
                }
            }
        }
        sy += 26.0f * S;

        if (addingPreset) {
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

            const ImVec2 okMin(lx + lw - 42.0f * S, sy);
            const ImVec2 okMax(lx + lw, sy + 24.0f * S);
            auto ohit = probe("##up_ok", okMin, okMax);
            dl->AddRectFilled(okMin, okMax, colAccent, 5.0f * S);
            dl->AddText(fontSmall_, 11.5f * S, ImVec2(okMin.x + 9.0f * S, okMin.y + 5.0f * S),
                        colInk, "存");
            if ((enter || ohit.second) && presetNameBuf[0] != '\0') {
                ui.presetSaveName = presetNameBuf;
                ui.presetSaveRequested = true;
                addingPreset = false;
            }
            sy += 30.0f * S;
        }

        const float listH = bwmax(24.0f * S, saveBtnY - sy - 10.0f * S);
        ImGui::SetCursorScreenPos(ImVec2(lx, sy));
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
        ImGui::BeginChild("##user_presets", ImVec2(lw, listH), false, ImGuiWindowFlags_NoBackground);
        ImDrawList* pdl = ImGui::GetWindowDrawList();
        float pcy = ImGui::GetCursorScreenPos().y;
        if (ui.userPresets.empty()) {
            pdl->AddText(fontSmall_, 11.0f * S, ImVec2(lx + 2.0f * S, pcy + 4.0f * S), colInkDim,
                         "点「+ 保存」存为专属场景");
            pcy += 22.0f * S;
        } else {
            for (size_t i = 0; i < ui.userPresets.size(); ++i) {
                const UserPreset& up = ui.userPresets[i];
                const bool sel = (ui.activeUserPreset == up.name);
                const float rH = 30.0f * S;
                const float actW = 22.0f * S;
                const ImVec2 cardMin(lx, pcy);
                const ImVec2 cardMax(lx + lw - actW * 2.0f - 6.0f * S, pcy + rH);
                char cid[32];
                std::snprintf(cid, sizeof(cid), "##up_sel_%zu", i);
                ImGui::SetCursorScreenPos(cardMin);
                ImGui::InvisibleButton(cid, ImVec2(bwmax(1.0f, cardMax.x - cardMin.x), rH));
                const bool chov = ImGui::IsItemHovered();
                const bool cclk = ImGui::IsItemClicked();
                pdl->AddRectFilled(cardMin, cardMax, sel ? colSelBg : colWhite, 6.0f * S);
                pdl->AddRect(cardMin, cardMax, sel ? colSelBorder : (chov ? colInkDim : colLine),
                             6.0f * S, 0, sel ? 1.4f : 1.0f);
                pdl->AddText(fontSmall_, 12.0f * S,
                             ImVec2(cardMin.x + 8.0f * S, cardMin.y + 7.5f * S),
                             sel ? colInk : colInkDim, up.name.c_str());
                if (cclk) {
                    ui.presetLoadPath = up.fullPath;
                    ui.activeUserPreset = up.name;
                }

                // Export button
                const ImVec2 eMin(cardMax.x + 3.0f * S, pcy + 2.0f * S);
                const ImVec2 eMax(eMin.x + actW, pcy + rH - 2.0f * S);
                std::snprintf(cid, sizeof(cid), "##up_exp_%zu", i);
                ImGui::SetCursorScreenPos(eMin);
                ImGui::InvisibleButton(cid, ImVec2(actW, rH - 4.0f * S));
                const bool ehov = ImGui::IsItemHovered();
                pdl->AddRectFilled(eMin, eMax,
                                   ehov ? JellyU32(theme_.tagBg) : colWhite,
                                   5.0f * S);
                pdl->AddRect(eMin, eMax, colLine, 5.0f * S, 0, 1.0f);
                pdl->AddText(fontSmall_, 10.5f * S, ImVec2(eMin.x + 5.0f * S, eMin.y + 6.5f * S),
                             colInkDim, "导");
                if (ehov) ImGui::SetTooltip("导出为 .json 方案文件");
                if (ImGui::IsItemClicked()) ui.presetExportPath = up.fullPath;

                // Delete button
                const ImVec2 dMin(eMax.x + 3.0f * S, pcy + 2.0f * S);
                const ImVec2 dMax(lx + lw, pcy + rH - 2.0f * S);
                std::snprintf(cid, sizeof(cid), "##up_del_%zu", i);
                ImGui::SetCursorScreenPos(dMin);
                ImGui::InvisibleButton(cid, ImVec2(bwmax(1.0f, dMax.x - dMin.x), rH - 4.0f * S));
                const bool dhov = ImGui::IsItemHovered();
                pdl->AddRectFilled(dMin, dMax,
                                   dhov ? IM_COL32(254, 226, 226, 255) : colWhite,
                                   5.0f * S);
                pdl->AddRect(dMin, dMax, colLine, 5.0f * S, 0, 1.0f);
                pdl->AddText(fontSmall_, 11.0f * S, ImVec2(dMin.x + 6.0f * S, dMin.y + 6.0f * S),
                             colInkDim, "x");
                if (dhov) ImGui::SetTooltip("删除此场景方案");
                if (ImGui::IsItemClicked()) ui.presetDeletePath = up.fullPath;

                pcy += rH + 5.0f * S;
            }
        }
        ImGui::SetCursorScreenPos(ImVec2(lx, pcy + 2.0f * S));
        ImGui::Dummy(ImVec2(1.0f, 1.0f));
        ImGui::EndChild();
        ImGui::PopStyleVar();

        // saved toast
        static double toastUntil = 0.0;
        const double nowS = (double)GetTickCount64() / 1000.0;
        // Classroom hotkeys (active whenever no text input has focus)
        if (!ImGui::GetIO().WantTextInput) {
            if (ImGui::IsKeyPressed(ImGuiKey_M, false)) ui.params.mirror = !ui.params.mirror;
            if (ImGui::IsKeyPressed(ImGuiKey_B, false)) ui.splitCompare = !ui.splitCompare;
            if (ImGui::IsKeyPressed(ImGuiKey_G, false)) ui.showGrid = !ui.showGrid;
            if (ImGui::GetIO().KeyCtrl && ImGui::IsKeyPressed(ImGuiKey_S, false)) {
                ui.saveRequested = true;
                toastUntil = nowS + 2.0;
            }
        }
        const ImVec2 sbMin(lx, saveBtnY);
        const ImVec2 sbMax(lx + lw, sbMin.y + 40.0f * S);
        auto save = probe("##savecfg", sbMin, sbMax);
        dl->AddRectFilled(sbMin, sbMax, save.first ? JellyU32(theme_.pillBg) : colWhite,
                          8.0f * S);
        dl->AddRect(sbMin, sbMax, colLine, 8.0f * S, 0, 1.0f);
        const char* saveLbl = (nowS < toastUntil)
                                  ? (ui.saveFailed ? "保存失败" : "已保存")
                                  : "保存默认配置";
        const float sw = textW(saveLbl);
        const ImU32 saveCol = (nowS < toastUntil)
                                  ? (ui.saveFailed ? IM_COL32(220, 68, 68, 255)
                                                   : JellyU32(theme_.mintB))
                                  : colInk;
        dl->AddText(fontBody_, 14.0f * S,
                    ImVec2(sbMin.x + (lw - sw) * 0.5f, sbMin.y + 10.0f * S), saveCol, saveLbl);
        if (save.second) {
            ui.saveRequested = true;
            toastUntil = nowS + 2.0;
        }
    }

    // ---- right rail ----------------------------------------------------
    {
        struct RailItem {
            const char* label;
            int drawer;
            bool isProps;
        };
        const RailItem items[5] = {{"美颜", 1, false}, {"滤镜", 2, false}, {"画面", 4, false},
                                   {"硬件", 0, true},  {"基础", 3, false}};
        for (int i = 0; i < 5; ++i) {
            const float y = topH + 14.0f * S + i * 64.0f * S;
            const ImVec2 mn(cw - railW + 6.0f * S, y);
            const ImVec2 mx(cw - 6.0f * S, y + 56.0f * S);
            char id[32];
            std::snprintf(id, sizeof(id), "##rail%d", i);
            auto hit = probe(id, mn, mx);
            const bool sel = !items[i].isProps && ui.drawer == items[i].drawer;
            if (sel) dl->AddRectFilled(mn, mx, colSelBg, 8.0f * S);
            else if (hit.first) dl->AddRectFilled(mn, mx, JellyU32(theme_.pillBg), 8.0f * S);

            // glyph: three strokes is enough to read as an icon at 56 px wide
            const ImVec2 g(mn.x + (mx.x - mn.x) * 0.5f, mn.y + 17.0f * S);
            const ImU32 gcol = sel ? colInk : colInkDim;
            if (i == 0) {  // 美颜: face
                dl->AddCircle(g, 8.0f * S, gcol, 20, 1.4f);
                dl->AddCircleFilled(ImVec2(g.x - 3.0f * S, g.y - 2.0f * S), 1.1f * S, gcol);
                dl->AddCircleFilled(ImVec2(g.x + 3.0f * S, g.y - 2.0f * S), 1.1f * S, gcol);
                dl->PathArcTo(ImVec2(g.x, g.y + 1.0f * S), 4.0f * S, 0.6f, 2.5f, 12);
                dl->PathStroke(gcol, 0, 1.2f);
            } else if (i == 1) {  // 滤镜: three bars
                dl->AddLine(ImVec2(g.x - 7.0f * S, g.y - 5.0f * S),
                            ImVec2(g.x + 7.0f * S, g.y - 5.0f * S), gcol, 1.4f);
                dl->AddLine(ImVec2(g.x - 7.0f * S, g.y), ImVec2(g.x + 7.0f * S, g.y), gcol, 1.4f);
                dl->AddLine(ImVec2(g.x - 7.0f * S, g.y + 5.0f * S),
                            ImVec2(g.x + 7.0f * S, g.y + 5.0f * S), gcol, 1.4f);
                dl->AddCircleFilled(ImVec2(g.x + 3.0f * S, g.y - 5.0f * S), 2.2f * S, gcol);
                dl->AddCircleFilled(ImVec2(g.x - 3.0f * S, g.y), 2.2f * S, gcol);
                dl->AddCircleFilled(ImVec2(g.x + 1.0f * S, g.y + 5.0f * S), 2.2f * S, gcol);
            } else if (i == 2) {  // 画面: crop/frame corners
                const float r = 7.0f * S;
                dl->AddRect(ImVec2(g.x - r, g.y - r * 0.75f), ImVec2(g.x + r, g.y + r * 0.75f),
                            gcol, 1.5f * S, 0, 1.4f);
                dl->AddLine(ImVec2(g.x - r * 0.35f, g.y - r * 0.75f),
                            ImVec2(g.x - r * 0.35f, g.y + r * 0.75f), gcol, 1.0f);
                dl->AddLine(ImVec2(g.x + r * 0.35f, g.y - r * 0.75f),
                            ImVec2(g.x + r * 0.35f, g.y + r * 0.75f), gcol, 1.0f);
            } else if (i == 3) {  // 硬件: camera body
                dl->AddRect(ImVec2(g.x - 8.0f * S, g.y - 5.0f * S),
                            ImVec2(g.x + 8.0f * S, g.y + 5.0f * S), gcol, 2.0f * S, 0, 1.4f);
                dl->AddCircle(ImVec2(g.x, g.y), 2.6f * S, gcol, 14, 1.2f);
            } else {  // 基础: sliders
                dl->AddLine(ImVec2(g.x - 7.0f * S, g.y - 4.0f * S),
                            ImVec2(g.x + 7.0f * S, g.y - 4.0f * S), gcol, 1.4f);
                dl->AddLine(ImVec2(g.x - 7.0f * S, g.y + 4.0f * S),
                            ImVec2(g.x + 7.0f * S, g.y + 4.0f * S), gcol, 1.4f);
                dl->AddCircleFilled(ImVec2(g.x + 2.0f * S, g.y - 4.0f * S), 2.4f * S, gcol);
                dl->AddCircleFilled(ImVec2(g.x - 3.0f * S, g.y + 4.0f * S), 2.4f * S, gcol);
            }

            const float lw2 = textW(items[i].label);
            dl->AddText(fontSmall_, 12.0f * S,
                        ImVec2(mn.x + (mx.x - mn.x - lw2) * 0.5f, mx.y - 20.0f * S),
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

    // ---- drawer --------------------------------------------------------
    if (drawerOpen) {
        const float dx = canvasX1 + 20.0f * S;
        const float dw = drawerW - 40.0f * S;
        float dy = topH + 16.0f * S;
        const char* titles[5] = {"", "美颜", "滤镜与调色", "基础", "画面与遮罩"};
        const int tIdx = (ui.drawer >= 0 && ui.drawer < 5) ? ui.drawer : 0;
        dl->AddText(fontBody_, 16.0f * S, ImVec2(dx, dy), colInk, titles[tIdx]);

        // Per-page reset pill (right side of drawer header) for 美颜 / 滤镜 / 画面.
        if (ui.drawer == 1 || ui.drawer == 2 || ui.drawer == 4) {
            const char* rstLbl = "重置本页";
            const float rw = textW(rstLbl) + 16.0f * S;
            const ImVec2 rMin(dx + dw - rw, dy - 2.0f * S);
            const ImVec2 rMax(dx + dw, dy + 22.0f * S);
            auto rhit = probe("##drawer_reset", rMin, rMax);
            dl->AddRectFilled(rMin, rMax, rhit.first ? JellyU32(theme_.tagBg) : colWhite, 6.0f * S);
            dl->AddRect(rMin, rMax, rhit.first ? colInkDim : colLine, 6.0f * S, 0, 1.0f);
            dl->AddText(fontSmall_, 11.5f * S, ImVec2(rMin.x + 8.0f * S, rMin.y + 4.0f * S),
                        colInkDim, rstLbl);
            if (rhit.second) {
                if (ui.drawer == 1 && ui.beautySubTab == 0) {
                    ui.params.smooth = 0.0f;
                    ui.params.white = 0.0f;
                    ui.params.sharpen = 0.0f;
                    ui.params.ruddy = 0.0f;
                    ui.params.darkCircle = 0.0f;
                    ui.params.nasolabial = 0.0f;
                } else if (ui.drawer == 1 && ui.beautySubTab == 1) {
                    ui.params.lipstick = 0.0f;
                    ui.params.lipstickColor = 0;
                    ui.params.blusher = 0.0f;
                    ui.params.blusherStyle = 0;
                    ui.params.eyebrow = 0.0f;
                    ui.params.brightEye = 0.0f;
                    ui.params.whitenTeeth = 0.0f;
                } else if (ui.drawer == 1 && ui.beautySubTab == 2) {
                    ui.params.slimFace = 0.0f;
                    ui.params.bigEye = 0.0f;
                    ui.params.noseSlim = 0.0f;
                    ui.params.chin = 0.0f;
                    ui.params.smile = 0.0f;
                    ui.params.forehead = 0.0f;
                } else if (ui.drawer == 2 && ui.colorSubTab == 0) {
                    ui.params.toneStyle = 0;
                    ui.params.toneStrength = 0.0f;
                    ui.params.lutPath.clear();
                    ui.params.lutStrength = 0.0f;
                } else if (ui.drawer == 2 && ui.colorSubTab == 1) {
                    ui.params.shadowLift = 0.0f;
                    ui.params.highlightRoll = 0.0f;
                    ui.params.faceLight = 0.0f;
                    ui.params.softGlow = 0.0f;
                    ui.params.brightness = 0.0f;
                    ui.params.contrast = 0.0f;
                    ui.params.vibrance = 0.0f;
                    ui.params.warmth = 0.0f;
                    ui.params.tint = 0.0f;
                } else if (ui.drawer == 4 && ui.frameSubTab == 0) {
                    ui.params.zoom = 1.0f;
                    ui.params.panX = 0.0f;
                    ui.params.panY = 0.0f;
                    ui.params.mirror = false;
                    ui.params.flipV = false;
                    ui.params.rotation = 0;
                    ui.params.crop43 = false;
                    ui.showGrid = false;
                } else if (ui.drawer == 4 && ui.frameSubTab == 1) {
                    ui.params.overlayPath.clear();
                    ui.params.overlayMode = 0;
                    ui.params.overlayBlend = 0;
                    ui.params.overlayOpacity = 0.0f;
                    ui.params.overlayScale = 0.18f;
                    ui.params.overlayMargin = 0.03f;
                } else if (ui.drawer == 4 && ui.frameSubTab == 2) {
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
                    ui.chromaPicking = false;
                }
            }
        }

        dy += 30.0f * S;
        dl->AddLine(ImVec2(dx, dy), ImVec2(dx + dw, dy), colLine, 1.0f);
        dy += 12.0f * S;

        // Sub-tabs pinned in header for 美颜 (1), 滤镜 (2) & 画面 (4).
        static int prevDrawer = -1;
        static int prevSubTab = -1;
        int curSubTab = 0;
        if (ui.drawer == 1 || ui.drawer == 2 || ui.drawer == 4) {
            const int tabCount = (ui.drawer == 1 || ui.drawer == 4) ? 3 : 2;
            const char* subLabels[3] = {
                ui.drawer == 1 ? "美肤" : (ui.drawer == 2 ? "风格滤镜" : "构图"),
                ui.drawer == 1 ? "淡妆" : (ui.drawer == 2 ? "专业调色" : "遮罩"),
                ui.drawer == 1 ? "微调" : "智能抠图"};
            int* tabPtr = (ui.drawer == 1)
                              ? &ui.beautySubTab
                              : ((ui.drawer == 2) ? &ui.colorSubTab : &ui.frameSubTab);
            if (*tabPtr < 0 || *tabPtr >= tabCount) *tabPtr = 0;
            const float tabGap = 6.0f * S;
            const float tabW = (dw - tabGap * (float)(tabCount - 1)) / (float)tabCount;
            const float tabH = 30.0f * S;
            for (int t = 0; t < tabCount; ++t) {
                const ImVec2 mn(dx + t * (tabW + tabGap), dy);
                const ImVec2 mx(mn.x + tabW, mn.y + tabH);
                char tid[24];
                std::snprintf(tid, sizeof(tid), "##dsub%d_%d", ui.drawer, t);
                auto thit = probe(tid, mn, mx);
                const bool sel = (*tabPtr == t);
                dl->AddRectFilled(mn, mx, sel ? colSelBg : JellyU32(theme_.pillBg), 7.0f * S);
                if (sel) dl->AddRect(mn, mx, colSelBorder, 7.0f * S, 0, 1.4f);
                const float tw = textW(subLabels[t]);
                dl->AddText(fontBody_, 13.0f * S,
                            ImVec2(mn.x + (tabW - tw) * 0.5f, mn.y + 7.0f * S),
                            sel ? colInk : colInkDim, subLabels[t]);
                if (thit.second) *tabPtr = t;
            }
            curSubTab = *tabPtr;
            dy += tabH + 8.0f * S;
        }

        const bool resetScroll = (prevDrawer != ui.drawer || prevSubTab != curSubTab);
        prevDrawer = ui.drawer;
        prevSubTab = curSubTab;

        // Scrollable drawer body: handles rich controls smoothly even on
        // 1280x800 @ 150% DPI displays without clipping controls off-screen.
        const float bodyY0 = dy;
        const float bodyH = bwmax(1.0f, canvasY1 - bodyY0);
        ImGui::SetCursorScreenPos(ImVec2(canvasX1, bodyY0));
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
        ImGui::BeginChild("##drawer_body", ImVec2(drawerW, bodyH), false,
                          ImGuiWindowFlags_NoBackground);
        if (resetScroll) ImGui::SetScrollY(0.0f);

        ImDrawList* cdl = ImGui::GetWindowDrawList();
        const float cdx = canvasX1 + 20.0f * S;
        const float cdw = drawerW - 44.0f * S;
        float cy = ImGui::GetCursorScreenPos().y + 6.0f * S;

        auto cprobe = [&](const char* id, ImVec2 mn, ImVec2 mx) {
            ImGui::SetCursorScreenPos(mn);
            ImGui::InvisibleButton(id, ImVec2(bwmax(1.0f, mx.x - mn.x), bwmax(1.0f, mx.y - mn.y)));
            return std::make_pair(ImGui::IsItemHovered(), ImGui::IsItemClicked());
        };

        // Minimal slider: label left, value right, 3 px track below.
        // Double-clicking the slider resets it to 0.0.
        auto slider = [&](const char* id, const char* label, float* v, float lo, float hi,
                          const char* fmt, bool dimHint) {
            const float rowH = 46.0f * S;
            char val[32];
            std::snprintf(val, sizeof(val), fmt, *v);
            cdl->AddText(fontBody_, 13.0f * S, ImVec2(cdx, cy), dimHint ? colInkDim : colInk, label);
            const float vw = textW(val);
            cdl->AddText(fontSmall_, 12.0f * S, ImVec2(cdx + cdw - vw, cy + 1.0f * S), colInkDim,
                         val);

            const float trackY = cy + 25.0f * S;
            const float trackX0 = cdx;
            const float trackX1 = cdx + cdw;
            ImGui::SetCursorScreenPos(ImVec2(trackX0, trackY - 8.0f * S));
            ImGui::InvisibleButton(id, ImVec2(trackX1 - trackX0, 18.0f * S));
            if (!dimHint && ImGui::IsItemHovered() && ImGui::IsMouseDoubleClicked(0)) {
                *v = bwclamp(0.0f, lo, hi);
            } else if (ImGui::IsItemActive() && !dimHint) {
                const float mxp = ImGui::GetIO().MousePos.x;
                float t = (mxp - trackX0) / bwmax(1.0f, trackX1 - trackX0);
                t = bwclamp(t, 0.0f, 1.0f);
                *v = lo + (hi - lo) * t;
            }
            const float t = bwclamp((*v - lo) / (hi - lo), 0.0f, 1.0f);
            cdl->AddRectFilled(ImVec2(trackX0, trackY - 1.5f * S),
                               ImVec2(trackX1, trackY + 1.5f * S), colLine, 2.0f * S);
            // For signed sliders (-lo..+hi), fill from the zero mark instead of left edge.
            if (lo < 0.0f && hi > 0.0f) {
                const float tz = (0.0f - lo) / (hi - lo);
                const float xA = trackX0 + (trackX1 - trackX0) * (t < tz ? t : tz);
                const float xB = trackX0 + (trackX1 - trackX0) * (t > tz ? t : tz);
                cdl->AddRectFilled(ImVec2(xA, trackY - 1.5f * S), ImVec2(xB, trackY + 1.5f * S),
                                   dimHint ? colInkDim : colInk, 2.0f * S);
            } else {
                cdl->AddRectFilled(ImVec2(trackX0, trackY - 1.5f * S),
                                   ImVec2(trackX0 + (trackX1 - trackX0) * t, trackY + 1.5f * S),
                                   dimHint ? colInkDim : colInk, 2.0f * S);
            }
            const ImVec2 hp(trackX0 + (trackX1 - trackX0) * t, trackY);
            cdl->AddCircleFilled(hp, 6.5f * S, colWhite, 20);
            cdl->AddCircle(hp, 6.5f * S, dimHint ? colInkDim : colInk, 20, 1.4f);
            cy += rowH;
        };

        auto sectionHdr = [&](const char* title) {
            cdl->AddText(fontSmall_, 11.5f * S, ImVec2(cdx, cy), colInkDim, title);
            cy += 20.0f * S;
        };

        if (ui.drawer == 1 && ui.beautySubTab == 0) {
            sectionHdr("基础美肤（双击滑块可归零）");
            slider("##s_smooth", "磨皮", &ui.params.smooth, 0.0f, 10.0f, "%.1f", false);
            slider("##s_white", "美白", &ui.params.white, 0.0f, 10.0f, "%.1f", false);
            slider("##s_sharp", "清晰锐化", &ui.params.sharpen, 0.0f, 10.0f, "%.1f", false);
            slider("##s_ruddy", "红润", &ui.params.ruddy, 0.0f, 10.0f, "%.1f", false);

            cy += 4.0f * S;
            cdl->AddLine(ImVec2(cdx, cy), ImVec2(cdx + cdw, cy), colLine, 1.0f);
            cy += 12.0f * S;

            sectionHdr("精细修护（改善顶灯阴影与疲态）");
            slider("##s_darkc", "祛黑眼圈", &ui.params.darkCircle, 0.0f, 10.0f, "%.1f", false);
            slider("##s_naso", "淡化法令纹", &ui.params.nasolabial, 0.0f, 10.0f, "%.1f", false);
        } else if (ui.drawer == 1 && ui.beautySubTab == 1) {
            // ---- Natural Makeup sub-tab (lips / blush / bright eye / teeth) ----
            const char* fStatus = "拖动下方任意滑块时自动启用人脸追踪";
            ImU32 fDot = JellyU32(theme_.inkDim);
            if (ui.faceTrackState == 1) {
                fStatus = "正在后台加载人脸模型（不卡画面）…";
                fDot = JellyU32(theme_.amber);
            } else if (ui.faceTrackState == 2) {
                fStatus = "人脸追踪已锁定 · 防抖保护生效中";
                fDot = JellyU32(theme_.mintB);
            } else if (ui.faceTrackState == 3) {
                fStatus = "已启用追踪 · 请正对镜头（遮挡自动淡出）";
                fDot = JellyU32(theme_.amber);
            } else if (ui.faceTrackState == 4) {
                fStatus = "人脸模型加载失败，请检查 models\\ 目录";
                fDot = IM_COL32(220, 68, 68, 255);
            }
            {
                const ImVec2 pMin(cdx, cy);
                const ImVec2 pMax(cdx + cdw, cy + 26.0f * S);
                cdl->AddRectFilled(pMin, pMax, JellyU32(theme_.pillBg), 6.0f * S);
                cdl->AddCircleFilled(ImVec2(pMin.x + 11.0f * S, (pMin.y + pMax.y) * 0.5f),
                                     3.5f * S, fDot);
                cdl->AddText(fontSmall_, 11.5f * S, ImVec2(pMin.x + 20.0f * S, pMin.y + 6.0f * S),
                             colInkDim, fStatus);
                cy += 34.0f * S;
            }

            sectionHdr("口红（精准唇形贴合 · 6 款色号）");
            slider("##s_lip", "口红浓度", &ui.params.lipstick, 0.0f, 10.0f, "%.1f", false);
            {
                const float gGap = 8.0f * S;
                const float cW = (cdw - gGap) * 0.5f;
                const float cH = 32.0f * S;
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
                    const ImU32 sw = IM_COL32((int)(sh.r * 255), (int)(sh.g * 255),
                                              (int)(sh.b * 255), 255);
                    cdl->AddCircleFilled(ImVec2(mn.x + 14.0f * S, (mn.y + mx.y) * 0.5f), 5.5f * S,
                                         sw);
                    cdl->AddText(fontBody_, 12.5f * S, ImVec2(mn.x + 26.0f * S, mn.y + 8.0f * S),
                                 sel ? colInk : colInkDim, sh.nameZh);
                    if (hit.second) {
                        ui.params.lipstickColor = i;
                        if (ui.params.lipstick < 0.5f) ui.params.lipstick = 4.0f;
                    }
                }
                cy += ((kLipShadeCount + 1) / 2) * (cH + gGap) + 8.0f * S;
            }

            cdl->AddLine(ImVec2(cdx, cy), ImVec2(cdx + cdw, cy), colLine, 1.0f);
            cy += 12.0f * S;

            sectionHdr("腮红（肤色门控 · 不染眼镜框）");
            slider("##s_blush", "腮红浓度", &ui.params.blusher, 0.0f, 10.0f, "%.1f", false);
            {
                const float bGap = 6.0f * S;
                const float bW = (cdw - bGap * 2.0f) / 3.0f;
                const float bH = 30.0f * S;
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
                    const float tw = textW(nm);
                    cdl->AddText(fontSmall_, 11.5f * S,
                                 ImVec2(mn.x + (bW - tw) * 0.5f, mn.y + 8.0f * S),
                                 sel ? colInk : colInkDim, nm);
                    if (hit.second) {
                        ui.params.blusherStyle = i;
                        if (ui.params.blusher < 0.5f) ui.params.blusher = 4.0f;
                    }
                }
                cy += bH + 14.0f * S;
            }

            cdl->AddLine(ImVec2(cdx, cy), ImVec2(cdx + cdw, cy), colLine, 1.0f);
            cy += 12.0f * S;

            sectionHdr("眉眼与笑容提亮");
            slider("##s_brow", "自然画眉", &ui.params.eyebrow, 0.0f, 10.0f, "%.1f", false);
            slider("##s_beye", "亮眼提神", &ui.params.brightEye, 0.0f, 10.0f, "%.1f", false);
            slider("##s_teeth", "牙齿美白", &ui.params.whitenTeeth, 0.0f, 10.0f, "%.1f", false);
        } else if (ui.drawer == 1 && ui.beautySubTab == 2) {
            // ---- Restrained Face Reshape sub-tab (default all 0; glasses/whiteboard safe) ----
            const char* fStatus = "默认全部归零 · 拖动滑块时自动启用人脸追踪";
            ImU32 fDot = JellyU32(theme_.inkDim);
            if (ui.faceTrackState == 1) {
                fStatus = "正在后台加载人脸模型（不卡画面）…";
                fDot = JellyU32(theme_.amber);
            } else if (ui.faceTrackState == 2) {
                fStatus = "人脸追踪已锁定 · 镜框与白板防畸变保护中";
                fDot = JellyU32(theme_.mintB);
            } else if (ui.faceTrackState == 3) {
                fStatus = "已启用追踪 · 请正对镜头（遮挡自动淡出）";
                fDot = JellyU32(theme_.amber);
            } else if (ui.faceTrackState == 4) {
                fStatus = "人脸模型加载失败，请检查 models\\ 目录";
                fDot = IM_COL32(220, 68, 68, 255);
            }
            {
                const ImVec2 pMin(cdx, cy);
                const ImVec2 pMax(cdx + cdw, cy + 26.0f * S);
                cdl->AddRectFilled(pMin, pMax, JellyU32(theme_.pillBg), 6.0f * S);
                cdl->AddCircleFilled(ImVec2(pMin.x + 11.0f * S, (pMin.y + pMax.y) * 0.5f),
                                     3.5f * S, fDot);
                cdl->AddText(fontSmall_, 11.5f * S, ImVec2(pMin.x + 20.0f * S, pMin.y + 6.0f * S),
                             colInkDim, fStatus);
                cy += 34.0f * S;
            }

            sectionHdr("脸型与五官微调（双击滑块归零）");
            slider("##s_slim", "自然瘦脸", &ui.params.slimFace, 0.0f, 10.0f, "%.1f", false);
            slider("##s_bigeye", "自然大眼", &ui.params.bigEye, 0.0f, 10.0f, "%.1f", false);
            slider("##s_nose", "精致瘦鼻", &ui.params.noseSlim, 0.0f, 10.0f, "%.1f", false);
            slider("##s_chin", "下巴微调（短 / 长）", &ui.params.chin, -5.0f, 5.0f, "%+.1f", false);
            slider("##s_smile", "微笑嘴角", &ui.params.smile, 0.0f, 10.0f, "%.1f", false);
            slider("##s_forehead", "额头 / 发际线（低 / 高）", &ui.params.forehead, -5.0f, 5.0f,
                   "%+.1f", false);

            cy += 6.0f * S;
            cdl->AddText(fontSmall_, 11.0f * S, ImVec2(cdx, cy), colInkDim,
                         "说明：仅作用于镜框下方的下颌与局部五官，");
            cy += 16.0f * S;
            cdl->AddText(fontSmall_, 11.0f * S, ImVec2(cdx, cy), colInkDim,
                         "采用局部安全限幅，避免眼镜框与身后白板变弯。");
            cy += 22.0f * S;
        } else if (ui.drawer == 2 && ui.colorSubTab == 0) {
            // ---- Sub-tab 0: 10 built-in styles + .cube 3D LUT library ----
            slider("##s_tonestr", "风格强度", &ui.params.toneStrength, 0.0f, 10.0f, "%.1f",
                   ui.params.toneStyle == 0);

            sectionHdr("内置人像滤镜（10 套）");
            // Visual swatch colour per style so users can scan mood at a glance.
            static const ImU32 kSwatches[kToneStyleCount] = {
                IM_COL32(209, 213, 219, 255),  // 0 原色
                IM_COL32(191, 219, 254, 255),  // 1 清透冷白
                IM_COL32(251, 207, 232, 255),  // 2 暖光粉嫩
                IM_COL32(156, 163, 175, 255),  // 3 高级质感
                IM_COL32(254, 243, 199, 255),  // 4 奶油柔肌
                IM_COL32(186, 230, 253, 255),  // 5 日系通透
                IM_COL32(254, 215, 170, 255),  // 6 元气蜜桃
                IM_COL32(199, 210, 254, 255),  // 7 法式冷调
                IM_COL32(217, 179, 130, 255),  // 8 复古胶片
                IM_COL32(167, 243, 208, 255),  // 9 清晰课堂
            };
            const float gGap = 8.0f * S;
            const float cW = (cdw - gGap) * 0.5f;
            const float cH = 34.0f * S;
            for (int i = 0; i < kToneStyleCount; ++i) {
                const int col = i % 2;
                const int row = i / 2;
                const ImVec2 mn(cdx + col * (cW + gGap), cy + row * (cH + gGap));
                const ImVec2 mx(mn.x + cW, mn.y + cH);
                char id[32];
                std::snprintf(id, sizeof(id), "##tone%d", i);
                auto hit = cprobe(id, mn, mx);
                const bool sel = (ui.params.toneStyle == i);
                if (sel) {
                    cdl->AddRectFilled(mn, mx, colSelBg, 7.0f * S);
                    cdl->AddRect(mn, mx, colSelBorder, 7.0f * S, 0, 1.5f);
                } else {
                    cdl->AddRectFilled(mn, mx, colWhite, 7.0f * S);
                    cdl->AddRect(mn, mx, hit.first ? colInkDim : colLine, 7.0f * S, 0, 1.0f);
                }
                cdl->AddCircleFilled(ImVec2(mn.x + 14.0f * S, (mn.y + mx.y) * 0.5f), 5.5f * S,
                                     kSwatches[i]);
                cdl->AddCircle(ImVec2(mn.x + 14.0f * S, (mn.y + mx.y) * 0.5f), 5.5f * S,
                               IM_COL32(0, 0, 0, 35), 16, 1.0f);
                cdl->AddText(fontBody_, 12.5f * S, ImVec2(mn.x + 26.0f * S, mn.y + 9.0f * S),
                             sel ? colInk : colInkDim, ToneStyleNameZh(i));
                if (hit.second) {
                    ui.params.toneStyle = i;
                    if (i != 0 && ui.params.toneStrength < 1.0f) ui.params.toneStrength = 6.0f;
                    if (i == 0) ui.params.toneStrength = 0.0f;
                }
            }
            const int toneRows = (kToneStyleCount + 1) / 2;
            cy += toneRows * (cH + gGap) + 10.0f * S;

            // ---- Custom .cube 3D LUT section ----
            cdl->AddLine(ImVec2(cdx, cy), ImVec2(cdx + cdw, cy), colLine, 1.0f);
            cy += 12.0f * S;

            cdl->AddText(fontSmall_, 11.5f * S, ImVec2(cdx, cy + 3.0f * S), colInkDim,
                         "自定义 .cube 滤镜");
            {
                const float impW = 54.0f * S;
                const float refW = 42.0f * S;
                const ImVec2 impMin(cdx + cdw - impW, cy);
                const ImVec2 impMax(cdx + cdw, cy + 22.0f * S);
                auto ihit = cprobe("##lut_imp", impMin, impMax);
                cdl->AddRectFilled(impMin, impMax, ihit.first ? JellyU32(theme_.tagBg) : colWhite,
                                   5.0f * S);
                cdl->AddRect(impMin, impMax, ihit.first ? colInkDim : colLine, 5.0f * S, 0, 1.0f);
                cdl->AddText(fontSmall_, 11.5f * S, ImVec2(impMin.x + 9.0f * S, impMin.y + 4.0f * S),
                             colInk, "导入…");
                if (ihit.second) ui.lutImportRequested = true;

                const ImVec2 refMin(impMin.x - refW - 6.0f * S, cy);
                const ImVec2 refMax(impMin.x - 6.0f * S, cy + 22.0f * S);
                auto rhit = cprobe("##lut_ref", refMin, refMax);
                cdl->AddRectFilled(refMin, refMax, rhit.first ? JellyU32(theme_.tagBg) : colWhite,
                                   5.0f * S);
                cdl->AddRect(refMin, refMax, rhit.first ? colInkDim : colLine, 5.0f * S, 0, 1.0f);
                cdl->AddText(fontSmall_, 11.5f * S, ImVec2(refMin.x + 8.0f * S, refMin.y + 4.0f * S),
                             colInkDim, "刷新");
                if (rhit.second) ui.lutRefreshRequested = true;
            }
            cy += 28.0f * S;

            slider("##s_lutstr", "LUT 强度", &ui.params.lutStrength, 0.0f, 10.0f, "%.1f",
                   ui.params.lutPath.empty());

            // "不使用 LUT" button
            {
                const ImVec2 mn(cdx, cy);
                const ImVec2 mx(cdx + cdw, cy + 30.0f * S);
                auto hit = cprobe("##lut_none", mn, mx);
                const bool sel = ui.params.lutPath.empty();
                cdl->AddRectFilled(mn, mx, sel ? colSelBg : colWhite, 6.0f * S);
                cdl->AddRect(mn, mx, sel ? colSelBorder : (hit.first ? colInkDim : colLine),
                             6.0f * S, 0, sel ? 1.5f : 1.0f);
                cdl->AddText(fontBody_, 12.5f * S, ImVec2(mn.x + 12.0f * S, mn.y + 7.0f * S),
                             sel ? colInk : colInkDim, "不使用外部 LUT");
                if (hit.second) {
                    ui.params.lutPath.clear();
                    ui.params.lutStrength = 0.0f;
                }
                cy += 36.0f * S;
            }

            // Build display list = luts/ scan + current external path if not in list
            bool activeListed = ui.params.lutPath.empty();
            for (size_t i = 0; i < ui.luts.size(); ++i) {
                const LutEntry& e = ui.luts[i];
                const bool sel = (ui.params.lutPath == e.fullPath);
                if (sel) activeListed = true;
                const ImVec2 mn(cdx, cy);
                const ImVec2 mx(cdx + cdw, cy + 30.0f * S);
                char lid[32];
                std::snprintf(lid, sizeof(lid), "##lut_%zu", i);
                auto hit = cprobe(lid, mn, mx);
                cdl->AddRectFilled(mn, mx, sel ? colSelBg : colWhite, 6.0f * S);
                cdl->AddRect(mn, mx, sel ? colSelBorder : (hit.first ? colInkDim : colLine),
                             6.0f * S, 0, sel ? 1.5f : 1.0f);
                cdl->AddText(fontBody_, 12.5f * S, ImVec2(mn.x + 12.0f * S, mn.y + 7.0f * S),
                             sel ? colInk : colInkDim, e.name.c_str());
                if (hit.second) {
                    ui.params.lutPath = e.fullPath;
                    if (ui.params.lutStrength < 1.0f) ui.params.lutStrength = 6.0f;
                }
                cy += 36.0f * S;
            }
            if (!activeListed && !ui.params.lutPath.empty()) {
                std::string label = ui.params.lutPath;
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
                         "提示：将任意 .cube 文件放入 luts\\ 文件夹即可自动识别。");
            cy += 22.0f * S;
        } else if (ui.drawer == 2 && ui.colorSubTab == 1) {
            // ---- Sub-tab 1: Pro Light & Colour Grading ----
            sectionHdr("光影与补光（双击滑块归零）");
            slider("##s_shadow", "阴影补光", &ui.params.shadowLift, 0.0f, 10.0f, "%.1f", false);
            slider("##s_hiroll", "高光抑制（压白板）", &ui.params.highlightRoll, 0.0f, 10.0f,
                   "%.1f", false);
            slider("##s_facelt", "虚拟补光灯", &ui.params.faceLight, 0.0f, 10.0f, "%.1f", false);
            slider("##s_glow", "柔光美肤", &ui.params.softGlow, 0.0f, 10.0f, "%.1f", false);

            cy += 4.0f * S;
            cdl->AddLine(ImVec2(cdx, cy), ImVec2(cdx + cdw, cy), colLine, 1.0f);
            cy += 12.0f * S;

            sectionHdr("色彩微调");
            slider("##s_bright", "亮度", &ui.params.brightness, -1.0f, 1.0f, "%.2f", false);
            slider("##s_contrast", "对比度", &ui.params.contrast, -5.0f, 5.0f, "%.1f", false);
            slider("##s_vibrance", "自然饱和度", &ui.params.vibrance, -5.0f, 5.0f, "%.1f", false);
            slider("##s_warm", "色温（冷↔暖）", &ui.params.warmth, -5.0f, 5.0f, "%.1f", false);
            slider("##s_tint", "色调（绿↔粉）", &ui.params.tint, -5.0f, 5.0f, "%.1f", false);
        } else if (ui.drawer == 4 && ui.frameSubTab == 0) {
            // ---- 画面构图: zoom / pan / flip / rotate / 4:3 / preview grid ----
            sectionHdr("数字变焦与移位（双击滑块归位）");
            slider("##s_zoom", "画面缩放", &ui.params.zoom, 1.0f, 2.0f, "%.2fx", false);
            const bool canPan = ui.params.zoom > 1.01f;
            slider("##s_panx", "左右移位", &ui.params.panX, -1.0f, 1.0f, "%.2f", !canPan);
            slider("##s_pany", "上下移位", &ui.params.panY, -1.0f, 1.0f, "%.2f", !canPan);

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
                const float tw = textW(rotLabels[r]);
                cdl->AddText(fontSmall_, 12.0f * S,
                             ImVec2(mn.x + (rW - tw) * 0.5f, mn.y + 8.0f * S),
                             sel ? colInk : colInkDim, rotLabels[r]);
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
                const float lw3 = textW(lbl);
                cdl->AddText(fontBody_, 12.5f * S,
                             ImVec2(mn.x + (tw2 - lw3) * 0.5f, mn.y + 9.0f * S),
                             on ? colInk : colInkDim, lbl);
                if (hit.second) *flag = !*flag;
            };
            toggleTile("##tg_mir", "水平镜像", &ui.params.mirror, 0, 0);
            toggleTile("##tg_flv", "垂直翻转", &ui.params.flipV, 1, 0);
            toggleTile("##tg_43", "4:3 直播画幅", &ui.params.crop43, 0, 1);
            toggleTile("##tg_grd", "九宫格参考线", &ui.showGrid, 1, 1);
            cy += 2 * (34.0f * S + 8.0f * S) + 4.0f * S;
            cdl->AddText(fontSmall_, 11.0f * S, ImVec2(cdx, cy), colInkDim,
                         "提示：九宫格仅显示在预览区，不会推流给授课软件。");
            cy += 20.0f * S;
        } else if (ui.drawer == 4 && ui.frameSubTab == 1) {
            // ---- 贴图与遮罩: PNG frame / glow mask / logo ----
            slider("##s_ovop", "遮罩不透明度", &ui.params.overlayOpacity, 0.0f, 10.0f, "%.1f",
                   ui.params.overlayPath.empty());

            sectionHdr("布局方式");
            const float mGap = 6.0f * S;
            const float mW = (cdw - mGap * 2.0f) / 3.0f;
            const float mH = 30.0f * S;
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
                const char* nm = OverlayModeNameZh(m);
                const float tw = textW(nm);
                cdl->AddText(fontSmall_, 11.5f * S,
                             ImVec2(mn.x + (mW - tw) * 0.5f, mn.y + 8.0f * S),
                             sel ? colInk : colInkDim, nm);
                if (hit.second) ui.params.overlayMode = m;
            }
            cy += 2 * (mH + mGap) + 8.0f * S;

            sectionHdr("混合模式");
            const char* bLabels[2] = {"正常透明（边框/Logo）", "滤色光效（光晕遮罩）"};
            const float bGap = 6.0f * S;
            const float bW = (cdw - bGap) * 0.5f;
            const float bH = 30.0f * S;
            for (int b = 0; b < 2; ++b) {
                const ImVec2 mn(cdx + b * (bW + bGap), cy);
                const ImVec2 mx(mn.x + bW, mn.y + bH);
                char bid[24];
                std::snprintf(bid, sizeof(bid), "##ovb%d", b);
                auto hit = cprobe(bid, mn, mx);
                const bool sel = (ui.params.overlayBlend == b);
                cdl->AddRectFilled(mn, mx, sel ? colSelBg : colWhite, 6.0f * S);
                cdl->AddRect(mn, mx, sel ? colSelBorder : (hit.first ? colInkDim : colLine),
                             6.0f * S, 0, sel ? 1.5f : 1.0f);
                const float tw = textW(bLabels[b]);
                cdl->AddText(fontSmall_, 11.0f * S,
                             ImVec2(mn.x + (bW - tw) * 0.5f, mn.y + 8.0f * S),
                             sel ? colInk : colInkDim, bLabels[b]);
                if (hit.second) ui.params.overlayBlend = b;
            }
            cy += bH + 12.0f * S;

            const bool isCorner = (ui.params.overlayMode != 0);
            slider("##s_ovsc", "角标大小", &ui.params.overlayScale, 0.05f, 0.60f, "%.2f",
                   !isCorner);
            slider("##s_ovmg", "边缘间距", &ui.params.overlayMargin, 0.0f, 0.12f, "%.2f",
                   !isCorner);

            cdl->AddLine(ImVec2(cdx, cy), ImVec2(cdx + cdw, cy), colLine, 1.0f);
            cy += 12.0f * S;

            cdl->AddText(fontSmall_, 11.5f * S, ImVec2(cdx, cy + 3.0f * S), colInkDim,
                         "遮罩 / 边框 / Logo 图片");
            {
                const float impW = 54.0f * S;
                const float refW = 42.0f * S;
                const ImVec2 impMin(cdx + cdw - impW, cy);
                const ImVec2 impMax(cdx + cdw, cy + 22.0f * S);
                auto ihit = cprobe("##ov_imp", impMin, impMax);
                cdl->AddRectFilled(impMin, impMax, ihit.first ? JellyU32(theme_.tagBg) : colWhite,
                                   5.0f * S);
                cdl->AddRect(impMin, impMax, ihit.first ? colInkDim : colLine, 5.0f * S, 0, 1.0f);
                cdl->AddText(fontSmall_, 11.5f * S,
                             ImVec2(impMin.x + 9.0f * S, impMin.y + 4.0f * S), colInk, "导入…");
                if (ihit.second) ui.overlayImportRequested = true;

                const ImVec2 refMin(impMin.x - refW - 6.0f * S, cy);
                const ImVec2 refMax(impMin.x - 6.0f * S, cy + 22.0f * S);
                auto rhit = cprobe("##ov_ref", refMin, refMax);
                cdl->AddRectFilled(refMin, refMax, rhit.first ? JellyU32(theme_.tagBg) : colWhite,
                                   5.0f * S);
                cdl->AddRect(refMin, refMax, rhit.first ? colInkDim : colLine, 5.0f * S, 0, 1.0f);
                cdl->AddText(fontSmall_, 11.5f * S,
                             ImVec2(refMin.x + 8.0f * S, refMin.y + 4.0f * S), colInkDim, "刷新");
                if (rhit.second) ui.overlayRefreshRequested = true;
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
                cdl->AddText(fontBody_, 12.5f * S, ImVec2(mn.x + 12.0f * S, mn.y + 7.0f * S),
                             sel ? colInk : colInkDim, "不使用贴图 / 遮罩");
                if (hit.second) {
                    ui.params.overlayPath.clear();
                    ui.params.overlayOpacity = 0.0f;
                }
                cy += 36.0f * S;
            }

            bool ovListed = ui.params.overlayPath.empty();
            for (size_t i = 0; i < ui.overlays.size(); ++i) {
                const OverlayEntry& e = ui.overlays[i];
                const bool sel = (ui.params.overlayPath == e.fullPath);
                if (sel) ovListed = true;
                const ImVec2 mn(cdx, cy);
                const ImVec2 mx(cdx + cdw, cy + 30.0f * S);
                char oid[32];
                std::snprintf(oid, sizeof(oid), "##ov_%zu", i);
                auto hit = cprobe(oid, mn, mx);
                cdl->AddRectFilled(mn, mx, sel ? colSelBg : colWhite, 6.0f * S);
                cdl->AddRect(mn, mx, sel ? colSelBorder : (hit.first ? colInkDim : colLine),
                             6.0f * S, 0, sel ? 1.5f : 1.0f);
                cdl->AddText(fontBody_, 12.5f * S, ImVec2(mn.x + 12.0f * S, mn.y + 7.0f * S),
                             sel ? colInk : colInkDim, e.name.c_str());
                if (hit.second) {
                    ui.params.overlayPath = e.fullPath;
                    if (ui.params.overlayOpacity < 1.0f) ui.params.overlayOpacity = 9.0f;
                }
                cy += 36.0f * S;
            }
            if (!ovListed && !ui.params.overlayPath.empty()) {
                std::string label = ui.params.overlayPath;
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
                         "提示：将 PNG/JPG 放入 overlays\\ 目录即可自动识别。");
            cy += 22.0f * S;
        } else if (ui.drawer == 4 && ui.frameSubTab == 2) {
            // ---- Unified Smart Matting: AI Portrait (No Green Screen) + Green/Blue Screen ----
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
                    const float tw = textW(kmLbls[km]);
                    cdl->AddText(fontSmall_, 11.5f * S,
                                 ImVec2(mn.x + (kmW - tw) * 0.5f, mn.y + 8.0f * S),
                                 sel ? colInk : colInkDim, kmLbls[km]);
                    if (hit.second) {
                        ui.params.chromaKeyMode = km;
                        if (km == 0) ui.chromaPicking = false;
                    }
                }
                cy += kmH + 10.0f * S;
            }

            if (ui.params.chromaKeyMode == 0) {
                // --- AI Portrait Matting status badge + controls ---
                if (ui.params.chromaEnabled) {
                    const ImVec2 sMin(cdx, cy);
                    const ImVec2 sMax(cdx + cdw, cy + 26.0f * S);
                    ImU32 bgC = JellyU32(theme_.tagBg);
                    ImU32 txC = colInkDim;
                    const char* sTxt = "AI 人像分割待命";
                    if (ui.segState == 1) {
                        bgC = IM_COL32(254, 243, 199, 255);
                        txC = IM_COL32(146, 64, 14, 255);
                        sTxt = "AI 抠图模型后台加载中…";
                    } else if (ui.segState == 2) {
                        bgC = IM_COL32(220, 252, 231, 255);
                        txC = IM_COL32(22, 101, 52, 255);
                        sTxt = "AI 前景抠图运行中 · 无需绿幕";
                    } else if (ui.segState == 3) {
                        bgC = IM_COL32(254, 226, 226, 255);
                        txC = IM_COL32(153, 27, 27, 255);
                        sTxt = "缺少模型 models\\selfie_segmentation_landscape.onnx";
                    }
                    cdl->AddRectFilled(sMin, sMax, bgC, 6.0f * S);
                    cdl->AddText(fontSmall_, 11.0f * S,
                                 ImVec2(sMin.x + 8.0f * S, sMin.y + 6.5f * S), txC, sTxt);
                    cy += 32.0f * S;
                }

                sectionHdr("抠图精细调节");
                slider("##s_cksim", "前景范围（紧致度）", &ui.params.chromaSimilarity, 0.0f, 10.0f,
                       "%.1f", !ui.params.chromaEnabled);
                slider("##s_cksmo", "边缘柔化（发丝羽化）", &ui.params.chromaSmoothness, 0.0f, 10.0f,
                       "%.1f", !ui.params.chromaEnabled);
                slider("##s_ckspl", "边缘去白边（防泛白）", &ui.params.chromaSpill, 0.0f, 10.0f,
                       "%.1f", !ui.params.chromaEnabled);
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
                    const float pw = textW(pLbl);
                    cdl->AddText(fontBody_, 12.5f * S,
                                 ImVec2(pMin.x + (bW - pw) * 0.5f, pMin.y + 8.0f * S), colInk,
                                 pLbl);
                    if (phit.second) ui.chromaPicking = !ui.chromaPicking;

                    const ImVec2 aMin(pMax.x + gap, cy);
                    const ImVec2 aMax(cdx + cdw, cy + btnH);
                    auto ahit = cprobe("##ck_auto", aMin, aMax);
                    cdl->AddRectFilled(aMin, aMax, ahit.first ? JellyU32(theme_.tagBg) : colWhite,
                                       7.0f * S);
                    cdl->AddRect(aMin, aMax, ahit.first ? colInkDim : colLine, 7.0f * S, 0, 1.0f);
                    const char* aLbl = "自动采样";
                    const float aw = textW(aLbl);
                    cdl->AddText(fontBody_, 12.5f * S,
                                 ImVec2(aMin.x + (bW - aw) * 0.5f, aMin.y + 8.0f * S), colInk,
                                 aLbl);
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
                    const float tw = textW(mLbls[m]);
                    cdl->AddText(fontSmall_, 11.5f * S,
                                 ImVec2(mn.x + (mW - tw) * 0.5f, mn.y + 8.0f * S),
                                 sel ? colInk : colInkDim, mLbls[m]);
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
                    cdl->AddText(fontSmall_, 11.5f * S,
                                 ImVec2(impMin.x + 9.0f * S, impMin.y + 4.0f * S), colInk,
                                 "导入…");
                    if (ihit.second) ui.bgImportRequested = true;

                    const ImVec2 refMin(impMin.x - refW - 6.0f * S, cy);
                    const ImVec2 refMax(impMin.x - 6.0f * S, cy + 22.0f * S);
                    auto rhit = cprobe("##bg_ref", refMin, refMax);
                    cdl->AddRectFilled(refMin, refMax,
                                       rhit.first ? JellyU32(theme_.tagBg) : colWhite, 5.0f * S);
                    cdl->AddRect(refMin, refMax, rhit.first ? colInkDim : colLine, 5.0f * S, 0,
                                 1.0f);
                    cdl->AddText(fontSmall_, 11.5f * S,
                                 ImVec2(refMin.x + 8.0f * S, refMin.y + 4.0f * S), colInkDim,
                                 "刷新");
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
        } else if (ui.drawer == 3) {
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
                const float rw2 = textW(rLbl);
                cdl->AddText(fontBody_, 12.5f * S,
                             ImVec2(rMin.x + (cdw - rw2) * 0.5f, rMin.y + 8.0f * S), colInk, rLbl);
                if (rhit.second) ui.registerSoftcamRequested = true;
                cy += 42.0f * S;
            }

            // Classroom shortcuts quick reference
            cdl->AddLine(ImVec2(cdx, cy), ImVec2(cdx + cdw, cy), colLine, 1.0f);
            cy += 12.0f * S;
            sectionHdr("常用快捷键");
            static const char* const kShortcuts[5] = {
                "Space（按住）  对比原画",
                "B              左右分屏对比",
                "M              水平镜像",
                "G              九宫格参考线",
                "Ctrl + S       保存默认配置",
            };
            for (const char* line : kShortcuts) {
                cdl->AddText(fontSmall_, 11.5f * S, ImVec2(cdx + 2.0f * S, cy), colInkDim, line);
                cy += 18.0f * S;
            }
        }

        ImGui::SetCursorScreenPos(ImVec2(cdx, cy + 12.0f * S));
        ImGui::Dummy(ImVec2(1.0f, 1.0f));
        ImGui::EndChild();
        ImGui::PopStyleVar();
    }

    // ---- bottom bar ----------------------------------------------------
    {
        const float by = canvasY1;
        const float bh = botH;
        struct BotBtn {
            const char* label;
            int kind;  // 0 mirror, 1 hold, 2 split
        };
        const BotBtn btns[3] = {{"水平镜像", 0}, {"按住对比原画", 1}, {"分屏对比", 2}};
        float bx = 16.0f * S;
        const bool spaceHold = !ImGui::GetIO().WantTextInput && ImGui::IsKeyDown(ImGuiKey_Space);
        bool btnHold = false;
        for (int i = 0; i < 3; ++i) {
            const float w2 = textW(btns[i].label) + 24.0f * S;
            const ImVec2 mn(bx, by + 11.0f * S);
            const ImVec2 mx(bx + w2, by + bh - 11.0f * S);
            char id[32];
            std::snprintf(id, sizeof(id), "##bot%d", i);
            auto hit = probe(id, mn, mx);
            bool active = false;
            if (btns[i].kind == 0) active = ui.params.mirror;
            if (btns[i].kind == 1) active = ui.params.bypass;
            if (btns[i].kind == 2) active = ui.splitCompare;
            if (active) dl->AddRectFilled(mn, mx, colSelBg, 8.0f * S);
            else if (hit.first) dl->AddRectFilled(mn, mx, JellyU32(theme_.pillBg), 8.0f * S);
            dl->AddRect(mn, mx, active ? colSelBorder : colLine, 8.0f * S, 0, 1.0f);
            dl->AddText(fontBody_, 13.0f * S, ImVec2(mn.x + 12.0f * S, mn.y + 7.0f * S),
                        active ? colInk : colInkDim, btns[i].label);
            if (btns[i].kind == 0 && hit.second) ui.params.mirror = !ui.params.mirror;
            if (btns[i].kind == 1) btnHold = ImGui::IsItemActive();
            if (btns[i].kind == 2 && hit.second) ui.splitCompare = !ui.splitCompare;
            bx += w2 + 10.0f * S;
        }
        ui.params.bypass = btnHold || spaceHold;

        // push pill, right aligned
        const char* pushLbl = !ui.pushEnabled ? "已暂停推流"
                              : ui.pushConnected ? "推流中 · 已连接"
                                                 : "推流中 · 等待连接";
        const float pw = textW(pushLbl) + 44.0f * S;
        const ImVec2 mn(cw - 16.0f * S - pw, by + 9.0f * S);
        const ImVec2 mx(cw - 16.0f * S, by + bh - 9.0f * S);
        auto hit = probe("##push", mn, mx);
        const ImU32 pcol = !ui.pushEnabled ? JellyU32(theme_.pillBg)
                          : hit.first      ? colAccentHover
                                           : colAccent;
        dl->AddRectFilled(mn, mx, pcol, 18.0f * S);
        dl->AddText(fontBody_, 13.0f * S,
                    ImVec2(mn.x + 22.0f * S, (mn.y + mx.y) * 0.5f - 8.0f * S),
                    JellyU32(theme_.ink), pushLbl);
        if (hit.second) ui.pushEnabled = !ui.pushEnabled;
    }

    ImGui::End();
    ImGui::PopStyleVar(2);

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
