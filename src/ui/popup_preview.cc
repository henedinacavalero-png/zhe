// ------------------------------------------------------------------
// popup_preview.cc
// ------------------------------------------------------------------
#include "ui/popup_preview.h"

#include <algorithm>
#include <cstring>

namespace {

constexpr wchar_t kPopupClass[] = L"BeautyVcamPopupPreviewWnd";
constexpr UINT kCmdToggleTopmost = 4101;
constexpr UINT kCmdResetSize = 4102;
constexpr UINT kCmdClosePopup = 4103;

}  // namespace

bool PopupPreviewWindow::Create(int width, int height) {
    if (IsOpen()) {
        ShowWindow(hwnd_, SW_SHOWNOACTIVATE);
        return true;
    }

    HINSTANCE hInst = GetModuleHandleW(nullptr);
    WNDCLASSEXW wc = {};
    wc.cbSize = sizeof(wc);
    wc.style = CS_DBLCLKS | CS_HREDRAW | CS_VREDRAW;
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
    const DWORD style = WS_POPUP | WS_THICKFRAME | WS_CLIPCHILDREN;
    hwnd_ = CreateWindowExW(exStyle, kPopupClass, L"清颜相机 · 悬浮预览", style, x, y, width,
                            height, nullptr, nullptr, hInst, this);
    if (!hwnd_) return false;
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

void PopupPreviewWindow::PresentRgba(const uint8_t* rgba, int w, int h) {
    if (!IsOpen() || !rgba || w <= 0 || h <= 0) return;

    // Downsample 2x when source is >= 1280px wide so GDI copy & stretch stay <0.25 ms.
    const int step = (w >= 1280) ? 2 : 1;
    const int dw = w / step;
    const int dh = h / step;
    if (dw <= 0 || dh <= 0) return;

    const size_t needed = (size_t)dw * dh * 4;
    if (bgra_.size() != needed) bgra_.resize(needed);
    imgW_ = dw;
    imgH_ = dh;

    for (int y = 0; y < dh; ++y) {
        const uint8_t* srcRow = rgba + (size_t)(y * step) * w * 4;
        uint8_t* dstRow = bgra_.data() + (size_t)y * dw * 4;
        if (step == 1) {
            for (int x = 0; x < dw; ++x) {
                dstRow[x * 4 + 0] = srcRow[x * 4 + 2];
                dstRow[x * 4 + 1] = srcRow[x * 4 + 1];
                dstRow[x * 4 + 2] = srcRow[x * 4 + 0];
                dstRow[x * 4 + 3] = 255;
            }
        } else {
            for (int x = 0; x < dw; ++x) {
                const uint8_t* s = srcRow + (size_t)(x * 2) * 4;
                dstRow[x * 4 + 0] = s[2];
                dstRow[x * 4 + 1] = s[1];
                dstRow[x * 4 + 2] = s[0];
                dstRow[x * 4 + 3] = 255;
            }
        }
    }

    InvalidateRect(hwnd_, nullptr, FALSE);
}

void PopupPreviewWindow::Paint(HDC hdc) {
    RECT rc = {};
    GetClientRect(hwnd_, &rc);
    const int cw = rc.right - rc.left;
    const int ch = rc.bottom - rc.top;
    if (cw <= 0 || ch <= 0) return;

    HBRUSH bgBrush = CreateSolidBrush(RGB(22, 24, 28));
    if (imgW_ <= 0 || imgH_ <= 0 || bgra_.empty()) {
        FillRect(hdc, &rc, bgBrush);
        DeleteObject(bgBrush);
        return;
    }

    // Aspect-preserving fit inside client rect
    const double srcAsp = (double)imgW_ / (double)imgH_;
    const double dstAsp = (double)cw / (double)ch;
    int dw = cw, dh = ch, dx = 0, dy = 0;
    if (dstAsp > srcAsp) {
        dw = (int)(ch * srcAsp + 0.5);
        dx = (cw - dw) / 2;
    } else {
        dh = (int)(cw / srcAsp + 0.5);
        dy = (ch - dh) / 2;
    }

    // Fill letterbox strips if aspect differs
    if (dx > 0) {
        RECT l = {0, 0, dx, ch};
        RECT r = {dx + dw, 0, cw, ch};
        FillRect(hdc, &l, bgBrush);
        FillRect(hdc, &r, bgBrush);
    }
    if (dy > 0) {
        RECT t = {0, 0, cw, dy};
        RECT b = {0, dy + dh, cw, ch};
        FillRect(hdc, &t, bgBrush);
        FillRect(hdc, &b, bgBrush);
    }
    DeleteObject(bgBrush);

    BITMAPINFO bmi = {};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = imgW_;
    bmi.bmiHeader.biHeight = -imgH_;  // top-down
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;

    SetStretchBltMode(hdc, HALFTONE);
    SetBrushOrgEx(hdc, 0, 0, nullptr);
    StretchDIBits(hdc, dx, dy, dw, dh, 0, 0, imgW_, imgH_, bgra_.data(), &bmi, DIB_RGB_COLORS,
                  SRCCOPY);

    // Subtle crisp border so the floating window reads cleanly over white PPT slides
    HPEN pen = CreatePen(PS_SOLID, 1, topmost_ ? RGB(245, 200, 56) : RGB(120, 126, 138));
    HGDIOBJ oldPen = SelectObject(hdc, pen);
    HGDIOBJ oldBrush = SelectObject(hdc, GetStockObject(NULL_BRUSH));
    Rectangle(hdc, 0, 0, cw, ch);
    SelectObject(hdc, oldBrush);
    SelectObject(hdc, oldPen);
    DeleteObject(pen);
}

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
        case WM_ERASEBKGND:
            return 1;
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
                // Allow dragging anywhere inside the preview, while keeping border resize
                POINT pt = {(short)LOWORD(lParam), (short)HIWORD(lParam)};
                ScreenToClient(hwnd, &pt);
                RECT rc = {};
                GetClientRect(hwnd, &rc);
                const int b = 8;
                const bool l = pt.x < b, r = pt.x >= rc.right - b;
                const bool t = pt.y < b, bt = pt.y >= rc.bottom - b;
                if (t && l) return HTTOPLEFT;
                if (t && r) return HTTOPRIGHT;
                if (bt && l) return HTBOTTOMLEFT;
                if (bt && r) return HTBOTTOMRIGHT;
                if (l) return HTLEFT;
                if (r) return HTRIGHT;
                if (t) return HTTOP;
                if (bt) return HTBOTTOM;
                return HTCAPTION;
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
                SetWindowPos(hwnd, nullptr, 0, 0, 384, 216,
                             SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
            } else if (cmd == kCmdClosePopup) {
                Destroy();
            }
            return 0;
        }
        case WM_GETMINMAXINFO: {
            auto* mmi = reinterpret_cast<MINMAXINFO*>(lParam);
            mmi->ptMinTrackSize.x = 200;
            mmi->ptMinTrackSize.y = 112;
            return 0;
        }
        case WM_DESTROY:
            if (hwnd_ == hwnd) hwnd_ = nullptr;
            return 0;
        default:
            return DefWindowProcW(hwnd, msg, wParam, lParam);
    }
}
