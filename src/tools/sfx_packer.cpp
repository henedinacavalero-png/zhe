// ------------------------------------------------------------------
// sfx_packer.cpp - Build-time packer for 清颜相机 single-file executable.
//
// Usage:
//   sfx_packer.exe <launcher_stub.exe> <dist_dir> <output_single.exe>
//
// Reads all files recursively under <dist_dir>, compresses each file with
// Windows native LZMS (cabinet.lib, falls back to raw store if not smaller),
// appends the binary payload + 32-byte footer to <launcher_stub.exe>, and
// writes <output_single.exe>.
// ------------------------------------------------------------------
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <compressapi.h>

#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

namespace fs = std::filesystem;

namespace {

#pragma pack(push, 1)
struct SfxFooter {
    char magic[8];           // "QYSFX01!"
    uint64_t payloadOffset;  // offset of fileCount in exe
    uint64_t payloadSize;    // byte length of payload (excluding footer)
    uint64_t versionStamp;   // FNV-1a 64-bit hash of payload
};
#pragma pack(pop)
static_assert(sizeof(SfxFooter) == 32, "SfxFooter must be 32 bytes");

uint64_t Fnv1aUpdate(uint64_t h, const void* data, size_t len) {
    const uint8_t* p = static_cast<const uint8_t*>(data);
    for (size_t i = 0; i < len; ++i) {
        h ^= p[i];
        h *= 1099511628211ULL;
    }
    return h;
}

bool ReadWholeFile(const fs::path& p, std::vector<uint8_t>& out) {
    std::ifstream ifs(p, std::ios::binary | std::ios::ate);
    if (!ifs) return false;
    const auto sz = ifs.tellg();
    if (sz < 0) return false;
    out.resize(static_cast<size_t>(sz));
    ifs.seekg(0, std::ios::beg);
    if (sz > 0 && !ifs.read(reinterpret_cast<char*>(out.data()), sz)) return false;
    return true;
}

bool EndsWithNoCase(const std::wstring& s, const std::wstring& suf) {
    if (s.size() < suf.size()) return false;
    return _wcsicmp(s.c_str() + (s.size() - suf.size()), suf.c_str()) == 0;
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
    if (argc != 4) {
        fwprintf(stderr, L"Usage: sfx_packer.exe <stub.exe> <dist_dir> <out.exe>\n");
        return 2;
    }
    const fs::path stubPath = argv[1];
    const fs::path distDir = argv[2];
    const fs::path outPath = argv[3];

    std::vector<uint8_t> stubBytes;
    if (!ReadWholeFile(stubPath, stubBytes) || stubBytes.empty()) {
        fwprintf(stderr, L"[ERR] failed to read stub: %ls\n", stubPath.c_str());
        return 3;
    }

    // Enumerate all regular files under distDir deterministically.
    std::vector<fs::path> relPaths;
    for (auto it = fs::recursive_directory_iterator(distDir);
         it != fs::recursive_directory_iterator(); ++it) {
        if (!it->is_regular_file()) continue;
        relPaths.push_back(fs::relative(it->path(), distDir));
    }
    if (relPaths.empty()) {
        fwprintf(stderr, L"[ERR] no files found in dist_dir: %ls\n", distDir.c_str());
        return 4;
    }

    COMPRESSOR_HANDLE comp = nullptr;
    if (!CreateCompressor(COMPRESS_ALGORITHM_LZMS, nullptr, &comp)) {
        fwprintf(stderr, L"[ERR] CreateCompressor(LZMS) failed: %lu\n", GetLastError());
        return 5;
    }

    // Build payload in memory (total compressed payload is ~16-20 MB).
    std::vector<uint8_t> payload;
    payload.reserve(24 * 1024 * 1024);

    auto appendBytes = [&](const void* ptr, size_t n) {
        const uint8_t* b = static_cast<const uint8_t*>(ptr);
        payload.insert(payload.end(), b, b + n);
    };

    const uint32_t fileCount = static_cast<uint32_t>(relPaths.size());
    appendBytes(&fileCount, sizeof(fileCount));

    uint64_t totalRaw = 0;
    uint64_t totalComp = 0;

    for (const fs::path& rel : relPaths) {
        std::wstring relW = rel.wstring();
        for (wchar_t& ch : relW) {
            if (ch == L'/') ch = L'\\';
        }
        std::vector<uint8_t> raw;
        if (!ReadWholeFile(distDir / rel, raw)) {
            fwprintf(stderr, L"[ERR] failed to read: %ls\n", (distDir / rel).c_str());
            CloseCompressor(comp);
            return 6;
        }
        totalRaw += raw.size();

        uint8_t flags = 0;
        if (_wcsicmp(relW.c_str(), L"config.json") == 0) {
            flags |= 0x01;  // preserve existing user config.json on upgrade
        }

        const uint8_t* storeData = raw.data();
        size_t storeSize = raw.size();
        std::vector<uint8_t> cbuf;

        // Try LZMS compression for non-tiny files (skip already compressed .png/.jpg if unhelpful).
        const bool skipPrecomp = EndsWithNoCase(relW, L".png") || EndsWithNoCase(relW, L".jpg") ||
                                 EndsWithNoCase(relW, L".jpeg") || EndsWithNoCase(relW, L".zip");
        if (!skipPrecomp && raw.size() >= 128) {
            SIZE_T needed = 0;
            Compress(comp, raw.data(), raw.size(), nullptr, 0, &needed);
            if (needed > 0) {
                cbuf.resize(needed);
                SIZE_T written = 0;
                if (Compress(comp, raw.data(), raw.size(), cbuf.data(), cbuf.size(), &written) &&
                    written > 0 && written < raw.size()) {
                    storeData = cbuf.data();
                    storeSize = written;
                    flags |= 0x02;  // LZMS compressed
                }
            }
        }
        totalComp += storeSize;

        const uint16_t nameChars = static_cast<uint16_t>(relW.size());
        const uint64_t rawSize64 = static_cast<uint64_t>(raw.size());
        const uint64_t compSize64 = static_cast<uint64_t>(storeSize);
        appendBytes(&nameChars, sizeof(nameChars));
        appendBytes(relW.data(), nameChars * sizeof(wchar_t));
        appendBytes(&flags, sizeof(flags));
        appendBytes(&rawSize64, sizeof(rawSize64));
        appendBytes(&compSize64, sizeof(compSize64));
        if (storeSize > 0) appendBytes(storeData, storeSize);
    }
    CloseCompressor(comp);

    SfxFooter footer = {};
    memcpy(footer.magic, "QYSFX01!", 8);
    footer.payloadOffset = static_cast<uint64_t>(stubBytes.size());
    footer.payloadSize = static_cast<uint64_t>(payload.size());
    footer.versionStamp = Fnv1aUpdate(14695981039346656037ULL, payload.data(), payload.size());

    std::ofstream ofs(outPath, std::ios::binary | std::ios::trunc);
    if (!ofs) {
        fwprintf(stderr, L"[ERR] cannot create output: %ls\n", outPath.c_str());
        return 7;
    }
    ofs.write(reinterpret_cast<const char*>(stubBytes.data()), stubBytes.size());
    ofs.write(reinterpret_cast<const char*>(payload.data()), payload.size());
    ofs.write(reinterpret_cast<const char*>(&footer), sizeof(footer));
    ofs.close();
    if (!ofs) {
        fwprintf(stderr, L"[ERR] write failed: %ls\n", outPath.c_str());
        return 8;
    }

    const double rawMB = (double)totalRaw / (1024.0 * 1024.0);
    const double outMB = (double)(stubBytes.size() + payload.size() + sizeof(footer)) / (1024.0 * 1024.0);
    wprintf(L"OK: packed %u files (%.2f MB raw -> %.2f MB single exe, stamp=%016llx)\n",
            fileCount, rawMB, outMB, (unsigned long long)footer.versionStamp);
    return 0;
}
