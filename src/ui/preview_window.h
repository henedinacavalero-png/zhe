// ------------------------------------------------------------------
// preview_window.h - Win32 + DirectX11 + ImGui control panel
//
// A separate GL-free window on purpose: GPUPixel creates its own hidden
// OpenGL context internally, so our UI must not touch GL.
// ------------------------------------------------------------------
#pragma once

#ifndef NOMINMAX
#define NOMINMAX  // keep std::min / std::max usable next to windows.h
#endif

#include <windows.h>
#include <d3d11.h>
#include <shellapi.h>

#include <cstdint>
#include <string>
#include <vector>

#include "beauty/beauty_engine.h"
#include "capture/camera_props.h"
#include "ui/ui_theme.h"

struct UiState {
    BeautyParams params;
    std::vector<std::string> devices;
    int deviceIndex = 0;
    bool deviceChanged = false;   // user picked another camera
    bool saveRequested = false;   // "保存为默认配置"
    bool nativePropsRequested = false;  // "画面调整…" -> open the driver property sheet
    bool pushEnabled = true;
    bool pushConnected = false;
    unsigned long long sentFrames = 0;
    std::string status;
    CameraProps* props = nullptr;   // hardware controls of the live camera (may be null)

    // --- minimal layout state ---
    int drawer = 0;          // 0 = collapsed, 1 美颜, 2 色彩, 3 基础
    int outW = 0;            // engine output size, shown in the status pill
    int outH = 0;
    float fps = 0.0f;
    int capW = 1920;         // requested capture size (1080p default)
    int capH = 1080;
    bool restartNeeded = false;  // capture setting changed; needs a restart
    uint64_t frameStamp = 0;     // bumped by the app once per processed frame
};

class PreviewWindow {
public:
    bool Create(const wchar_t* title, int width, int height, bool startHidden);
    void Destroy();

    // Renders one UI frame. Returns false when the window has been closed.
    bool Pump(UiState& ui, const uint8_t* rgba, int imgWidth, int imgHeight);

    bool ShouldClose() const { return closed_; }
    void ShowFromTray();

    // Window handle, used as the owner of modal driver dialogs.
    HWND Handle() const { return hwnd_; }

    // Shared with the standalone hardware window (one D3D11 device).
    ID3D11Device* Device() const { return device_; }
    ID3D11DeviceContext* Context() const { return context_; }

private:
    bool CreateDeviceAndSwapChain(int width, int height);
    void CreateRenderTarget();
    void ReleaseRenderTarget();
    bool EnsureTexture(int width, int height);
    void UpdateTexture(const uint8_t* rgba, int width, int height);
    void LoadFonts(float scale);
    void HandleResize();
    void AddTrayIcon();
    void RemoveTrayIcon();

public:
    // called from the window procedure
    void OnWindowResize() { resizePending_ = true; }
    void OnTrayMessage(LPARAM lParam);
    void OnCommand(WPARAM wParam);

private:
    HWND                        hwnd_ = nullptr;
    HICON                       icon_ = nullptr;
    ID3D11Device*               device_ = nullptr;
    ID3D11DeviceContext*        context_ = nullptr;
    IDXGISwapChain*             swapChain_ = nullptr;
    ID3D11RenderTargetView*     renderTarget_ = nullptr;
    ID3D11Texture2D*            frameTexture_ = nullptr;
    ID3D11ShaderResourceView*   frameSrv_ = nullptr;
    uint64_t                    lastFrameStamp_ = 0;
    int                         texWidth_ = 0;
    int                         texHeight_ = 0;
    int                         clientWidth_ = 0;
    int                         clientHeight_ = 0;
    bool                        resizePending_ = false;
    bool                        closed_ = false;
    bool                        imguiReady_ = false;
    bool                        trayAdded_ = false;
    JellyTheme                  theme_;
    ImFont*                     fontBody_ = nullptr;
    ImFont*                     fontSmall_ = nullptr;
    ImFont*                     fontTitle_ = nullptr;
};