// ------------------------------------------------------------------
// cube_lut.h - Adobe / DaVinci .cube 3D LUT parser & directory scanner
//
// Parses standard 3D .cube files (e.g. 17^3, 32^3, 33^3, 64^3) into a
// packed 2D RGBA8 strip texture of size (N * N) x N:
//   x = b * N + r,  y = g  (all 0..N-1)
//
// Supports UTF-8 and Windows ANSI paths (including Chinese filenames).
// ------------------------------------------------------------------
#pragma once

#include <cstdint>
#include <string>
#include <vector>

struct CubeLutData {
    int size = 0;                 // N (e.g. 17 or 33)
    int width = 0;                // N * N
    int height = 0;               // N
    std::string title;
    std::vector<uint8_t> rgba;    // width * height * 4

    bool Valid() const { return size >= 2 && width == size * size && height == size && rgba.size() == (size_t)width * height * 4; }
};

struct LutEntry {
    std::string name;      // display name without .cube extension (UTF-8)
    std::string fullPath;  // full path (UTF-8)
};

// Loads and packs a 3D .cube file into a 2D RGBA strip ready for GPUPixel.
bool LoadCubeLutFile(const std::string& path, CubeLutData& out, std::string& error);

// Builds a minimal 2x2x2 identity LUT strip so a 2-input shader always has a
// valid secondary texture bound even when no custom LUT is active.
CubeLutData MakeIdentityCubeLut();

// Scans `lutDir` for *.cube files (non-recursive), sorted alphabetically.
std::vector<LutEntry> ScanCubeLutDir(const std::string& lutDir);
