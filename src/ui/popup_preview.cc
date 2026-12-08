// ------------------------------------------------------------------
// popup_preview.cc
// ------------------------------------------------------------------
#include "ui/popup_preview.h"

#include <algorithm>
#include <cstring>

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <dwmapi.h>
#pragma comment(lib, "dwmapi.lib")

namespace {

constexpr wchar_t kPopupClass[] = L"BeautyVcamPopupPreviewWnd";
constexpr UINT kCmdToggleTopmost = 4101;
constexpr UINT kCmdResetSize = 4102;
constexpr UINT kCmdClosePopup = 4103;

}  // namespace

// ---------------------------------------------------------------------------
// Memory DC helpers
// ---------------------------------------------------------------------------

void PopupPreviewWindow::EnsureMemDC(HDC refDc, int cw, int ch) {
    if (memDc_ && memBmpW_ == cw && memBmpH_ == ch) return;
    ReleaseMemDC();
    memDc_ = CreateCompatibleDC(refDc);
    if (!memDc_) return;
    memBmp_ = CreateCompatibleBitmap(refDc, cw, ch);
    if (!memBmp_) { DeleteDC(memDc_); memDc_ = nullptr; return; }
    SelectObject(memDc_, memBmp_);
    memBmpW_ = cw;
    memBmpH_ = ch;
}

void PopupPreviewWindow::ReleaseMemDC() {
    if (memBmp_) { DeleteObject(memBmp_); memBmp_ = nullptr; }
    if (memDc_)  { DeleteDC(memDc_);     memDc_  = nullptr; }
    memBmpW_ = memBmpH_ = 0;
}

// ---------------------------------------------------------------------------
// Create / Destroy
// ---------------------------------------------------------------------------

bool PopupPreviewWindow::Create(int width, int height) {
    if (IsOpen()) {
        ShowWindow(hwnd_, SW_SHOWNOACTIVATE);
        return true;
    }

    HINSTANCE hInst = GetModuleHandleW(nullptr);
    WNDCLASSEXW wc = {};
    wc.cbSize = sizeof(wc);
    // No CS_HREDRAW | CS_VREDRAW: those force a full erase on every resize tick
    // and are the primary cause of the resize flicker.
    wc.style = CS_DBLCLKS;
    wc.lpfnWndProc = WndProc;
    wc.hInstance = hInst;
    wc.hIcon = static_cast<HICON>(LoadImageW(hInst, MAKEINTRESOURCEW(1), IMAGE_ICON,
                                             GetSystemMetrics(SM_CXICON),
                                             GetSystemMetrics(SM_CYICON), LR_DEFAULTCOLOR));
    wc.hIconSm = static_cast<HICON>(LoadImageW(hInst, MAKEINTRESOURCEW(1), IMAGE_ICON,
                                               GetSystemMetrics(SM_CXSMICON),
                                               GetSystemMetrics(SM_CYSMICON), LR_DEFAULTCOLOR));
    wc.hCursor = LoadCursorW(nullptr, reinterpret_cast<LPCWSTR>(IDC_SIZEALL));
    wc.hbrBackground = (HBRUSH)GetStockObject(BLACK_BRUSH);
    wc.lpszClassName = kPopupClass;
    RegisterClassExW(&wc);

    RECT work = {0, 0, 1280, 800};
    SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0);
    const int x = std::max((int)work.left + 20, (int)work.right - width - 28);
    const int y = std::max((int)work.top + 20, (int)work.bottom - height - 28);

    topmost_ = true;
    const DWORD exStyle = WS_EX_TOPMOST | WS_EX_TOOLWINDOW;
    // WS_THICKFRAME gives us the 8-direction resize hit-test via DefWindowProc.
    // WM_NCCALCSIZE returning 0 (below) removes the white non-client area
    // while keeping the resize border.
    const DWORD style = WS_POPUP | WS_THICKFRAME | WS_CLIPCHILDREN;
    hwnd_ = CreateWindowExW(exStyle, kPopupClass, L"清颜相机 · 悬浮预览", style, x, y, width,
                            height, nullptr, nullptr, hInst, this);
    if (!hwnd_) return false;

    // Win11 native round corners (no-op on Win10).
    DWORD pref = 2 /*DWMWCP_ROUND*/;
    DwmSetWindowAttribute(hwnd_, 33 /*DWMWA_WINDOW_CORNER_PREFERENCE*/, &pref, sizeof(pref));

    ShowWindow(hwnd_, SW_SHOWNOACTIVATE);
    UpdateWindow(hwnd_);
    return true;
}

void PopupPreviewWindow::Destroy() {
    if (hwnd_) {
        HWND h = hwnd_;
        hwnd_ = nullptr;
        if (IsWindow(h)) DestroyWindow(h);
    }
    ReleaseMemDC();
    bgra_.clear();
    imgW_ = 0;
    imgH_ = 0;
}

void PopupPreviewWindow::SetTopmost(bool topmost) {
    topmost_ = topmost;
    if (IsOpen()) {
        SetWindowPos(hwnd_, topmost_ ? HWND_TOPMOST : HWND_NOTOPMOST, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    }
}

// ---------------------------------------------------------------------------
// PresentRgba – called from the render thread ~20 Hz
// ---------------------------------------------------------------------------

void PopupPreviewWindow::PresentRgba(const uint8_t* rgba, int w, int h) {
    if (!IsOpen() || !rgba || w <= 0 || h <= 0) return;

    if (w > 0 && h > 0) srcAspect_ = (float)w / (float)h;

    // Downsample 2x when source >= 1280px so GDI copy & stretch stay < 0.25 ms.
    const int step = (w >= 1280) ? 2 : 1;
    const int dw = w / step;
    const int dh = h / step;
    if (dw <= 0 || dh <= 0) return;

    const size_t needed = (size_t)dw * dh * 4;
    if (bgra_.size() != needed) bgra_.resize(needed);
    imgW_ = dw;
    imgH_ = dh;

    for (int row = 0; row < dh; ++row) {
        const uint8_t* srcRow = rgba + (size_t)(row * step) * w * 4;
        uint8_t* dstRow = bgra_.data() + (size_t)row * dw * 4;
        if (step == 1) {
            for (int col = 0; col < dw; ++col) {
                dstRow[col * 4 + 0] = srcRow[col * 4 + 2];
                dstRow[col * 4 + 1] = srcRow[col * 4 + 1];
                dstRow[col * 4 + 2] = srcRow[col * 4 + 0];
                dstRow[col * 4 + 3] = 255;
            }
        } else {
            for (int col = 0; col < dw; ++col) {
                const uint8_t* s = srcRow + (size_t)(col * 2) * 4;
                dstRow[col * 4 + 0] = s[2];
                dstRow[col * 4 + 1] = s[1];
                dstRow[col * 4 + 2] = s[0];
                dstRow[col * 4 + 3] = 255;
            }
        }
    }

    InvalidateRect(hwnd_, nullptr, FALSE);
}

// ---------------------------------------------------------------------------
// Paint – all drawing goes to memDc_, then one BitBlt to screen hdc
// ---------------------------------------------------------------------------

void PopupPreviewWindow::Paint(HDC hdc) {
    RECT rc = {};
    GetClientRect(hwnd_, &rc);
    const int cw = rc.right - rc.left;
    const int ch = rc.bottom - rc.top;
    if (cw <= 0 || ch <= 0) return;

    EnsureMemDC(hdc, cw, ch);
    HDC dc = memDc_ ? memDc_ : hdc;  // fall back to direct draw if OOM

    HBRUSH bgBrush = CreateSolidBrush(RGB(22, 24, 28));

    if (imgW_ <= 0 || imgH_ <= 0 || bgra_.empty()) {
        RECT full = {0, 0, cw, ch};
        FillRect(dc, &full, bgBrush);
        DeleteObject(bgBrush);
        if (memDc_) BitBlt(hdc, 0, 0, cw, ch, memDc_, 0, 0, SRCCOPY);
        return;
    }

    // The popup always fills its entire client area: WM_SIZING locks the aspect
    // ratio so the client rect IS already the right ratio, zero letterbox needed.
    const int dx = 0, dy = 0, dw = cw, dh = ch;

    BITMAPINFO bmi = {};
    bmi.bmiHeader.biSize        = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth       = imgW_;
    bmi.bmiHeader.biHeight      = -imgH_;  // top-down
    bmi.bmiHeader.biPlanes      = 1;
    bmi.bmiHeader.biBitCount    = 32;
    bmi.bmiHeader.biCompression = BI_RGB;

    SetStretchBltMode(dc, HALFTONE);
    SetBrushOrgEx(dc, 0, 0, nullptr);
    StretchDIBits(dc, dx, dy, dw, dh, 0, 0, imgW_, imgH_,
                  bgra_.data(), &bmi, DIB_RGB_COLORS, SRCCOPY);

    // 1 px crisp border drawn last so it always sits on top of the video.
    HPEN pen = CreatePen(PS_SOLID, 1, topmost_ ? RGB(245, 200, 56) : RGB(80, 86, 100));
    HGDIOBJ oldPen   = SelectObject(dc, pen);
    HGDIOBJ oldBrush = SelectObject(dc, GetStockObject(NULL_BRUSH));
    Rectangle(dc, 0, 0, cw, ch);
    SelectObject(dc, oldBrush);
    SelectObject(dc, oldPen);
    DeleteObject(pen);
    DeleteObject(bgBrush);

    if (memDc_) BitBlt(hdc, 0, 0, cw, ch, memDc_, 0, 0, SRCCOPY);
}

// ---------------------------------------------------------------------------
// WndProc
// ---------------------------------------------------------------------------

LRESULT CALLBACK PopupPreviewWindow::WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    PopupPreviewWindow* self = nullptr;
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
        self = reinterpret_cast<PopupPreviewWindow*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, (LONG_PTR)self);
    } else {
        self = reinterpret_cast<PopupPreviewWindow*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    }
    if (self) return self->HandleMsg(hwnd, msg, wParam, lParam);
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

LRESULT PopupPreviewWindow::HandleMsg(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {

        // ---- Eliminate non-client area (white title bar + border) --------
        case WM_NCCALCSIZE:
            // When wParam == TRUE Windows passes a NCCALCSIZE_PARAMS and
            // expects us to fill in the client rect.  Returning 0 means
            // "client rect == window rect" – zero NC area, zero white bar.
            // The resize border still works because WS_THICKFRAME keeps the
            // hit-test code in DefWindowProc.
            if (wParam) return 0;
            return DefWindowProcW(hwnd, msg, wParam, lParam);

        // ---- Lock aspect ratio while dragging a resize border ------------
        case WM_SIZING: {
            RECT* r = reinterpret_cast<RECT*>(lParam);
            int w = r->right  - r->left;
            int h = r->bottom - r->top;
            if (w <= 0) w = 1;
            if (h <= 0) h = 1;
            const float asp = (srcAspect_ > 0.1f) ? srcAspect_ : (16.0f / 9.0f);

            // Decide which dimension to anchor to depending on drag edge.
            const bool lockByWidth =
                (wParam == WMSZ_LEFT || wParam == WMSZ_RIGHT ||
                 wParam == WMSZ_TOPLEFT || wParam == WMSZ_TOPRIGHT ||
                 wParam == WMSZ_BOTTOMLEFT || wParam == WMSZ_BOTTOMRIGHT)
                    ? (std::abs(w / asp - h) < std::abs(h * asp - w))
                    : false;

            if (wParam == WMSZ_TOP || wParam == WMSZ_BOTTOM) {
                // Dragging top/bottom: adjust width to match.
                int newW = (int)(h * asp + 0.5f);
                r->right = r->left + newW;
            } else if (wParam == WMSZ_LEFT || wParam == WMSZ_RIGHT) {
                // Dragging left/right: adjust height to match.
                int newH = (int)(w / asp + 0.5f);
                if (wParam == WMSZ_TOP || wParam == WMSZ_TOPLEFT || wParam == WMSZ_TOPRIGHT)
                    r->top = r->bottom - newH;
                else
                    r->bottom = r->top + newH;
            } else {
                // Corner drag: anchor the larger delta dimension.
                if (lockByWidth) {
                    int newH = (int)(w / asp + 0.5f);
                    if (wParam == WMSZ_TOPLEFT || wParam == WMSZ_TOPRIGHT)
                        r->top = r->bottom - newH;
                    else
                        r->bottom = r->top + newH;
                } else {
                    int newW = (int)(h * asp + 0.5f);
                    if (wParam == WMSZ_TOPLEFT || wParam == WMSZ_BOTTOMLEFT)
                        r->left = r->right - newW;
                    else
                        r->right = r->left + newW;
                }
            }
            return TRUE;
        }

        case WM_SIZE:
            // Client size changed: invalidate the memDC so EnsureMemDC rebuilds it.
            ReleaseMemDC();
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;

        case WM_ERASEBKGND:
            return 1;  // handled in Paint

        case WM_PAINT: {
            PAINTSTRUCT ps = {};
            HDC hdc = BeginPaint(hwnd, &ps);
            Paint(hdc);
            EndPaint(hwnd, &ps);
            return 0;
        }

        case WM_NCHITTEST: {
            LRESULT hit = DefWindowProcW(hwnd, msg, wParam, lParam);
            if (hit == HTCLIENT) {
                POINT pt = {(short)LOWORD(lParam), (short)HIWORD(lParam)};
                ScreenToClient(hwnd, &pt);
                RECT rc = {};
                GetClientRect(hwnd, &rc);
                const int b = 8;
                const bool l  = pt.x < b;
                const bool r  = pt.x >= rc.right  - b;
                const bool t  = pt.y < b;
                const bool bt = pt.y >= rc.bottom - b;
                if (t  && l)  return HTTOPLEFT;
                if (t  && r)  return HTTOPRIGHT;
                if (bt && l)  return HTBOTTOMLEFT;
                if (bt && r)  return HTBOTTOMRIGHT;
                if (l)        return HTLEFT;
                if (r)        return HTRIGHT;
                if (t)        return HTTOP;
                if (bt)       return HTBOTTOM;
                return HTCAPTION;  // drag anywhere inside to move
            }
            return hit;
        }

        case WM_NCLBUTTONDBLCLK:
        case WM_LBUTTONDBLCLK:
            Destroy();
            return 0;

        case WM_NCRBUTTONUP:
        case WM_RBUTTONUP: {
            POINT pt = {};
            GetCursorPos(&pt);
            HMENU menu = CreatePopupMenu();
            AppendMenuW(menu, MF_STRING | (topmost_ ? MF_CHECKED : 0), kCmdToggleTopmost,
                        L"置顶显示");
            AppendMenuW(menu, MF_STRING, kCmdResetSize, L"恢复默认大小 (384×216)");
            AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
            AppendMenuW(menu, MF_STRING, kCmdClosePopup, L"关闭悬浮窗");
            SetForegroundWindow(hwnd);
            const UINT cmd =
                TrackPopupMenu(menu, TPM_RETURNCMD | TPM_RIGHTBUTTON, pt.x, pt.y, 0, hwnd, nullptr);
            DestroyMenu(menu);
            if (cmd == kCmdToggleTopmost) {
                SetTopmost(!topmost_);
            } else if (cmd == kCmdResetSize) {
                // Reset to exactly 16:9 at the default size.
                SetWindowPos(hwnd, nullptr, 0, 0, 384, 216,
                             SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
            } else if (cmd == kCmdClosePopup) {
                Destroy();
            }
            return 0;
        }

        case WM_GETMINMAXINFO: {
            auto* mmi = reinterpret_cast<MINMAXINFO*>(lParam);
            mmi->ptMinTrackSize.x = 160;
            mmi->ptMinTrackSize.y = 90;
            return 0;
        }

        case WM_DESTROY:
            ReleaseMemDC();
            if (hwnd_ == hwnd) hwnd_ = nullptr;
            return 0;

        default:
            return DefWindowProcW(hwnd, msg, wParam, lParam);
    }
}
