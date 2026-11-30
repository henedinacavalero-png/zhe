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
    wcscpy_s(nid.szTip, L"美颜虚拟摄像头");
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
    ShowWindow(hwnd_, SW_SHOW);
    SetForegroundWindow(hwnd_);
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
    context_->Unmap(frameTexture_, 0);
}

bool PreviewWindow::Pump(UiState& ui, const uint8_t* rgba, int imgWidth, int imgHeight) {
    if (closed_) return false;

    if (resizePending_) {
        resizePending_ = false;
        HandleResize();
    }

    if (rgba && imgWidth > 0) UpdateTexture(rgba, imgWidth, imgHeight);

    ImGui_ImplDX11_NewFrame();
    ImGui_ImplWin32_NewFrame();
    ImGui::NewFrame();
    // Jelly canvas: vertical ice-blue gradient behind every window.
    {
        ImDrawList* bg = ImGui::GetBackgroundDrawList();
        const ImVec2 a(0, 0);
        const ImVec2 b((float)clientWidth_, (float)clientHeight_);
        bg->AddRectFilledMultiColor(a, b, JellyU32(theme_.canvasTop), JellyU32(theme_.canvasTop),
                                    JellyU32(theme_.canvasBottom), JellyU32(theme_.canvasBottom));
    }

    // The panel is a fixed number of rows; at 150% DPI those rows are 1.5x
    // taller, so the height has to scale too or the last row gets clipped.
    float panelHeight = (float)clientHeight_ * 0.45f;
    const float panelMax = 330.0f * theme_.s;
    const float panelMin = 230.0f * theme_.s;
    if (panelHeight > panelMax) panelHeight = panelMax;
    if (panelHeight < panelMin) panelHeight = panelMin;
    if (panelHeight > (float)clientHeight_ - 200.0f) panelHeight = (float)clientHeight_ - 200.0f;
    const float previewHeight = (float)clientHeight_ - panelHeight;

    ImGui::SetNextWindowPos(ImVec2(0, 0));
    ImGui::SetNextWindowSize(ImVec2((float)clientWidth_, previewHeight));
    ImGui::Begin("##preview", nullptr,
                 ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize |
                     ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoScrollbar |
                     ImGuiWindowFlags_NoBringToFrontOnFocus | ImGuiWindowFlags_NoBackground);

    if (frameSrv_ && imgWidth > 0 && imgHeight > 0) {
        const float availW = (float)clientWidth_ - 8.0f;
        const float availH = previewHeight - 8.0f;
        const float imgAspect = (float)imgWidth / (float)imgHeight;
        float drawW = availW;
        float drawH = drawW / imgAspect;
        if (drawH > availH) {
            drawH = availH;
            drawW = drawH * imgAspect;
        }
        const float offX = ((float)clientWidth_ - drawW) * 0.5f;
        const float offY = (previewHeight - drawH) * 0.5f;
        ImGui::SetCursorPos(ImVec2(offX, offY));
        // GPUPixel's readback buffer is top-down, which is what DXGI expects
        ImGui::Image((ImTextureID)(intptr_t)frameSrv_, ImVec2(drawW, drawH));
    } else {
        ImGui::SetCursorPos(ImVec2(20, 20));
        ImGui::TextUnformatted("等待摄像头画面 ...");
    }
    ImGui::End();

    ImGui::SetNextWindowPos(ImVec2(0, previewHeight));
    ImGui::SetNextWindowSize(ImVec2((float)clientWidth_, panelHeight));
    ImGui::Begin("##panel", nullptr,
                 ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize |
                     ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoBringToFrontOnFocus);

    // ---- control panel (jelly palette, stock ImGui controls) ----
    // NOTE: the hand-drawn jelly widgets in ui/jelly_widgets.cc are compiled but
    // not wired yet: the first integration crashed in the panel (fault offset
    // 0x25188) and needs a separate debugging pass. Stock controls + the jelly
    // style already give the light look without that risk.
    ImGui::TextUnformatted(ui.status.c_str());
    ImGui::Spacing();

    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted("摄像头");
    ImGui::SameLine(88.0f * theme_.s);
    ImGui::SetNextItemWidth(300.0f * theme_.s);
    const char* current = (ui.deviceIndex >= 0 && ui.deviceIndex < (int)ui.devices.size())
                              ? ui.devices[ui.deviceIndex].c_str()
                              : "(未找到摄像头)";
    if (ImGui::BeginCombo("##device", current)) {
        for (int i = 0; i < (int)ui.devices.size(); ++i) {
            const bool selected = (i == ui.deviceIndex);
            if (ImGui::Selectable(ui.devices[i].c_str(), selected)) {
                if (i != ui.deviceIndex) {
                    ui.deviceIndex = i;
                    ui.deviceChanged = true;
                }
            }
            if (selected) ImGui::SetItemDefaultFocus();
        }
        ImGui::EndCombo();
    }
    ImGui::SameLine();
    if (ImGui::Button("保存为默认配置")) ui.saveRequested = true;
    ImGui::SameLine();
    if (ImGui::Button("画面调整")) ui.nativePropsRequested = true;
    if (ImGui::IsItemHovered()) ImGui::SetTooltip("打开摄像头驱动自带的属性页");

    const Preset activePreset = MatchPreset(ui.params);
    const Preset kPresetButtons[] = {Preset::Natural, Preset::Fresh, Preset::Backlight,
                                     Preset::Original};
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted("预设");
    ImGui::SameLine(88.0f * theme_.s);
    for (int i = 0; i < 4; ++i) {
        const Preset p = kPresetButtons[i];
        const bool active = (activePreset == p);
        if (JellyPill(PresetLabelZh(p), active, theme_)) {
            ApplyPreset(p, ui.params);
            ui.params.bypass = false;
        }
        ImGui::SameLine();
    }
    JellyButton("按住对比原画", JellyKind::Yellow, theme_);
    ui.params.bypass = ImGui::IsItemActive();
    if (ImGui::IsItemHovered()) ImGui::SetTooltip("按住看未经美颜的原画面，松开恢复");
    if (ui.params.bypass) {
        ImGui::SameLine();
        ImGui::TextColored(theme_.amber, "正在显示原画");
    }

    ImGui::Spacing();
    ImGui::TextDisabled("美颜与画质");
    ImGui::SetNextItemWidth(240.0f * theme_.s);
    JellySlider("磨皮", &ui.params.smooth, 0.0f, 10.0f, "%.1f", theme_);
    ImGui::SameLine();
    ImGui::SetNextItemWidth(240.0f * theme_.s);
    JellySlider("美白", &ui.params.white, 0.0f, 10.0f, "%.1f", theme_);
    ImGui::SameLine();
    ImGui::SetNextItemWidth(240.0f * theme_.s);
    JellySlider("锐化补偿", &ui.params.sharpen, 0.0f, 10.0f, "%.1f", theme_);
    if (ImGui::IsItemHovered()) ImGui::SetTooltip("磨皮让五官发糊时用它找回细节");

    ImGui::SetNextItemWidth(240.0f * theme_.s);
    JellySlider("亮度", &ui.params.brightness, -1.0f, 1.0f, "%.2f", theme_);
    ImGui::SameLine();
    ImGui::SetNextItemWidth(240.0f * theme_.s);
    JellySlider("红润", &ui.params.ruddy, 0.0f, 10.0f, "%.1f", theme_);
    if (ImGui::IsItemHovered()) ImGui::SetTooltip("提气色：只给皮肤加暖调，灰白背景不变");
    ImGui::SameLine();
    ImGui::Checkbox("水平镜像##mirror", &ui.params.mirror);
    ImGui::Spacing();
    ImGui::TextDisabled("美型");
    ImGui::SetNextItemWidth(240.0f * theme_.s);
    JellySlider("瘦脸", &ui.params.slimFace, 0.0f, 10.0f, "%.1f", theme_);
    ImGui::SameLine();
    ImGui::SetNextItemWidth(240.0f * theme_.s);
    JellySlider("大眼", &ui.params.bigEye, 0.0f, 10.0f, "%.1f", theme_);
    ImGui::SameLine();
    ImGui::SetNextItemWidth(240.0f * theme_.s);
    JellySlider("下巴", &ui.params.chin, 0.0f, 10.0f, "%.1f", theme_);
    ImGui::SameLine();
    ImGui::SetNextItemWidth(240.0f * theme_.s);
    JellySlider("瘦鼻", &ui.params.noseSlim, 0.0f, 10.0f, "%.1f", theme_);

    ImGui::Spacing();
    ImGui::TextDisabled("淡妆");
    ImGui::SetNextItemWidth(240.0f * theme_.s);
    JellySlider("口红", &ui.params.lipstick, 0.0f, 10.0f, "%.1f", theme_);
    ImGui::SameLine();
    for (int i = 0; i < 4; ++i) {
        const bool sel = (ui.params.lipstickColor == i);
        if (sel) ImGui::PushStyleColor(ImGuiCol_Button, theme_.blueB);
        char lbl[24];
        std::snprintf(lbl, sizeof(lbl), "%s##lip%d", kLipNames[i], i);
        if (ImGui::Button(lbl)) ui.params.lipstickColor = i;
        if (sel) ImGui::PopStyleColor();
        if (i < 3) ImGui::SameLine();
    }
    ImGui::SameLine();
    ImGui::SetNextItemWidth(240.0f * theme_.s);
    JellySlider("腮红", &ui.params.blusher, 0.0f, 10.0f, "%.1f", theme_);
    ImGui::SameLine();
    ImGui::SetNextItemWidth(240.0f * theme_.s);
    JellySlider("亮眼", &ui.params.brightEye, 0.0f, 10.0f, "%.1f", theme_);

    if (ui.pushEnabled) {
        ImGui::SameLine(520.0f * theme_.s);
        ImGui::TextColored(ui.pushConnected ? theme_.mintB : theme_.amber, "%s（已发送 %llu 帧）",
                           ui.pushConnected ? "推流中：客户端已连接" : "推流中：等待客户端连接",
                           ui.sentFrames);
    } else {
        ImGui::SameLine(520.0f * theme_.s);
        ImGui::TextDisabled("推流已关闭");
    }
    ImGui::TextDisabled("美型与淡妆依赖 468 点关键点，未检测到人脸时自动淡出");

    // Diagnostic: prove the sliders actually write the params the engine reads.
    {
        static BeautyParams lastLogged{};
        static bool loggedOnce = false;
        const BeautyParams& q = ui.params;
        const bool changed = !loggedOnce || fabsf(q.smooth - lastLogged.smooth) > 0.02f ||
                             fabsf(q.white - lastLogged.white) > 0.02f ||
                             fabsf(q.brightness - lastLogged.brightness) > 0.02f ||
                             fabsf(q.sharpen - lastLogged.sharpen) > 0.02f || q.mirror != lastLogged.mirror;
        if (changed) {
            Logf("[UI] params smooth=%.2f white=%.2f bright=%.3f sharpen=%.2f mirror=%d", q.smooth,
                 q.white, q.brightness, q.sharpen, (int)q.mirror);
            lastLogged = q;
            loggedOnce = true;
        }
    }
    ImGui::End();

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
