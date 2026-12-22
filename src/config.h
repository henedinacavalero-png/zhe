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
// Only newly seeded 场景1 uses half strength; explicit recommendations retain their full range.
void ApplyFirstSceneBeauty(BeautyParams& params);
void ApplyRecommendedBeauty(BeautyParams& params);
void ApplyNaturalPortrait(BeautyParams& params);
// Reverse lookup: which preset do these values correspond to (Custom if none)?
Preset MatchPreset(const BeautyParams& params);

// One-click makeup v2 themes (0=卸妆, 1..6 = 6 full-face signature themes).
constexpr int kMakeupPresetCount = 7;
const char* MakeupPresetNameZh(int index);
void ApplyMakeupPreset(int index, BeautyParams& params);

// ---------------------------------------------------------------------------
// Hotkey bindings (persisted under "hk.<action>" in config.json)
// ---------------------------------------------------------------------------
struct HotkeyBinding {
    uint32_t vk   = 0;
    bool ctrl     = false;
    bool alt      = false;
    bool shift    = false;

    bool Valid() const { return vk != 0; }
};

// Returns e.g. "Space", "M", "Ctrl+S", "F2", "未设置".
std::string FormatHotkey(const HotkeyBinding& hk);
// Parses "Space", "Ctrl+S", "F2", etc. back to a binding (vk==0 on failure).
HotkeyBinding ParseHotkey(const std::string& s);

struct HotkeyConfig {
    // Virtual-key codes as plain constants so this header stays windows.h-free.
    // (VK_SPACE == 0x20; letters/digits use their ASCII code.)
    HotkeyBinding toggleHide = {0x20, false, false, false}; // Space 一键隐藏/恢复
    HotkeyBinding split      = {'B',  false, false, false}; // B 分屏对比
    HotkeyBinding mirror     = {'M',  false, false, false}; // M 镜像
    HotkeyBinding grid       = {'G',  false, false, false}; // G 九宫格
    HotkeyBinding snapshot   = {'P',  false, false, false}; // P 截图
    HotkeyBinding crop       = {'C',  false, false, false}; // C 裁剪
    HotkeyBinding save       = {'S',  true,  false, false}; // Ctrl+S 保存
};

struct AppConfig {
    std::string deviceName;      // empty = use the first camera
    int width = 1920;
    int height = 1080;
    int fps = 30;
    BeautyParams beauty;
    std::string preset = "natural";
    bool push = true;
    bool minimized = false;
    bool portraitOutput = false;  // global orientation, independent of the scene
    bool fluentMode = false;  // Global GPU skin path, never switched by a scene.
    int aiMatteQuality = 0;   // 0=智能自动(推荐) 1=高清发丝(448x252) 2=均衡高清(320x180) 3=极速流畅(256x144)
    HotkeyConfig hotkeys;

    // key = "<device name>.<CameraProps::Key>", e.g. "HP FHD Camera.brightness"
    std::map<std::string, HwSetting> cameraHw;
};

bool LoadConfig(const std::string& path, AppConfig& cfg);
bool SaveConfig(const std::string& path, const AppConfig& cfg, std::string& error);
