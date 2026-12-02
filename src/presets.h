// ------------------------------------------------------------------
// presets.h - User-named scene presets (create / load / delete / import / export)
//
// Each preset is stored as <presetsDir>/<name>.json using the same schema
// as config.json (BeautyParams snapshot), with full UTF-16 Chinese filename
// support so teachers can name scenes like "语文早课", "数学板书", "绿幕课件".
// ------------------------------------------------------------------
#pragma once

#include <string>
#include <vector>

#include "beauty/beauty_engine.h"

struct UserPreset {
    std::string name;      // display name without .json (UTF-8)
    std::string fullPath;  // absolute path (UTF-8)
};

// Lists all *.json files in presetsDir (sorted by name, UTF-8).
std::vector<UserPreset> ScanUserPresets(const std::string& presetsDirUtf8);

// Saves `params` (and optional bound camera name) into <presetsDir>/<sanitizedName>.json.
bool SaveUserPreset(const std::string& presetsDirUtf8, const std::string& nameUtf8,
                    const BeautyParams& params, std::string& outPathUtf8, std::string& err,
                    const std::string& deviceName = "");

// Loads BeautyParams (and optional device name) from an arbitrary preset JSON file (UTF-8 path).
bool LoadUserPresetFile(const std::string& pathUtf8, BeautyParams& outParams,
                        std::string* outDeviceName = nullptr);

// Exports `params` to an explicit target .json path (UTF-8).
bool ExportUserPresetFile(const std::string& pathUtf8, const BeautyParams& params,
                          std::string& err, const std::string& deviceName = "");

// Deletes a user preset file (UTF-8 path).
bool DeleteUserPresetFile(const std::string& pathUtf8);

// Renames a user preset file within presetsDir (UTF-8 paths).
bool RenameUserPresetFile(const std::string& presetsDirUtf8, const std::string& oldPathUtf8,
                          const std::string& newNameUtf8, std::string& outNewPathUtf8,
                          std::string& outCleanNameUtf8, std::string& err);
