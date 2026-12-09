// ------------------------------------------------------------------
// popup_preview.h - Independent always-on-top floating mini preview
//
// Zero D3D11/ImGui context sharing issues: uses a dedicated lightweight
// Win32 WS_POPUP|WS_THICKFRAME window with HALFTONE StretchDIBits so
// teachers can monitor their live camera while presenting full-screen
// PPT or teaching software. Drag anywhere to move, drag border to
// resize, right-click for Always-on-Top / Close, double-click to close.
// ------------------------------------------------------------------
#pragma once

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <cstdint>
#include <vector>

class PopupPreviewWindow {
public:
    PopupPreviewWindow() = default;
    ~PopupPreviewWindow() { Destroy(); }

    bool Create(int width = 384, int height = 216);
    void Destroy();

    bool IsOpen() const { return hwnd_ != nullptr && IsWindow(hwnd_); }
    bool IsTopmost() const { return topmost_; }
    void SetTopmost(bool topmost);

    // Updates the displayed frame from top-down RGBA8 (throttled safely by caller).
    void PresentRgba(const uint8_t* rgba, int w, int h);

private:
    static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
    LRESULT HandleMsg(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
    void Paint(HDC hdc);
    // Keep the current monitor and long-edge size when the output aspect changes.
    void FitToSource(int longEdge);
    // Ensures the off-screen (double-buffer) DC matches the current client size.
    void EnsureMemDC(HDC refDc, int cw, int ch);
    void ReleaseMemDC();

    HWND hwnd_ = nullptr;
    bool topmost_ = true;
    int imgW_ = 0;
    int imgH_ = 0;
    std::vector<uint8_t> bgra_;  // top-down BGRA32 for StretchDIBits

    // GDI double-buffer (rebuilt only on client resize).
    HDC     memDc_    = nullptr;
    HBITMAP memBmp_   = nullptr;
    int     memBmpW_  = 0;
    int     memBmpH_  = 0;

    // Aspect ratio of the video source (set when first frame arrives).
    float srcAspect_ = 16.0f / 9.0f;
};
