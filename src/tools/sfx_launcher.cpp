// ------------------------------------------------------------------
// sfx_launcher.cpp - Double-click-to-run single-file launcher for 清颜相机.
//
// Zero-admin, zero-console (/SUBSYSTEM:WINDOWS), static CRT (/MT).
// Uses Windows built-in LZMS decompressor (cabinet.dll) to extract the
// appended bundle into %LocalAppData%\QingyanCamera on first run (or upgrade)
// with a clean Win32 progress window, creates a Desktop shortcut "清颜相机.lnk",
// and immediately launches beauty_vcam.exe.
//
// Subsequent double-clicks match .sfx_stamp and launch beauty_vcam.exe in <50ms.
//
// Automated verification flags:
//   --extract-to=<dir>   extract bundle to <dir> instead of %LocalAppData%
//   --no-launch          do not launch beauty_vcam.exe after extracting
//   --no-shortcut        do not create Desktop shortcut
// ------------------------------------------------------------------
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <commctrl.h>
#include <compressapi.h>
#include <objbase.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shobjidl.h>

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

namespace {

#pragma pack(push, 1)
struct SfxFooter {
    char magic[8];           // "QYSFX01!"
    uint64_t payloadOffset;
    uint64_t payloadSize;
    uint64_t versionStamp;
};
#pragma pack(pop)
static_assert(sizeof(SfxFooter) == 32, "SfxFooter must be 32 bytes");

constexpr UINT WM_SFX_PROGRESS = WM_APP + 10;
constexpr UINT WM_SFX_DONE = WM_APP + 11;

struct ProgressUi {
    HWND hwnd = nullptr;
    HWND label = nullptr;
    HWND bar = nullptr;
    HFONT font = nullptr;
    std::atomic<bool> finished{false};
    bool ok = false;
    std::wstring errorMsg;
};

bool FileExistsW(const std::wstring& path) {
    const DWORD attr = GetFileAttributesW(path.c_str());
    return attr != INVALID_FILE_ATTRIBUTES && !(attr & FILE_ATTRIBUTE_DIRECTORY);
}

bool EnsureParentDirsW(const std::wstring& filePath) {
    const size_t slash = filePath.find_last_of(L"\\/");
    if (slash == std::wstring::npos) return true;
    const std::wstring dir = filePath.substr(0, slash);
    const int rc = SHCreateDirectoryExW(nullptr, dir.c_str(), nullptr);
    return rc == ERROR_SUCCESS || rc == ERROR_ALREADY_EXISTS || rc == ERROR_FILE_EXISTS;
}

std::wstring GetDefaultInstallDir() {
    PWSTR localApp = nullptr;
    std::wstring dir;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &localApp)) && localApp) {
        dir = std::wstring(localApp) + L"\\QingyanCamera";
        CoTaskMemFree(localApp);
    } else {
        wchar_t buf[MAX_PATH] = {};
        if (GetEnvironmentVariableW(L"LOCALAPPDATA", buf, MAX_PATH) > 0) {
            dir = std::wstring(buf) + L"\\QingyanCamera";
        }
    }
    return dir;
}

std::wstring ReadStamp(const std::wstring& stampPath) {
    HANDLE hf = CreateFileW(stampPath.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                            OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hf == INVALID_HANDLE_VALUE) return L"";
    char buf[64] = {};
    DWORD rd = 0;
    const BOOL ok = ReadFile(hf, buf, sizeof(buf) - 1, &rd, nullptr);
    CloseHandle(hf);
    if (!ok || rd == 0) return L"";
    std::wstring out;
    for (DWORD i = 0; i < rd; ++i) {
        if (buf[i] == '\r' || buf[i] == '\n' || buf[i] == ' ') break;
        out.push_back(static_cast<wchar_t>(buf[i]));
    }
    return out;
}

bool WriteStamp(const std::wstring& stampPath, const std::wstring& stamp) {
    HANDLE hf = CreateFileW(stampPath.c_str(), GENERIC_WRITE, 0, nullptr,
                            CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hf == INVALID_HANDLE_VALUE) return false;
    std::string asc;
    for (wchar_t c : stamp) asc.push_back(static_cast<char>(c));
    DWORD wr = 0;
    const BOOL ok = WriteFile(hf, asc.data(), static_cast<DWORD>(asc.size()), &wr, nullptr);
    CloseHandle(hf);
    return ok && wr == asc.size();
}

std::wstring StampToHex(uint64_t stamp) {
    wchar_t buf[32] = {};
    swprintf_s(buf, L"%016llx", (unsigned long long)stamp);
    return buf;
}

bool CreateDesktopShortcut(const std::wstring& targetExe, const std::wstring& workDir) {
    PWSTR desktop = nullptr;
    if (FAILED(SHGetKnownFolderPath(FOLDERID_Desktop, 0, nullptr, &desktop)) || !desktop) {
        return false;
    }
    const std::wstring lnkPath = std::wstring(desktop) + L"\\\u6e05\u989c\u76f8\u673a.lnk";
    CoTaskMemFree(desktop);

    bool ok = false;
    IShellLinkW* psl = nullptr;
    if (SUCCEEDED(CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER,
                                   IID_IShellLinkW, reinterpret_cast<void**>(&psl)))) {
        psl->SetPath(targetExe.c_str());
        psl->SetWorkingDirectory(workDir.c_str());
        psl->SetDescription(L"\u6e05\u989c\u76f8\u673a - \u672c\u5730\u7f8e\u989c\u865a\u62df\u6444\u50cf\u5934");
        psl->SetIconLocation(targetExe.c_str(), 0);
        IPersistFile* ppf = nullptr;
        if (SUCCEEDED(psl->QueryInterface(IID_IPersistFile, reinterpret_cast<void**>(&ppf)))) {
            ok = SUCCEEDED(ppf->Save(lnkPath.c_str(), TRUE));
            ppf->Release();
        }
        psl->Release();
    }
    return ok;
}

bool LaunchApp(const std::wstring& exePath, const std::wstring& workDir,
               const std::wstring& extraArgs) {
    std::wstring cmd = L"\"" + exePath + L"\"";
    if (!extraArgs.empty()) {
        cmd += L" ";
        cmd += extraArgs;
    }
    STARTUPINFOW si = {};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi = {};
    if (!CreateProcessW(exePath.c_str(), cmd.data(), nullptr, nullptr, FALSE, 0,
                        nullptr, workDir.c_str(), &si, &pi)) {
        return false;
    }
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return true;
}

bool ReadFooter(const std::wstring& selfPath, SfxFooter& footer) {
    HANDLE hf = CreateFileW(selfPath.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                            OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hf == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER sz = {};
    if (!GetFileSizeEx(hf, &sz) || sz.QuadPart < static_cast<LONGLONG>(sizeof(SfxFooter))) {
        CloseHandle(hf);
        return false;
    }
    LARGE_INTEGER pos = {};
    pos.QuadPart = sz.QuadPart - static_cast<LONGLONG>(sizeof(SfxFooter));
    if (!SetFilePointerEx(hf, pos, nullptr, FILE_BEGIN)) {
        CloseHandle(hf);
        return false;
    }
    DWORD rd = 0;
    const BOOL ok = ReadFile(hf, &footer, sizeof(footer), &rd, nullptr);
    CloseHandle(hf);
    if (!ok || rd != sizeof(footer)) return false;
    if (memcmp(footer.magic, "QYSFX01!", 8) != 0) return false;
    if (footer.payloadOffset + footer.payloadSize + sizeof(SfxFooter) !=
        static_cast<uint64_t>(sz.QuadPart)) {
        return false;
    }
    return true;
}

bool ExtractBundle(const std::wstring& selfPath, const SfxFooter& footer,
                   const std::wstring& targetDir, HWND progressHwnd, std::wstring& errOut) {
    const int dirRc = SHCreateDirectoryExW(nullptr, targetDir.c_str(), nullptr);
    if (dirRc != ERROR_SUCCESS && dirRc != ERROR_ALREADY_EXISTS && dirRc != ERROR_FILE_EXISTS) {
        errOut = L"\u65e0\u6cd5\u521b\u5efa\u8fd0\u884c\u76ee\u5f55\uff1a" + targetDir;
        return false;
    }

    HANDLE hf = CreateFileW(selfPath.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                            OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (hf == INVALID_HANDLE_VALUE) {
        errOut = L"\u65e0\u6cd5\u8bfb\u53d6\u5b89\u88c5\u5305\u6587\u4ef6";
        return false;
    }
    LARGE_INTEGER startPos = {};
    startPos.QuadPart = static_cast<LONGLONG>(footer.payloadOffset);
    if (!SetFilePointerEx(hf, startPos, nullptr, FILE_BEGIN)) {
        CloseHandle(hf);
        errOut = L"\u5b89\u88c5\u5305\u6570\u636e\u5b9a\u4f4d\u5931\u8d25";
        return false;
    }

    auto readExact = [&](void* dst, size_t n) -> bool {
        uint8_t* p = static_cast<uint8_t*>(dst);
        size_t got = 0;
        while (got < n) {
            const DWORD chunk = static_cast<DWORD>((n - got) > (16 * 1024 * 1024)
                                                       ? (16 * 1024 * 1024)
                                                       : (n - got));
            DWORD rd = 0;
            if (!ReadFile(hf, p + got, chunk, &rd, nullptr) || rd == 0) return false;
            got += rd;
        }
        return true;
    };

    uint32_t fileCount = 0;
    if (!readExact(&fileCount, sizeof(fileCount)) || fileCount == 0 || fileCount > 10000) {
        CloseHandle(hf);
        errOut = L"\u5b89\u88c5\u5305\u5934\u6570\u636e\u635f\u574f";
        return false;
    }

    DECOMPRESSOR_HANDLE decomp = nullptr;
    if (!CreateDecompressor(COMPRESS_ALGORITHM_LZMS, nullptr, &decomp)) {
        CloseHandle(hf);
        errOut = L"\u7cfb\u7edf\u89e3\u538b\u7ec4\u4ef6\u521d\u59cb\u5316\u5931\u8d25";
        return false;
    }

    std::vector<uint8_t> compBuf;
    std::vector<uint8_t> rawBuf;

    for (uint32_t i = 0; i < fileCount; ++i) {
        uint16_t nameChars = 0;
        if (!readExact(&nameChars, sizeof(nameChars)) || nameChars == 0 || nameChars > 1024) {
            CloseDecompressor(decomp);
            CloseHandle(hf);
            errOut = L"\u5b89\u88c5\u5305\u6587\u4ef6\u540d\u635f\u574f";
            return false;
        }
        std::wstring rel(nameChars, L'\0');
        if (!readExact(rel.data(), nameChars * sizeof(wchar_t))) {
            CloseDecompressor(decomp);
            CloseHandle(hf);
            errOut = L"\u8bfb\u53d6\u6587\u4ef6\u8def\u5f84\u5931\u8d25";
            return false;
        }
        // Basic path traversal guard
        if (rel.find(L"..") != std::wstring::npos || rel[0] == L'\\' || rel[0] == L'/') {
            CloseDecompressor(decomp);
            CloseHandle(hf);
            errOut = L"\u975e\u6cd5\u6587\u4ef6\u8def\u5f84";
            return false;
        }

        uint8_t flags = 0;
        uint64_t rawSize = 0;
        uint64_t compSize = 0;
        if (!readExact(&flags, sizeof(flags)) ||
            !readExact(&rawSize, sizeof(rawSize)) ||
            !readExact(&compSize, sizeof(compSize))) {
            CloseDecompressor(decomp);
            CloseHandle(hf);
            errOut = L"\u8bfb\u53d6\u6587\u4ef6\u5143\u6570\u636e\u5931\u8d25";
            return false;
        }

        compBuf.resize(static_cast<size_t>(compSize));
        if (compSize > 0 && !readExact(compBuf.data(), static_cast<size_t>(compSize))) {
            CloseDecompressor(decomp);
            CloseHandle(hf);
            errOut = L"\u8bfb\u53d6\u538b\u7f29\u6570\u636e\u5931\u8d25";
            return false;
        }

        const std::wstring dstPath = targetDir + L"\\" + rel;
        const bool preserveIfExists = (flags & 0x01) != 0;
        if (!(preserveIfExists && FileExistsW(dstPath))) {
            if (!EnsureParentDirsW(dstPath)) {
                CloseDecompressor(decomp);
                CloseHandle(hf);
                errOut = L"\u521b\u5efa\u5b50\u76ee\u5f55\u5931\u8d25\uff1a" + rel;
                return false;
            }

            const uint8_t* writePtr = compBuf.data();
            size_t writeLen = compBuf.size();
            if ((flags & 0x02) != 0) {
                rawBuf.resize(static_cast<size_t>(rawSize));
                SIZE_T outLen = 0;
                if (!Decompress(decomp, compBuf.data(), compBuf.size(),
                                rawBuf.data(), rawBuf.size(), &outLen) ||
                    outLen != rawSize) {
                    CloseDecompressor(decomp);
                    CloseHandle(hf);
                    errOut = L"\u89e3\u538b\u6587\u4ef6\u5931\u8d25\uff1a" + rel;
                    return false;
                }
                writePtr = rawBuf.data();
                writeLen = static_cast<size_t>(rawSize);
            }

            HANDLE outF = CreateFileW(dstPath.c_str(), GENERIC_WRITE, 0, nullptr,
                                      CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (outF == INVALID_HANDLE_VALUE) {
                // File may be locked by a running instance or another app holding softcam.dll.
                // Keep existing softcam.dll if locked, fail loudly for beauty_vcam.exe.
                if (rel.find(L"softcam.dll") == std::wstring::npos) {
                    CloseDecompressor(decomp);
                    CloseHandle(hf);
                    errOut = L"\u65e0\u6cd5\u5199\u5165\u6587\u4ef6\uff08\u8bf7\u5148\u5173\u95ed\u6b63\u5728\u8fd0\u884c\u7684\u6e05\u989c\u76f8\u673a\uff09\uff1a" + rel;
                    return false;
                }
            } else {
                size_t wrote = 0;
                while (wrote < writeLen) {
                    const DWORD chunk = static_cast<DWORD>((writeLen - wrote) > (16 * 1024 * 1024)
                                                               ? (16 * 1024 * 1024)
                                                               : (writeLen - wrote));
                    DWORD wr = 0;
                    if (!WriteFile(outF, writePtr + wrote, chunk, &wr, nullptr) || wr == 0) {
                        CloseHandle(outF);
                        CloseDecompressor(decomp);
                        CloseHandle(hf);
                        errOut = L"\u5199\u5165\u78c1\u76d8\u5931\u8d25\uff08\u8bf7\u68c0\u67e5\u78c1\u76d8\u7a7a\u95f4\uff09\uff1a" + rel;
                        return false;
                    }
                    wrote += wr;
                }
                CloseHandle(outF);
            }
        }

        if (progressHwnd) {
            const int pct = static_cast<int>(((i + 1) * 100) / fileCount);
            PostMessageW(progressHwnd, WM_SFX_PROGRESS, static_cast<WPARAM>(pct), 0);
        }
    }

    CloseDecompressor(decomp);
    CloseHandle(hf);
    return true;
}

LRESULT CALLBACK ProgressWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    ProgressUi* ui = reinterpret_cast<ProgressUi*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    switch (msg) {
        case WM_SFX_PROGRESS:
            if (ui && ui->bar) {
                SendMessageW(ui->bar, PBM_SETPOS, wp, 0);
                wchar_t txt[128] = {};
                swprintf_s(txt, L"\u9996\u6b21\u542f\u52a8\u6b63\u5728\u51c6\u5907\u6e05\u989c\u76f8\u673a\u8fd0\u884c\u73af\u5883... %d%%",
                           static_cast<int>(wp));
                SetWindowTextW(ui->label, txt);
            }
            return 0;
        case WM_SFX_DONE:
            DestroyWindow(hwnd);
            return 0;
        case WM_CLOSE:
            // Ignore close during 2-second extraction so we don't leave a half-extracted folder.
            if (ui && !ui->finished.load()) return 0;
            DestroyWindow(hwnd);
            return 0;
        case WM_DESTROY:
            PostQuitMessage(0);
            return 0;
        default:
            return DefWindowProcW(hwnd, msg, wp, lp);
    }
}

bool ExtractWithProgressUi(HINSTANCE hInst, const std::wstring& selfPath,
                           const SfxFooter& footer, const std::wstring& targetDir,
                           std::wstring& errOut) {
    INITCOMMONCONTROLSEX icc = {sizeof(icc), ICC_PROGRESS_CLASS};
    InitCommonControlsEx(&icc);

    WNDCLASSEXW wc = {};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = ProgressWndProc;
    wc.hInstance = hInst;
    wc.hIcon = static_cast<HICON>(LoadImageW(hInst, MAKEINTRESOURCEW(1), IMAGE_ICON,
                                             GetSystemMetrics(SM_CXICON),
                                             GetSystemMetrics(SM_CYICON), LR_DEFAULTCOLOR));
    wc.hIconSm = static_cast<HICON>(LoadImageW(hInst, MAKEINTRESOURCEW(1), IMAGE_ICON,
                                               GetSystemMetrics(SM_CXSMICON),
                                               GetSystemMetrics(SM_CYSMICON), LR_DEFAULTCOLOR));
    wc.hCursor = LoadCursorW(nullptr, reinterpret_cast<LPCWSTR>(IDC_WAIT));
    wc.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_WINDOW + 1);
    wc.lpszClassName = L"QingyanSfxProgress";
    RegisterClassExW(&wc);

    const int W = 400;
    const int H = 132;
    const int sx = (GetSystemMetrics(SM_CXSCREEN) - W) / 2;
    const int sy = (GetSystemMetrics(SM_CYSCREEN) - H) / 2;

    ProgressUi ui;
    ui.hwnd = CreateWindowExW(WS_EX_TOPMOST, wc.lpszClassName,
                              L"\u6e05\u989c\u76f8\u673a v5.5.0",
                              WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU,
                              sx, sy, W, H, nullptr, nullptr, hInst, nullptr);
    SetWindowLongPtrW(ui.hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(&ui));

    ui.font = CreateFontW(-15, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                          DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                          CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Microsoft YaHei UI");

    ui.label = CreateWindowExW(0, L"STATIC",
                               L"\u9996\u6b21\u542f\u52a8\u6b63\u5728\u51c6\u5907\u6e05\u989c\u76f8\u673a\u8fd0\u884c\u73af\u5883...",
                               WS_CHILD | WS_VISIBLE,
                               20, 20, W - 56, 24, ui.hwnd, nullptr, hInst, nullptr);
    if (ui.font) SendMessageW(ui.label, WM_SETFONT, reinterpret_cast<WPARAM>(ui.font), TRUE);

    ui.bar = CreateWindowExW(0, PROGRESS_CLASSW, nullptr,
                             WS_CHILD | WS_VISIBLE | PBS_SMOOTH,
                             20, 52, W - 56, 20, ui.hwnd, nullptr, hInst, nullptr);
    SendMessageW(ui.bar, PBM_SETRANGE, 0, MAKELPARAM(0, 100));
    SendMessageW(ui.bar, PBM_SETPOS, 5, 0);

    ShowWindow(ui.hwnd, SW_SHOW);
    UpdateWindow(ui.hwnd);

    std::thread worker([&]() {
        ui.ok = ExtractBundle(selfPath, footer, targetDir, ui.hwnd, ui.errorMsg);
        ui.finished.store(true);
        PostMessageW(ui.hwnd, WM_SFX_DONE, 0, 0);
    });

    MSG msg = {};
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    worker.join();
    if (ui.font) DeleteObject(ui.font);

    errOut = ui.errorMsg;
    return ui.ok;
}

}  // namespace

int WINAPI wWinMain(HINSTANCE hInst, HINSTANCE, PWSTR, int) {
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);

    // Parse optional verification/override arguments, forward everything else to beauty_vcam.exe.
    std::wstring extractTo;
    bool noLaunch = false;
    bool noShortcut = false;
    std::wstring forwardArgs;

    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (argv) {
        for (int i = 1; i < argc; ++i) {
            const std::wstring a = argv[i];
            if (a.rfind(L"--extract-to=", 0) == 0) {
                extractTo = a.substr(13);
            } else if (a == L"--no-launch") {
                noLaunch = true;
            } else if (a == L"--no-shortcut") {
                noShortcut = true;
            } else {
                if (!forwardArgs.empty()) forwardArgs += L" ";
                forwardArgs += L"\"" + a + L"\"";
            }
        }
        LocalFree(argv);
    }

    wchar_t selfBuf[MAX_PATH * 2] = {};
    if (GetModuleFileNameW(nullptr, selfBuf, MAX_PATH * 2) == 0) {
        CoUninitialize();
        return 1;
    }
    const std::wstring selfPath = selfBuf;

    SfxFooter footer = {};
    if (!ReadFooter(selfPath, footer)) {
        if (!noLaunch) {
            MessageBoxW(nullptr, L"\u5b89\u88c5\u5305\u4e0d\u5b8c\u6574\u6216\u5df2\u635f\u574f\uff0c\u8bf7\u91cd\u65b0\u4e0b\u8f7d\u3002",
                        L"\u6e05\u989c\u76f8\u673a", MB_OK | MB_ICONERROR);
        }
        CoUninitialize();
        return 2;
    }

    const std::wstring installDir = extractTo.empty() ? GetDefaultInstallDir() : extractTo;
    const std::wstring targetExe = installDir + L"\\beauty_vcam.exe";
    const std::wstring stampPath = installDir + L"\\.sfx_stamp";
    const std::wstring wantStamp = StampToHex(footer.versionStamp);

    const bool needExtract = !extractTo.empty() || !FileExistsW(targetExe) ||
                             (ReadStamp(stampPath) != wantStamp);
    if (needExtract) {
        std::wstring err;
        bool ok = false;
        if (noLaunch) {
            // Headless extraction mode for automated verification
            ok = ExtractBundle(selfPath, footer, installDir, nullptr, err);
        } else {
            ok = ExtractWithProgressUi(hInst, selfPath, footer, installDir, err);
        }
        if (!ok) {
            if (!noLaunch) {
                MessageBoxW(nullptr, err.c_str(), L"\u6e05\u989c\u76f8\u673a", MB_OK | MB_ICONERROR);
            }
            CoUninitialize();
            return 3;
        }
        WriteStamp(stampPath, wantStamp);
        if (!noShortcut) {
            CreateDesktopShortcut(targetExe, installDir);
        }
    }

    int rc = 0;
    if (!noLaunch) {
        if (!LaunchApp(targetExe, installDir, forwardArgs)) {
            MessageBoxW(nullptr, L"\u542f\u52a8\u6e05\u989c\u76f8\u673a\u5931\u8d25\uff0c\u8bf7\u91cd\u8bd5\u3002",
                        L"\u6e05\u989c\u76f8\u673a", MB_OK | MB_ICONERROR);
            rc = 4;
        }
    }
    CoUninitialize();
    return rc;
}
