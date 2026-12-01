// ------------------------------------------------------------------
// cube_lut.cc
// ------------------------------------------------------------------
#include "beauty/cube_lut.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace {

std::wstring NarrowToWide(const std::string& s) {
    if (s.empty()) return {};
    int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s.c_str(), (int)s.size(), nullptr, 0);
    UINT cp = CP_UTF8;
    if (n <= 0) {
        cp = CP_ACP;
        n = MultiByteToWideChar(CP_ACP, 0, s.c_str(), (int)s.size(), nullptr, 0);
    }
    if (n <= 0) return std::wstring(s.begin(), s.end());
    std::wstring w(n, L'\0');
    MultiByteToWideChar(cp, 0, s.c_str(), (int)s.size(), w.data(), n);
    return w;
}

std::string WideToUtf8(const std::wstring& w) {
    if (w.empty()) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    if (n <= 0) return {};
    std::string s(n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), s.data(), n, nullptr, nullptr);
    return s;
}

uint8_t FloatToByte(float v) {
    if (v <= 0.0f) return 0;
    if (v >= 1.0f) return 255;
    return (uint8_t)std::lround(v * 255.0f);
}

// Downsample an oversized 3D cube (N > 64) to targetN via trilinear sampling so
// the packed (N*N) x N strip stays within OpenGL texture width limits (<= 4096).
void ResampleCube(const std::vector<float>& src, int srcN, int dstN, std::vector<float>& dst) {
    dst.resize((size_t)dstN * dstN * dstN * 3);
    auto at = [&](int r, int g, int b, int c) -> float {
        r = std::max(0, std::min(srcN - 1, r));
        g = std::max(0, std::min(srcN - 1, g));
        b = std::max(0, std::min(srcN - 1, b));
        const size_t idx = ((size_t)b * srcN * srcN + (size_t)g * srcN + (size_t)r) * 3 + c;
        return src[idx];
    };
    const float scale = (float)(srcN - 1) / (float)(dstN - 1);
    for (int b = 0; b < dstN; ++b) {
        const float fb = b * scale;
        const int b0 = (int)fb, b1 = std::min(srcN - 1, b0 + 1);
        const float db = fb - b0;
        for (int g = 0; g < dstN; ++g) {
            const float fg = g * scale;
            const int g0 = (int)fg, g1 = std::min(srcN - 1, g0 + 1);
            const float dg = fg - g0;
            for (int r = 0; r < dstN; ++r) {
                const float fr = r * scale;
                const int r0 = (int)fr, r1 = std::min(srcN - 1, r0 + 1);
                const float dr = fr - r0;
                const size_t di = ((size_t)b * dstN * dstN + (size_t)g * dstN + (size_t)r) * 3;
                for (int c = 0; c < 3; ++c) {
                    const float c000 = at(r0, g0, b0, c), c100 = at(r1, g0, b0, c);
                    const float c010 = at(r0, g1, b0, c), c110 = at(r1, g1, b0, c);
                    const float c001 = at(r0, g0, b1, c), c101 = at(r1, g0, b1, c);
                    const float c011 = at(r0, g1, b1, c), c111 = at(r1, g1, b1, c);
                    const float c00 = c000 + (c100 - c000) * dr;
                    const float c10 = c010 + (c110 - c010) * dr;
                    const float c01 = c001 + (c101 - c001) * dr;
                    const float c11 = c011 + (c111 - c011) * dr;
                    const float c0 = c00 + (c10 - c00) * dg;
                    const float c1 = c01 + (c11 - c01) * dg;
                    dst[di + c] = c0 + (c1 - c0) * db;
                }
            }
        }
    }
}

}  // namespace

CubeLutData MakeIdentityCubeLut() {
    CubeLutData d;
    d.size = 2;
    d.width = 4;
    d.height = 2;
    d.title = "identity";
    d.rgba.resize((size_t)d.width * d.height * 4, 255);
    for (int b = 0; b < 2; ++b) {
        for (int g = 0; g < 2; ++g) {
            for (int r = 0; r < 2; ++r) {
                const int x = b * 2 + r;
                const int y = g;
                uint8_t* p = d.rgba.data() + ((size_t)y * d.width + x) * 4;
                p[0] = (uint8_t)(r * 255);
                p[1] = (uint8_t)(g * 255);
                p[2] = (uint8_t)(b * 255);
                p[3] = 255;
            }
        }
    }
    return d;
}

bool LoadCubeLutFile(const std::string& path, CubeLutData& out, std::string& error) {
    out = CubeLutData{};
    if (path.empty()) {
        error = "empty LUT path";
        return false;
    }

    const std::wstring wpath = NarrowToWide(path);
    FILE* f = nullptr;
    if (_wfopen_s(&f, wpath.c_str(), L"rb") != 0 || !f) {
        error = "cannot open .cube file";
        return false;
    }

    int lutSize = 0;
    bool is1D = false;
    std::string title;
    std::vector<float> table;
    char line[512];

    while (fgets(line, sizeof(line), f)) {
        char* p = line;
        while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') ++p;
        if (*p == '\0' || *p == '#') continue;

        if (_strnicmp(p, "TITLE", 5) == 0 && (p[5] == ' ' || p[5] == '\t')) {
            char* q = p + 5;
            while (*q == ' ' || *q == '\t') ++q;
            if (*q == '"') {
                ++q;
                char* e = strchr(q, '"');
                if (e) title.assign(q, e - q);
            } else {
                char* e = q + strlen(q);
                while (e > q && (e[-1] == '\r' || e[-1] == '\n' || e[-1] == ' ')) --e;
                title.assign(q, e - q);
            }
            continue;
        }
        if (_strnicmp(p, "LUT_3D_SIZE", 11) == 0) {
            lutSize = atoi(p + 11);
            if (lutSize >= 2 && lutSize <= 129) {
                table.reserve((size_t)lutSize * lutSize * lutSize * 3);
            }
            continue;
        }
        if (_strnicmp(p, "LUT_1D_SIZE", 11) == 0) {
            is1D = true;
            continue;
        }
        if (_strnicmp(p, "DOMAIN_MIN", 10) == 0 || _strnicmp(p, "DOMAIN_MAX", 10) == 0 ||
            _strnicmp(p, "LUT_3D_INPUT_RANGE", 18) == 0) {
            continue;
        }

        // Parse 3 floats (R G B)
        char* end1 = nullptr;
        char* end2 = nullptr;
        char* end3 = nullptr;
        const float r = strtof(p, &end1);
        if (end1 == p) continue;
        const float g = strtof(end1, &end2);
        if (end2 == end1) continue;
        const float b = strtof(end2, &end3);
        if (end3 == end2) continue;
        table.push_back(r);
        table.push_back(g);
        table.push_back(b);
    }
    fclose(f);

    if (is1D && lutSize == 0) {
        error = "1D .cube LUT not supported (need LUT_3D_SIZE)";
        return false;
    }
    if (lutSize < 2 || lutSize > 129) {
        error = "invalid or missing LUT_3D_SIZE";
        return false;
    }
    const size_t expected = (size_t)lutSize * lutSize * lutSize * 3;
    if (table.size() < expected) {
        error = "truncated .cube LUT data";
        return false;
    }

    int finalN = lutSize;
    std::vector<float> resampled;
    const float* src = table.data();
    if (lutSize > 64) {
        finalN = 33;
        ResampleCube(table, lutSize, finalN, resampled);
        src = resampled.data();
    }

    // Standard .cube ordering: R changes fastest, then G, then B slowest.
    // Pack into 2D RGBA strip: width = N * N, height = N; x = b * N + r, y = g.
    out.size = finalN;
    out.width = finalN * finalN;
    out.height = finalN;
    out.title = title;
    out.rgba.resize((size_t)out.width * out.height * 4);
    for (int b = 0; b < finalN; ++b) {
        for (int g = 0; g < finalN; ++g) {
            for (int r = 0; r < finalN; ++r) {
                const size_t si = ((size_t)b * finalN * finalN + (size_t)g * finalN + (size_t)r) * 3;
                const int x = b * finalN + r;
                const int y = g;
                uint8_t* dst = out.rgba.data() + ((size_t)y * out.width + x) * 4;
                dst[0] = FloatToByte(src[si + 0]);
                dst[1] = FloatToByte(src[si + 1]);
                dst[2] = FloatToByte(src[si + 2]);
                dst[3] = 255;
            }
        }
    }
    return true;
}

std::vector<LutEntry> ScanCubeLutDir(const std::string& lutDir) {
    std::vector<LutEntry> list;
    if (lutDir.empty()) return list;
    const std::wstring wdir = NarrowToWide(lutDir);
    const std::wstring pattern = wdir + L"\\*.cube";
    WIN32_FIND_DATAW fd = {};
    HANDLE h = FindFirstFileW(pattern.c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return list;
    do {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        std::wstring fname = fd.cFileName;
        std::wstring stem = fname;
        const size_t dot = stem.rfind(L'.');
        if (dot != std::wstring::npos) stem = stem.substr(0, dot);
        LutEntry e;
        e.name = WideToUtf8(stem);
        e.fullPath = WideToUtf8(wdir + L"\\" + fname);
        list.push_back(std::move(e));
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    std::sort(list.begin(), list.end(),
              [](const LutEntry& a, const LutEntry& b) { return a.name < b.name; });
    return list;
}
