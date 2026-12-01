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

bool PreviewWindow::Pump(UiState& ui, const uint8_t* rgba, int imgWidth, int imgHeight) {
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
    const float drawerW = 280.0f * S;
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
        dl->AddImage((ImTextureID)(intptr_t)frameSrv_, ImVec2(offX, offY),
                     ImVec2(offX + drawW, offY + drawH));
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
            }
        }

        // saved toast
        static double toastUntil = 0.0;
        const double nowS = (double)GetTickCount64() / 1000.0;
        const ImVec2 sbMin(lx, canvasY1 - 18.0f * S - 40.0f * S);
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
        const RailItem items[4] = {{"美颜", 1, false}, {"色彩", 2, false},
                                   {"硬件", 0, true},  {"基础", 3, false}};
        for (int i = 0; i < 4; ++i) {
            const float y = topH + 14.0f * S + i * 68.0f * S;
            const ImVec2 mn(cw - railW + 6.0f * S, y);
            const ImVec2 mx(cw - 6.0f * S, y + 58.0f * S);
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
            } else if (i == 1) {  // 色彩: three bars
                dl->AddLine(ImVec2(g.x - 7.0f * S, g.y - 5.0f * S),
                            ImVec2(g.x + 7.0f * S, g.y - 5.0f * S), gcol, 1.4f);
                dl->AddLine(ImVec2(g.x - 7.0f * S, g.y), ImVec2(g.x + 7.0f * S, g.y), gcol, 1.4f);
                dl->AddLine(ImVec2(g.x - 7.0f * S, g.y + 5.0f * S),
                            ImVec2(g.x + 7.0f * S, g.y + 5.0f * S), gcol, 1.4f);
                dl->AddCircleFilled(ImVec2(g.x + 3.0f * S, g.y - 5.0f * S), 2.2f * S, gcol);
                dl->AddCircleFilled(ImVec2(g.x - 3.0f * S, g.y), 2.2f * S, gcol);
                dl->AddCircleFilled(ImVec2(g.x + 1.0f * S, g.y + 5.0f * S), 2.2f * S, gcol);
            } else if (i == 2) {  // 硬件: camera body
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
        float dy = topH + 18.0f * S;
        const char* titles[4] = {"", "美颜", "色彩", "基础"};
        dl->AddText(fontBody_, 16.0f * S, ImVec2(dx, dy), colInk, titles[ui.drawer]);
        dy += 34.0f * S;
        dl->AddLine(ImVec2(dx, dy), ImVec2(dx + dw, dy), colLine, 1.0f);
        dy += 18.0f * S;

        // one minimal slider: label left, value right, 3 px track below
        auto slider = [&](const char* id, const char* label, float* v, float lo, float hi,
                          const char* fmt, bool dimHint) {
            const float rowH = 48.0f * S;
            const ImVec2 mn(dx, dy);
            const ImVec2 mx(dx + dw, dy + rowH - 10.0f * S);
            char val[32];
            std::snprintf(val, sizeof(val), fmt, *v);
            dl->AddText(fontBody_, 13.0f * S, ImVec2(dx, dy), dimHint ? colInkDim : colInk, label);
            const float vw = textW(val);
            dl->AddText(fontSmall_, 12.0f * S, ImVec2(dx + dw - vw, dy + 1.0f * S), colInkDim, val);

            const float trackY = dy + 26.0f * S;
            const float trackX0 = dx;
            const float trackX1 = dx + dw;
            ImGui::SetCursorScreenPos(ImVec2(trackX0, trackY - 8.0f * S));
            ImGui::InvisibleButton(id, ImVec2(trackX1 - trackX0, 18.0f * S));
            if (ImGui::IsItemActive() && !dimHint) {
                const float mxp = ImGui::GetIO().MousePos.x;
                float t = (mxp - trackX0) / bwmax(1.0f, trackX1 - trackX0);
                t = bwclamp(t, 0.0f, 1.0f);
                *v = lo + (hi - lo) * t;
            }
            const float t = bwclamp((*v - lo) / (hi - lo), 0.0f, 1.0f);
            dl->AddRectFilled(ImVec2(trackX0, trackY - 1.5f * S),
                              ImVec2(trackX1, trackY + 1.5f * S), colLine, 2.0f * S);
            dl->AddRectFilled(ImVec2(trackX0, trackY - 1.5f * S),
                              ImVec2(trackX0 + (trackX1 - trackX0) * t, trackY + 1.5f * S),
                              dimHint ? colInkDim : colInk, 2.0f * S);
            const ImVec2 hp(trackX0 + (trackX1 - trackX0) * t, trackY);
            dl->AddCircleFilled(hp, 7.0f * S, colWhite, 20);
            dl->AddCircle(hp, 7.0f * S, dimHint ? colInkDim : colInk, 20, 1.4f);
            (void)mn;
            (void)mx;
            dy += rowH;
        };

        if (ui.drawer == 1) {
            slider("##s_smooth", "磨皮", &ui.params.smooth, 0.0f, 10.0f, "%.1f", false);
            slider("##s_white", "美白", &ui.params.white, 0.0f, 10.0f, "%.1f", false);
            slider("##s_sharp", "锐化补偿", &ui.params.sharpen, 0.0f, 10.0f, "%.1f", false);
            slider("##s_ruddy", "红润", &ui.params.ruddy, 0.0f, 10.0f, "%.1f", false);
        } else if (ui.drawer == 2) {
            // Four built-in portrait grades. They only re-mix colour, never
            // geometry, so the no-warp guarantee holds.
            static const char* kToneNames[4] = {"原色", "清透冷白", "暖光粉嫩", "高级质感"};
            const float pillGap = 8.0f * S;
            const float pillW = (dw - pillGap * 3.0f) * 0.25f;
            const float pillH = 30.0f * S;
            for (int i = 0; i < 4; ++i) {
                const ImVec2 mn(dx + i * (pillW + pillGap), dy);
                const ImVec2 mx(mn.x + pillW, mn.y + pillH);
                char id[32];
                std::snprintf(id, sizeof(id), "##tone%d", i);
                auto hit = probe(id, mn, mx);
                const bool sel = (ui.params.toneStyle == i);
                if (sel) {
                    dl->AddRectFilled(mn, mx, colSelBg, 6.0f * S);
                    dl->AddRect(mn, mx, colSelBorder, 6.0f * S, 0, 1.5f);
                } else {
                    dl->AddRectFilled(mn, mx, colWhite, 6.0f * S);
                    dl->AddRect(mn, mx, hit.first ? colInkDim : colLine, 6.0f * S, 0, 1.0f);
                }
                const float tw = textW(kToneNames[i]);
                dl->AddText(fontSmall_, 12.0f * S,
                            ImVec2(mn.x + (pillW - tw) * 0.5f, mn.y + 8.0f * S),
                            sel ? colInk : colInkDim, kToneNames[i]);
                if (hit.second) {
                    ui.params.toneStyle = i;
                    // Picking a style with no strength would look like a dead
                    // button, so give it a sensible default.
                    if (i != 0 && ui.params.toneStrength < 1.0f) ui.params.toneStrength = 4.0f;
                    if (i == 0) ui.params.toneStrength = 0.0f;
                }
            }
            dy += pillH + 14.0f * S;
            slider("##s_tonestr", "滤镜强度", &ui.params.toneStrength, 0.0f, 10.0f, "%.1f",
                   ui.params.toneStyle == 0);
            slider("##s_shadow", "阴影补光", &ui.params.shadowLift, 0.0f, 10.0f, "%.1f", false);
            slider("##s_glow", "柔光美肤", &ui.params.softGlow, 0.0f, 10.0f, "%.1f", false);
            slider("##s_warm", "色温", &ui.params.warmth, -5.0f, 5.0f, "%.1f", false);
            slider("##s_bright", "亮度", &ui.params.brightness, -1.0f, 1.0f, "%.2f", false);
        } else if (ui.drawer == 3) {
            char res[96];
            std::snprintf(res, sizeof(res), "当前采集 %dx%d · %d fps", imgWidth, imgHeight,
                          (int)(ui.fps + 0.5f));
            dl->AddText(fontSmall_, 12.0f * S, ImVec2(dx, dy), colInkDim, res);
            dy += 26.0f * S;

            // The camera only exposes 720p and 1080p (a 4:3 request silently
            // comes back as 1080p 16:9), so the drawer offers exactly those two.
            struct ResOpt {
                const char* label;
                int w, h;
            };
            const ResOpt opts[2] = {{"1080p  1920x1080", 1920, 1080}, {"720p  1280x720", 1280, 720}};
            for (int i = 0; i < 2; ++i) {
                const ImVec2 bMin(dx, dy);
                const ImVec2 bMax(dx + dw, dy + 34.0f * S);
                char id[32];
                std::snprintf(id, sizeof(id), "##res%d", i);
                auto hit = probe(id, bMin, bMax);
                const bool sel = (ui.capW == opts[i].w && ui.capH == opts[i].h);
                if (sel) {
                    dl->AddRectFilled(bMin, bMax, colSelBg, 8.0f * S);
                    dl->AddRect(bMin, bMax, colSelBorder, 8.0f * S, 0, 1.5f);
                } else {
                    dl->AddRectFilled(bMin, bMax, colWhite, 8.0f * S);
                    dl->AddRect(bMin, bMax, hit.first ? colInkDim : colLine, 8.0f * S, 0, 1.0f);
                }
                dl->AddText(fontBody_, 13.0f * S, ImVec2(bMin.x + 12.0f * S, bMin.y + 8.0f * S),
                            colInk, opts[i].label);
                if (hit.second && !sel) {
                    ui.capW = opts[i].w;
                    ui.capH = opts[i].h;
                    ui.restartNeeded = true;
                    // The hint below promises the value is written, so write it
                    // right away instead of waiting for another click on 保存.
                    ui.saveRequested = true;
                }
                dy += 40.0f * S;
            }
            if (ui.saveFailed) {
                dl->AddText(fontSmall_, 11.0f * S, ImVec2(dx, dy), IM_COL32(220, 68, 68, 255),
                            "无法写入 config.json，请检查目录权限。");
            } else if (ui.restartNeeded) {
                dl->AddText(fontSmall_, 11.0f * S, ImVec2(dx, dy), JellyU32(theme_.mintB),
                            "已保存到 config.json，重启程序生效。");
                dy += 16.0f * S;
                dl->AddText(fontSmall_, 11.0f * S, ImVec2(dx, dy), colInkDim,
                            "同一进程无法重开摄像头，必须重启。");
            } else {
                dl->AddText(fontSmall_, 11.0f * S, ImVec2(dx, dy), colInkDim,
                            "修改会写入 config.json，重启后生效。");
            }
        }
    }

    // ---- bottom bar ----------------------------------------------------
    {
        const float by = canvasY1;
        const float bh = botH;
        struct BotBtn {
            const char* label;
            int kind;  // 0 mirror, 1 hold
        };
        // 4:3 was dropped: this UVC has no 4:3 mode (a 1440x1080 request comes
        // back as 1080p). "硬件属性" was dropped too - the rail's 硬件 does the
        // same thing.
        const BotBtn btns[2] = {{"水平镜像", 0}, {"按住对比原画", 1}};
        float bx = 16.0f * S;
        for (int i = 0; i < 2; ++i) {
            const float w2 = textW(btns[i].label) + 24.0f * S;
            const ImVec2 mn(bx, by + 11.0f * S);
            const ImVec2 mx(bx + w2, by + bh - 11.0f * S);
            char id[32];
            std::snprintf(id, sizeof(id), "##bot%d", i);
            auto hit = probe(id, mn, mx);
            bool active = false;
            if (btns[i].kind == 0) active = ui.params.mirror;
            if (btns[i].kind == 1) active = ui.params.bypass;
            if (active) dl->AddRectFilled(mn, mx, colSelBg, 8.0f * S);
            else if (hit.first) dl->AddRectFilled(mn, mx, JellyU32(theme_.pillBg), 8.0f * S);
            dl->AddRect(mn, mx, active ? colSelBorder : colLine, 8.0f * S, 0, 1.0f);
            dl->AddText(fontBody_, 13.0f * S, ImVec2(mn.x + 12.0f * S, mn.y + 7.0f * S),
                        active ? colInk : colInkDim, btns[i].label);
            if (btns[i].kind == 0 && hit.second) ui.params.mirror = !ui.params.mirror;
            if (btns[i].kind == 1) ui.params.bypass = ImGui::IsItemActive();
            bx += w2 + 10.0f * S;
        }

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
