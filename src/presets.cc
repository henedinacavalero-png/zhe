// ------------------------------------------------------------------
// presets.cc
// ------------------------------------------------------------------
#include "presets.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include "config.h"

#include <algorithm>
#include <cstdio>

namespace {

std::wstring Utf8ToWide(const std::string& s) {
    if (s.empty()) return {};
    int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s.c_str(), (int)s.size(), nullptr, 0);
    UINT cp = CP_UTF8;
    if (n <= 0) {
        cp = CP_ACP;
        n = MultiByteToWideChar(CP_ACP, 0, s.c_str(), (int)s.size(), nullptr, 0);
    }
    if (n <= 0) return std::wstring(s.begin(), s.end());
    std::wstring w((size_t)n, L'\0');
    MultiByteToWideChar(cp, 0, s.c_str(), (int)s.size(), w.data(), n);
    return w;
}

std::string WideToUtf8(const std::wstring& w) {
    if (w.empty()) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    if (n <= 0) return {};
    std::string s((size_t)n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), s.data(), n, nullptr, nullptr);
    return s;
}

std::string SanitizePresetName(const std::string& raw) {
    std::string out;
    for (char c : raw) {
        if (c == '\\' || c == '/' || c == ':' || c == '*' || c == '?' || c == '"' || c == '<' ||
            c == '>' || c == '|' || c == '\r' || c == '\n' || c == '\t') {
            continue;
        }
        out += c;
    }
    while (!out.empty() && (out.front() == ' ' || out.front() == '.')) out.erase(out.begin());
    while (!out.empty() && (out.back() == ' ' || out.back() == '.')) out.pop_back();
    if (out.size() > 60) out.resize(60);
    return out;
}

bool HasJsonExt(const std::wstring& name) {
    if (name.size() < 6) return false;
    std::wstring ext = name.substr(name.size() - 5);
    for (wchar_t& c : ext) c = (wchar_t)towlower(c);
    return ext == L".json";
}

}  // namespace

std::vector<UserPreset> ScanUserPresets(const std::string& presetsDirUtf8) {
    std::vector<UserPreset> out;
    const std::wstring wdir = Utf8ToWide(presetsDirUtf8);
    if (wdir.empty()) return out;

    WIN32_FIND_DATAW fd = {};
    const std::wstring pat = wdir + L"\\*.json";
    HANDLE h = FindFirstFileW(pat.c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return out;
    do {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        const std::wstring fn = fd.cFileName;
        if (!HasJsonExt(fn)) continue;
        UserPreset p;
        p.name = WideToUtf8(fn.substr(0, fn.size() - 5));
        p.fullPath = WideToUtf8(wdir + L"\\" + fn);
        out.push_back(std::move(p));
    } while (FindNextFileW(h, &fd));
    FindClose(h);

    std::sort(out.begin(), out.end(),
              [](const UserPreset& a, const UserPreset& b) { return a.name < b.name; });
    return out;
}

bool SaveUserPreset(const std::string& presetsDirUtf8, const std::string& nameUtf8,
                    const BeautyParams& params, std::string& outPathUtf8, std::string& err,
                    const std::string& deviceName) {
    const std::string clean = SanitizePresetName(nameUtf8);
    if (clean.empty()) {
        err = "preset name is empty";
        return false;
    }
    const std::wstring wdir = Utf8ToWide(presetsDirUtf8);
    if (!wdir.empty()) CreateDirectoryW(wdir.c_str(), nullptr);

    outPathUtf8 = presetsDirUtf8 + "\\" + clean + ".json";
    return ExportUserPresetFile(outPathUtf8, params, err, deviceName);
}

bool ExportUserPresetFile(const std::string& pathUtf8, const BeautyParams& params,
                          std::string& err, const std::string& deviceName) {
    AppConfig tmp;
    tmp.deviceName = deviceName;
    tmp.beauty = params;
    tmp.beauty.bypass = false;
    tmp.preset = "custom";
    return SaveConfig(pathUtf8, tmp, err);
}

bool LoadUserPresetFile(const std::string& pathUtf8, BeautyParams& outParams,
                        std::string* outDeviceName) {
    AppConfig tmp;
    if (!LoadConfig(pathUtf8, tmp)) return false;
    outParams = tmp.beauty;
    outParams.bypass = false;
    if (outDeviceName) *outDeviceName = tmp.deviceName;
    return true;
}

bool DeleteUserPresetFile(const std::string& pathUtf8) {
    const std::wstring wp = Utf8ToWide(pathUtf8);
    if (wp.empty()) return false;
    return DeleteFileW(wp.c_str()) != 0;
}

bool RenameUserPresetFile(const std::string& presetsDirUtf8, const std::string& oldPathUtf8,
                          const std::string& newNameUtf8, std::string& outNewPathUtf8,
                          std::string& outCleanNameUtf8, std::string& err) {
    const std::string clean = SanitizePresetName(newNameUtf8);
    if (clean.empty()) {
        err = "scene name is empty";
        return false;
    }
    const std::string newPath = presetsDirUtf8 + "\\" + clean + ".json";
    const std::wstring wOld = Utf8ToWide(oldPathUtf8);
    const std::wstring wNew = Utf8ToWide(newPath);
    if (wOld.empty() || wNew.empty()) {
        err = "invalid path";
        return false;
    }
    if (_wcsicmp(wOld.c_str(), wNew.c_str()) == 0) {
        outNewPathUtf8 = newPath;
        outCleanNameUtf8 = clean;
        return true;
    }
    if (GetFileAttributesW(wNew.c_str()) != INVALID_FILE_ATTRIBUTES) {
        err = "target scene name already exists";
        return false;
    }
    if (!MoveFileW(wOld.c_str(), wNew.c_str())) {
        err = "MoveFileW failed";
        return false;
    }
    outNewPathUtf8 = newPath;
    outCleanNameUtf8 = clean;
    return true;
}
