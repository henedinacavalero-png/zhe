// ------------------------------------------------------------------
// config.h - config.json next to the executable
//
// Flat schema on purpose (no third-party JSON dependency):
//   { "device": "...", "width": 1920, "height": 1080, "fps": 30,
//     "smooth": 4, "white": 3, "brightness": 0, "sharpen": 2,
//     "mirror": false, "preset": "natural",
//     "push": true, "minimized": false,
//     "hw.HP FHD Camera.brightness": "20,m" }
//
// Hardware overrides use flat keys with the shape
//   "hw.<device name>.<property key>" : "<value>,<a|m>"
// A hand-written nested parser would have to deal with camera names that
// contain spaces, dots, brackets ... a flat key sidesteps all of that.
//
// Backward compatibility: a V1 file simply has no "hw." keys, so no hardware
// override is applied at startup - the camera keeps whatever the driver has.
// Missing keys fall back to defaults; unknown keys are ignored.
// ------------------------------------------------------------------
#pragma once

#include <map>
#include <string>

#include "beauty/beauty_engine.h"

// One saved hardware control: value plus auto/manual flag.
struct HwSetting {
    long value = 0;
    bool autoMode = false;
};

enum class Preset : int {
    Custom = 0,
    Natural,    // 自然课堂
    Fresh,      // 提气色
    Backlight,  // 逆光补光
    Original,   // 原画
    Count
};

const char* PresetKey(Preset p);       // "natural" ... (config.json / CLI)
const char* PresetLabelZh(Preset p);   // "自然课堂" ... (UI)
Preset PresetFromKey(const std::string& key);  // unknown -> Custom
// Writes smooth/white/brightness/sharpen. Mirror is left untouched.
void ApplyPreset(Preset p, BeautyParams& params);
// Restrained, unisex everyday light-beauty baseline (used on initial 场景1 & "恢复推荐" button).
void ApplyRecommendedBeauty(BeautyParams& params);
// Reverse lookup: which preset do these values correspond to (Custom if none)?
Preset MatchPreset(const BeautyParams& params);

// One-click makeup v2 themes (0=卸妆, 1..6 = 6 full-face signature themes).
constexpr int kMakeupPresetCount = 7;
const char* MakeupPresetNameZh(int index);
void ApplyMakeupPreset(int index, BeautyParams& params);

struct AppConfig {
    std::string deviceName;      // empty = use the first camera
    int width = 1920;   // 1080p by default: this HP UVC exposes 720p and 1080p
    int height = 1080;  // only, and 1080p still runs at 30 fps here.
    int fps = 30;
    BeautyParams beauty;
    std::string preset = "natural";  // informational; explicit sliders win
    bool push = true;
    bool minimized = false;

    // key = "<device name>.<CameraProps::Key>", e.g. "HP FHD Camera.brightness"
    std::map<std::string, HwSetting> cameraHw;
};

bool LoadConfig(const std::string& path, AppConfig& cfg);
bool SaveConfig(const std::string& path, const AppConfig& cfg, std::string& error);
