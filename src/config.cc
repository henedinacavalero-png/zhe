// ------------------------------------------------------------------
// config.cc
// ------------------------------------------------------------------
#include "config.h"

#include <windows.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

// ---------------------------------------------------------------------------
// FormatHotkey / ParseHotkey
// ---------------------------------------------------------------------------

static struct { const char* name; uint32_t vk; } kVkNames[] = {
    {"Space", VK_SPACE}, {"Enter", VK_RETURN}, {"Backspace", VK_BACK},
    {"Tab", VK_TAB}, {"Escape", VK_ESCAPE}, {"Delete", VK_DELETE},
    {"Insert", VK_INSERT}, {"Home", VK_HOME}, {"End", VK_END},
    {"PageUp", VK_PRIOR}, {"PageDown", VK_NEXT},
    {"Left", VK_LEFT}, {"Right", VK_RIGHT}, {"Up", VK_UP}, {"Down", VK_DOWN},
    {"F1", VK_F1}, {"F2", VK_F2}, {"F3", VK_F3}, {"F4", VK_F4},
    {"F5", VK_F5}, {"F6", VK_F6}, {"F7", VK_F7}, {"F8", VK_F8},
    {"F9", VK_F9}, {"F10", VK_F10}, {"F11", VK_F11}, {"F12", VK_F12},
};

std::string FormatHotkey(const HotkeyBinding& hk) {
    if (!hk.Valid()) return "未设置";
    std::string s;
    if (hk.ctrl)  s += "Ctrl+";
    if (hk.alt)   s += "Alt+";
    if (hk.shift) s += "Shift+";
    for (auto& e : kVkNames) {
        if ((uint32_t)e.vk == hk.vk) { s += e.name; return s; }
    }
    // Single printable ASCII letter/digit.
    if (hk.vk >= 'A' && hk.vk <= 'Z') { s += (char)hk.vk; return s; }
    if (hk.vk >= '0' && hk.vk <= '9') { s += (char)hk.vk; return s; }
    char buf[8]; sprintf_s(buf, sizeof(buf), "0x%02X", hk.vk);
    s += buf;
    return s;
}

HotkeyBinding ParseHotkey(const std::string& raw) {
    HotkeyBinding hk;
    std::string s = raw;
    // Strip modifier prefixes.
    auto stripPrefix = [&](const char* pfx, bool& flag) {
        const size_t n = strlen(pfx);
        if (s.size() > n && s.substr(0, n) == pfx) { flag = true; s = s.substr(n); }
    };
    stripPrefix("Ctrl+",  hk.ctrl);
    stripPrefix("Alt+",   hk.alt);
    stripPrefix("Shift+", hk.shift);
    for (auto& e : kVkNames) {
        if (s == e.name) { hk.vk = (uint32_t)e.vk; return hk; }
    }
    if (s.size() == 1) {
        const char c = (char)std::toupper((unsigned char)s[0]);
        if ((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9')) {
            hk.vk = (uint32_t)c;
            return hk;
        }
    }
    return HotkeyBinding{};  // vk == 0 → invalid
}

// Helper: write one hotkey binding as "hk.<action>": "<formatted>"
static void WriteHk(std::string& out, char* buf, size_t bufsz,
                    const char* key, const HotkeyBinding& hk) {
    const std::string fmt = FormatHotkey(hk);
    snprintf(buf, bufsz, "  \"hk.%s\": \"%s\",\n", key, fmt.c_str());
    out += buf;
}

// Helper: read one hotkey from the flat JSON text if present.
// Defined after GetString (inside the anonymous namespace) — see ReadHk below.

namespace {

std::wstring PathToWide(const std::string& s) {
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

std::string ReadAllText(const std::string& path) {
    const std::wstring wp = PathToWide(path);
    FILE* f = nullptr;
    if (_wfopen_s(&f, wp.c_str(), L"rb") != 0 || !f) return {};
    std::string data;
    char buf[4096];
    size_t n = 0;
    while ((n = fread(buf, 1, sizeof(buf), f)) > 0) data.append(buf, n);
    fclose(f);
    return data;
}

// find "key" then return the raw token after the colon
bool FindRaw(const std::string& json, const char* key, std::string& out) {
    const std::string pat = std::string("\"") + key + "\"";
    size_t p = json.find(pat);
    if (p == std::string::npos) return false;
    p = json.find(':', p + pat.size());
    if (p == std::string::npos) return false;
    ++p;
    while (p < json.size() && (json[p] == ' ' || json[p] == '\t' || json[p] == '\r' || json[p] == '\n')) ++p;
    if (p >= json.size()) return false;

    if (json[p] == '"') {
        ++p;
        std::string s;
        while (p < json.size() && json[p] != '"') {
            if (json[p] == '\\' && p + 1 < json.size()) {
                ++p;
                switch (json[p]) {
                    case 'n': s += '\n'; break;
                    case 't': s += '\t'; break;
                    case 'r': s += '\r'; break;
                    default: s += json[p]; break;
                }
            } else {
                s += json[p];
            }
            ++p;
        }
        out = s;
        return true;
    }

    size_t e = p;
    while (e < json.size() && json[e] != ',' && json[e] != '}' && json[e] != '\r' && json[e] != '\n') ++e;
    out = json.substr(p, e - p);
    while (!out.empty() && (out.back() == ' ' || out.back() == '\t')) out.pop_back();
    return true;
}

bool GetInt(const std::string& json, const char* key, int& v) {
    std::string raw;
    if (!FindRaw(json, key, raw)) return false;
    v = atoi(raw.c_str());
    return true;
}

bool GetFloat(const std::string& json, const char* key, float& v) {
    std::string raw;
    if (!FindRaw(json, key, raw)) return false;
    v = (float)atof(raw.c_str());
    return true;
}

bool GetBool(const std::string& json, const char* key, bool& v) {
    std::string raw;
    if (!FindRaw(json, key, raw)) return false;
    v = (raw == "true" || raw == "1");
    return true;
}

bool GetString(const std::string& json, const char* key, std::string& v) {
    std::string raw;
    if (!FindRaw(json, key, raw)) return false;
    v = raw;
    return true;
}

// Read one "hk.<action>" binding; missing/invalid keys keep the default.
void ReadHk(const std::string& json, const char* key, HotkeyBinding& hk) {
    std::string raw;
    const std::string fullKey = std::string("hk.") + key;
    if (!GetString(json, fullKey.c_str(), raw)) return;
    const HotkeyBinding parsed = ParseHotkey(raw);
    if (parsed.Valid()) hk = parsed;
}

std::string EscapeJson(const std::string& s) {
    std::string out;
    for (char c : s) {
        if (c == '"' || c == '\\') {
            out += '\\';
            out += c;
        } else if (c == '\n') {
            out += "\\n";
        } else {
            out += c;
        }
    }
    return out;
}

// every quoted scalar in the file, in order - used to enumerate "hw." keys
std::vector<std::string> QuotedTokens(const std::string& json) {
    std::vector<std::string> out;
    size_t p = 0;
    while (p < json.size()) {
        if (json[p] != '"') {
            ++p;
            continue;
        }
        ++p;
        std::string s;
        while (p < json.size() && json[p] != '"') {
            if (json[p] == '\\' && p + 1 < json.size()) {
                ++p;
                switch (json[p]) {
                    case 'n': s += '\n'; break;
                    case 't': s += '\t'; break;
                    case 'r': s += '\r'; break;
                    default: s += json[p]; break;
                }
            } else {
                s += json[p];
            }
            ++p;
        }
        if (p < json.size()) ++p;  // closing quote
        out.push_back(s);
    }
    return out;
}

}  // namespace

const char* PresetKey(Preset p) {
    switch (p) {
        case Preset::Natural: return "natural";
        case Preset::Fresh: return "fresh";
        case Preset::Backlight: return "backlight";
        case Preset::Original: return "original";
        default: return "custom";
    }
}

// Presets only touch the skin + light pipeline: every geometry and makeup value
// stays 0, so clicking a preset can never distort the picture.
void ApplyPreset(Preset p, BeautyParams& params) {
    auto zeroFaceAndLut = [&]() {
        params.slimFace = 0.0f;
        params.bigEye = 0.0f;
        params.chin = 0.0f;
        params.noseSlim = 0.0f;
        params.smile = 0.0f;
        params.forehead = 0.0f;
        params.sculpt = FaceWarpParams{};
        params.darkCircle = 0.0f;
        params.nasolabial = 0.0f;
        params.eyebrow = 0.0f;
        params.browStyle = params.browColor = 0;
        params.lipstick = 0.0f;
        params.lipstickColor = 0;
        params.lipFinish = 0;
        params.blusher = 0.0f;
        params.blusherStyle = 0;
        params.contour = 0.0f;
        params.eyeMakeup = 0.0f;
        params.eyeStyle = 0;
        params.aegyoSal = 0.0f;
        params.contactLens = 0.0f;
        params.contactShade = 0;
        params.brightEye = 0.0f;
        params.whitenTeeth = 0.0f;
        params.videoFxStyle = 0;
        params.lutPath.clear();
        params.lutStrength = 0.0f;
    };
    switch (p) {
        case Preset::Natural:
            // Style 1 = 清透冷白
            params.smooth = 3.0f;
            params.white = 2.5f;
            params.brightness = 0.00f;
            params.sharpen = 2.5f;
            params.ruddy = 1.5f;
            params.shadowLift = 3.0f;
            params.highlightRoll = 2.0f;
            params.faceLight = 1.5f;
            params.softGlow = 2.0f;
            params.contrast = 0.5f;
            params.vibrance = 0.5f;
            params.warmth = -0.5f;
            params.tint = 0.0f;
            params.toneStyle = 1;
            params.toneStrength = 3.5f;
            zeroFaceAndLut();
            break;
        case Preset::Fresh:
            params.smooth = 3.5f;
            params.white = 4.0f;
            params.brightness = 0.00f;
            params.sharpen = 2.5f;
            params.ruddy = 1.0f;
            params.shadowLift = 2.5f;
            params.highlightRoll = 2.0f;
            params.faceLight = 2.0f;
            params.softGlow = 2.5f;
            params.contrast = 0.5f;
            params.vibrance = 0.5f;
            params.warmth = -1.5f;
            params.tint = 0.3f;
            params.toneStyle = 1;
            params.toneStrength = 6.0f;
            zeroFaceAndLut();
            break;
        case Preset::Backlight:
            params.smooth = 3.0f;
            params.white = 2.5f;
            params.brightness = 0.00f;
            params.sharpen = 2.5f;
            params.ruddy = 1.5f;
            params.shadowLift = 5.5f;
            params.highlightRoll = 4.5f;
            params.faceLight = 3.0f;
            params.softGlow = 2.0f;
            params.contrast = 0.5f;
            params.vibrance = 0.5f;
            params.warmth = 0.0f;
            params.tint = 0.0f;
            params.toneStyle = 2;
            params.toneStrength = 3.0f;
            zeroFaceAndLut();
            break;
        case Preset::Original:
            params.smooth = 0.0f;
            params.white = 0.0f;
            params.brightness = 0.0f;
            params.sharpen = 0.0f;
            params.ruddy = 0.0f;
            params.shadowLift = 0.0f;
            params.highlightRoll = 0.0f;
            params.faceLight = 0.0f;
            params.softGlow = 0.0f;
            params.contrast = 0.0f;
            params.vibrance = 0.0f;
            params.warmth = 0.0f;
            params.tint = 0.0f;
            params.toneStyle = 0;
            params.toneStrength = 0.0f;
            zeroFaceAndLut();
            break;
        default:
            break;  // Custom: keep whatever is there
    }
}

const char* PresetLabelZh(Preset p) {
    switch (p) {
        case Preset::Natural: return "自然通透";
        case Preset::Fresh: return "清冷白皙";
        case Preset::Backlight: return "逆光补光";
        case Preset::Original: return "原画";
        default: return "自定义";
    }
}

const char* MakeupPresetNameZh(int index) {
    static const char* const kNames[kMakeupPresetCount] = {
        "一键卸妆",
        "清透伪素颜",
        "纯欲蜜桃妆",
        "元气直播妆",
        "复古港风妆",
        "温柔奶杏妆",
        "清冷轻欧美",
    };
    if (index < 0 || index >= kMakeupPresetCount) return kNames[0];
    return kNames[index];
}

// Scenes saved before the integrated eye look had separate shadow, lash and
// liner sliders. Pick the nearest look and keep the strongest layer's value.
// When all of them were explicitly zero, the eye look stays off.
static void MigrateLegacyEyes(const std::string& json, BeautyParams& p) {
    float shadow = 0, lashes = -1, liner = 0;
    int shade = 0;
    const bool any = GetFloat(json, "eyeshadow", shadow) | GetFloat(json, "eyelashes", lashes) |
                     GetFloat(json, "eyeliner", liner);
    if (!any) return;
    GetInt(json, "eyeshadow_color", shade);
    // 奶咖 蜜桃 碎金 元气 芋紫 烟熏 -> 清透浅棕 暖阳元气 星光深邃 暖阳元气 柔雾丁香 星光深邃
    constexpr int kNearest[] = {0,3,1,3,4,1};
    p.eyeStyle = kNearest[std::clamp(shade,0,5)];
    // A pronounced liner without much powder reads as a cat eye.
    if (liner >= 5.0f && liner > shadow + 2.0f) p.eyeStyle = 2;
    p.eyeMakeup = std::clamp((std::max)({shadow, lashes, liner}), 0.0f, 10.0f);
}

void ApplyMakeupPreset(int index, BeautyParams& p) {
    p.muteMakeup = false;
    // Reset all makeup v2 channels first so switching themes never leaves stray settings
    p.lipstick = 0.0f; p.lipstickColor = 0; p.lipFinish = 0;
    p.blusher = 0.0f;  p.blusherStyle = 0;
    p.contour = 0.0f;
    p.eyeMakeup = 0.0f; p.eyeStyle = 0;
    p.aegyoSal = 0.0f;
    p.contactLens = 0.0f; p.contactShade = 0;
    p.eyebrow = 0.0f; p.browStyle = p.browColor = 0;
    p.brightEye = 0.0f;
    p.whitenTeeth = 0.0f;
    switch (index) {
        case 1:  // 清透伪素颜: soft nude gloss + light brow + gentle aegyo-sal + bright eye
            p.lipstick = 3.2f; p.lipstickColor = 0; p.lipFinish = 1;
            p.blusher = 2.4f;  p.blusherStyle = 0;
            p.contour = 2.0f;
            p.eyeMakeup = 2.5f; p.eyeStyle = 0;
            p.aegyoSal = 2.8f;
            p.eyebrow = 2.5f;  p.browColor = 1;
            p.brightEye = 3.0f;
            p.whitenTeeth = 2.5f;
            break;
        case 2:  // 纯欲蜜桃妆: juicy peach bite lip + drunk blush + peach shadow + prominent aegyo-sal + brown contacts
            p.lipstick = 5.0f; p.lipstickColor = 2; p.lipFinish = 2;
            p.blusher = 4.6f;  p.blusherStyle = 1;
            p.contour = 2.5f;
            p.eyeMakeup = 4.5f; p.eyeStyle = 5;
            p.aegyoSal = 4.8f;
            p.contactLens = 3.8f; p.contactShade = 0;
            p.eyebrow = 2.8f;  p.browColor = 2;
            p.brightEye = 4.0f;
            p.whitenTeeth = 3.0f;
            break;
        case 3:  // 元气直播妆: grapefruit gloss + apple blush + rose-gold lid + 3D nose contour
            p.lipstick = 4.8f; p.lipstickColor = 6; p.lipFinish = 1;
            p.blusher = 3.8f;  p.blusherStyle = 0;
            p.contour = 4.0f;
            p.eyeMakeup = 4.5f; p.eyeStyle = 3;
            p.aegyoSal = 3.8f;
            p.contactLens = 3.2f; p.contactShade = 3;
            p.eyebrow = 3.6f;  p.browColor = 0;
            p.brightEye = 4.2f;
            p.whitenTeeth = 3.5f;
            break;
        case 4:  // 复古港风妆: velvet crimson red + sculpted blush + strong 3D contour + dark brows
            p.lipstick = 6.2f; p.lipstickColor = 3; p.lipFinish = 0;
            p.blusher = 3.5f;  p.blusherStyle = 3;
            p.contour = 5.2f;
            p.eyeMakeup = 5.5f; p.eyeStyle = 2;
            p.aegyoSal = 2.2f;
            p.eyebrow = 4.8f;  p.browColor = 0;
            p.brightEye = 3.8f;
            p.whitenTeeth = 4.0f;
            break;
        case 5:  // 温柔奶杏妆: caramel milk-tea gloss + apricot blush + sunset brown lid + soft brown brow
            p.lipstick = 4.4f; p.lipstickColor = 4; p.lipFinish = 1;
            p.blusher = 4.0f;  p.blusherStyle = 2;
            p.contour = 3.4f;
            p.eyeMakeup = 5.0f; p.eyeStyle = 0;
            p.aegyoSal = 3.4f;
            p.contactLens = 3.5f; p.contactShade = 0;
            p.eyebrow = 3.2f;  p.browColor = 2;
            p.brightEye = 3.5f;
            p.whitenTeeth = 2.8f;
            break;
        case 6:  // 清冷轻欧美: dry-rose matte + sculpted contour + light smoky shadow + misty gray contacts
            p.lipstick = 5.2f; p.lipstickColor = 7; p.lipFinish = 0;
            p.blusher = 3.2f;  p.blusherStyle = 3;
            p.contour = 5.8f;
            p.eyeMakeup = 5.5f; p.eyeStyle = 4;
            p.aegyoSal = 2.0f;
            p.contactLens = 4.6f; p.contactShade = 1;
            p.eyebrow = 4.4f;  p.browColor = 0;
            p.brightEye = 4.0f;
            p.whitenTeeth = 3.5f;
            break;
        default:  // 0: 一键卸妆 (already cleared above)
            break;
    }
}

Preset PresetFromKey(const std::string& key) {
    if (key == "natural") return Preset::Natural;
    if (key == "fresh") return Preset::Fresh;
    if (key == "backlight") return Preset::Backlight;
    if (key == "original") return Preset::Original;
    return Preset::Custom;
}

// Explicitly applying a look leaves camera, framing, matting and mirror alone.
void ApplyRecommendedBeauty(BeautyParams& params) {
    params.smooth = 2.95f;
    params.skinTexture = 4.42f;
    params.white = 4.57f;
    params.brightness = 0.0f;
    params.sharpen = 2.50f;
    params.ruddy = 1.36f;
    params.darkCircle = 0.0f;
    params.nasolabial = 0.0f;
    params.slimFace = 3.13f;
    params.bigEye = 6.31f;
    params.chin = -1.16f;
    params.noseSlim = 7.35f;
    params.smile = 0.0f;
    params.forehead = -0.20f;
    params.sculpt = FaceWarpParams{};
    params.sculpt.headShrink = 0.306f;
    params.sculpt.vFace = 0.455f;
    params.sculpt.cheekbone = 0.182f;
    params.sculpt.jawbone = -0.116f;
    params.sculpt.eyeWidth = -0.040f;
    params.sculpt.noseWing = 0.434f;
    params.sculpt.noseBridge = 0.419f;
    params.sculpt.noseTip = 0.551f;
    params.sculpt.browThick = 0.035f;
    params.eyebrow = 0.0f;
    params.browStyle = params.browColor = 0;
    params.lipstick = 0.0f;
    params.lipstickColor = 0;
    params.lipFinish = 0;
    params.blusher = 0.0f;
    params.blusherStyle = 0;
    params.contour = 0.0f;
    params.eyeMakeup = 0.0f;
    params.eyeStyle = 0;
    params.aegyoSal = 0.0f;
    params.contactLens = 0.0f;
    params.contactShade = 0;
    params.brightEye = 0.0f;
    params.whitenTeeth = 0.0f;
    params.autoColorAlign = false;
    params.shadowLift = params.highlightRoll = params.faceLight = params.softGlow = 0.0f;
    params.contrast = params.vibrance = params.warmth = params.tint = 0.0f;
    params.toneStyle = 0;
    params.toneStrength = 0.0f;
    params.lutPath.clear();
    params.lutStrength = 0.0f;
    params.muteSkin = params.muteWarp = params.muteMakeup = params.muteFilter = false;
}

// Only called when there is no 场景1. Texture retention is a ratio, not
// effect strength. Keep the ratio, colour selection and all slider ranges.
void ApplyFirstSceneBeauty(BeautyParams& p) {
    ApplyRecommendedBeauty(p);
    p.smooth *= 0.5f;
    p.white *= 0.5f;
    p.sharpen *= 0.5f;
    p.ruddy *= 0.5f;
    p.slimFace *= 0.5f;
    p.bigEye *= 0.5f;
    p.chin *= 0.5f;
    p.noseSlim *= 0.5f;
    p.forehead *= 0.5f;
    p.sculpt.headShrink *= 0.5f;
    p.sculpt.crownHeight = -0.293f * 0.5f;
    p.sculpt.vFace *= 0.5f;
    p.sculpt.cheekbone *= 0.5f;
    p.sculpt.jawbone *= 0.5f;
    p.sculpt.eyeWidth *= 0.5f;
    p.sculpt.noseWing *= 0.5f;
    p.sculpt.noseBridge *= 0.5f;
    p.sculpt.noseTip *= 0.5f;
    p.sculpt.browThick *= 0.5f;
    p.toneStyle = 9;  // 清晰课堂
    p.toneStrength = 7.83f * 0.5f;
}

void ApplyNaturalPortrait(BeautyParams& p) {
    ApplyRecommendedBeauty(p);
}

Preset MatchPreset(const BeautyParams& params) {
    if (params.sculpt.smallFace > 0.0f || params.sculpt.carveFace > 0.0f ||
        params.eyeMakeup > 0.0f)
        return Preset::Custom;
    const Preset candidates[] = {Preset::Natural, Preset::Fresh, Preset::Backlight, Preset::Original};
    for (Preset p : candidates) {
        BeautyParams probe;
        ApplyPreset(p, probe);
        if (fabsf(probe.smooth - params.smooth) < 0.01f && fabsf(probe.white - params.white) < 0.01f &&
            fabsf(probe.brightness - params.brightness) < 0.005f &&
            fabsf(probe.ruddy - params.ruddy) < 0.01f &&
            fabsf(probe.slimFace - params.slimFace) < 0.01f &&
            fabsf(probe.bigEye - params.bigEye) < 0.01f &&
            fabsf(probe.chin - params.chin) < 0.01f &&
            fabsf(probe.noseSlim - params.noseSlim) < 0.01f &&
            fabsf(probe.smile - params.smile) < 0.01f &&
            fabsf(probe.forehead - params.forehead) < 0.01f &&
            fabsf(probe.darkCircle - params.darkCircle) < 0.01f &&
            fabsf(probe.nasolabial - params.nasolabial) < 0.01f &&
            fabsf(probe.eyebrow - params.eyebrow) < 0.01f &&
            fabsf(probe.lipstick - params.lipstick) < 0.01f &&
            probe.lipstickColor == params.lipstickColor &&
            fabsf(probe.blusher - params.blusher) < 0.01f &&
            probe.blusherStyle == params.blusherStyle &&
            fabsf(probe.brightEye - params.brightEye) < 0.01f &&
            fabsf(probe.whitenTeeth - params.whitenTeeth) < 0.01f &&
            fabsf(probe.shadowLift - params.shadowLift) < 0.01f &&
            fabsf(probe.highlightRoll - params.highlightRoll) < 0.01f &&
            fabsf(probe.faceLight - params.faceLight) < 0.01f &&
            fabsf(probe.softGlow - params.softGlow) < 0.01f &&
            fabsf(probe.contrast - params.contrast) < 0.01f &&
            fabsf(probe.vibrance - params.vibrance) < 0.01f &&
            fabsf(probe.warmth - params.warmth) < 0.01f &&
            fabsf(probe.tint - params.tint) < 0.01f &&
            probe.toneStyle == params.toneStyle &&
            fabsf(probe.toneStrength - params.toneStrength) < 0.01f &&
            fabsf(probe.lutStrength - params.lutStrength) < 0.01f) {
            return p;
        }
    }
    return Preset::Custom;
}

bool LoadConfig(const std::string& path, AppConfig& cfg) {    const std::string json = ReadAllText(path);
    if (json.empty()) return false;  // missing or empty -> keep defaults

    GetString(json, "device", cfg.deviceName);
    GetInt(json, "width", cfg.width);
    GetInt(json, "height", cfg.height);
    GetInt(json, "fps", cfg.fps);
    GetFloat(json, "smooth", cfg.beauty.smooth);
    GetFloat(json, "skin_texture", cfg.beauty.skinTexture);
    GetFloat(json, "white", cfg.beauty.white);
    GetFloat(json, "brightness", cfg.beauty.brightness);
    GetFloat(json, "sharpen", cfg.beauty.sharpen);
    GetFloat(json, "ruddy", cfg.beauty.ruddy);
    GetFloat(json, "slim_face", cfg.beauty.slimFace);
    GetFloat(json, "big_eye", cfg.beauty.bigEye);
    GetFloat(json, "chin", cfg.beauty.chin);
    GetFloat(json, "nose_slim", cfg.beauty.noseSlim);
    GetFloat(json, "smile", cfg.beauty.smile);
    GetFloat(json, "forehead", cfg.beauty.forehead);
    GetFloat(json, "dark_circle", cfg.beauty.darkCircle);
    GetFloat(json, "nasolabial", cfg.beauty.nasolabial);
    GetFloat(json, "eyebrow", cfg.beauty.eyebrow);
    GetInt(json, "brow_color", cfg.beauty.browColor);
    GetInt(json, "brow_style", cfg.beauty.browStyle);
    GetFloat(json, "lipstick", cfg.beauty.lipstick);
    GetInt(json, "lip_finish", cfg.beauty.lipFinish);
    GetFloat(json, "blusher", cfg.beauty.blusher);
    GetInt(json, "blusher_style", cfg.beauty.blusherStyle);
    GetFloat(json, "contour", cfg.beauty.contour);
    if (!GetFloat(json, "eye_makeup", cfg.beauty.eyeMakeup)) MigrateLegacyEyes(json, cfg.beauty);
    else GetInt(json, "eye_style", cfg.beauty.eyeStyle);
    GetFloat(json, "aegyo_sal", cfg.beauty.aegyoSal);
    GetFloat(json, "contact_lens", cfg.beauty.contactLens);
    GetInt(json, "contact_shade", cfg.beauty.contactShade);
    GetFloat(json, "bright_eye", cfg.beauty.brightEye);
    GetFloat(json, "whiten_teeth", cfg.beauty.whitenTeeth);
    {
        float lipColorIdx = (float)cfg.beauty.lipstickColor;
        GetFloat(json, "lipstick_color", lipColorIdx);
        cfg.beauty.lipstickColor = (int)lipColorIdx;
    }
    // Colour / light / LUT pass. Old config.json files simply lack these keys
    // and keep the clean defaults (autoColorAlign=true aligns dim/blue cams).
    GetBool(json, "auto_color_align", cfg.beauty.autoColorAlign);
    GetFloat(json, "shadow_lift", cfg.beauty.shadowLift);
    GetFloat(json, "highlight_roll", cfg.beauty.highlightRoll);
    GetFloat(json, "face_light", cfg.beauty.faceLight);
    GetFloat(json, "soft_glow", cfg.beauty.softGlow);
    GetFloat(json, "contrast", cfg.beauty.contrast);
    GetFloat(json, "vibrance", cfg.beauty.vibrance);
    GetFloat(json, "warmth", cfg.beauty.warmth);
    GetFloat(json, "tint", cfg.beauty.tint);
    {
        float style = (float)cfg.beauty.toneStyle;
        GetFloat(json, "tone_style", style);
        cfg.beauty.toneStyle = (int)style;
    }
    GetFloat(json, "tone_strength", cfg.beauty.toneStrength);
    GetString(json, "lut_path", cfg.beauty.lutPath);
    GetFloat(json, "lut_strength", cfg.beauty.lutStrength);

    // Framing / transform pass
    GetFloat(json, "zoom", cfg.beauty.zoom);
    GetFloat(json, "pan_x", cfg.beauty.panX);
    GetFloat(json, "pan_y", cfg.beauty.panY);
    GetBool(json, "flip_v", cfg.beauty.flipV);
    GetInt(json, "rotation", cfg.beauty.rotation);
    GetBool(json, "crop_43", cfg.beauty.crop43);
    GetBool(json, "crop_43_auto", cfg.beauty.crop43AutoCenter);
    GetFloat(json, "crop_43_pan", cfg.beauty.crop43Pan);

    // Free crop + canvas placement (v5.5)
    GetFloat(json, "crop_l", cfg.beauty.cropL);
    GetFloat(json, "crop_r", cfg.beauty.cropR);
    GetFloat(json, "crop_t", cfg.beauty.cropT);
    GetFloat(json, "crop_b", cfg.beauty.cropB);
    GetFloat(json, "canvas_scale", cfg.beauty.canvasScale);
    GetFloat(json, "canvas_off_x", cfg.beauty.canvasOffX);
    GetFloat(json, "canvas_off_y", cfg.beauty.canvasOffY);

    // Legacy 9:16 fields: read but never applied (kept for old files).
    GetBool(json, "portrait_916", cfg.beauty.portrait916);
    GetBool(json, "portrait_native", cfg.beauty.portraitNative);

    // GPU Douyin creative effects, ambient animations & face stickers
    GetInt(json, "video_fx_style", cfg.beauty.videoFxStyle);
    GetFloat(json, "video_fx_strength", cfg.beauty.videoFxStrength);
    GetInt(json, "anim_style", cfg.beauty.animStyle);
    GetFloat(json, "anim_strength", cfg.beauty.animStrength);
    GetFloat(json, "anim_speed", cfg.beauty.animSpeed);
    GetBool(json, "expr_smile", cfg.beauty.exprSmile);
    GetBool(json, "expr_mouth", cfg.beauty.exprMouth);
    GetBool(json, "expr_wink", cfg.beauty.exprWink);
    GetBool(json, "expr_brow", cfg.beauty.exprBrow);
    GetString(json, "sticker_path", cfg.beauty.stickerPath);
    GetFloat(json, "sticker_scale", cfg.beauty.stickerScale);
    GetFloat(json, "sticker_offset_y", cfg.beauty.stickerOffsetY);
    if (!GetBool(json, "sticker_legacy_placement", cfg.beauty.stickerLegacyPlacement)) {
        cfg.beauty.stickerLegacyPlacement = !cfg.beauty.stickerPath.empty() &&
            (std::fabs(cfg.beauty.stickerScale-1) > 0.001f || std::fabs(cfg.beauty.stickerOffsetY) > 0.001f);
    }

    // Overlay / PNG border & mask pass
    GetString(json, "overlay_path", cfg.beauty.overlayPath);
    GetInt(json, "overlay_mode", cfg.beauty.overlayMode);
    GetInt(json, "overlay_blend", cfg.beauty.overlayBlend);
    GetFloat(json, "overlay_opacity", cfg.beauty.overlayOpacity);
    GetFloat(json, "overlay_scale", cfg.beauty.overlayScale);
    GetFloat(json, "overlay_margin", cfg.beauty.overlayMargin);

    // Smart Matting (AI Portrait Matting + Green/Blue Screen + Bokeh Blur)
    GetBool(json, "chroma_enabled", cfg.beauty.chromaEnabled);
    GetInt(json, "chroma_key_mode", cfg.beauty.chromaKeyMode);
    GetFloat(json, "chroma_key_r", cfg.beauty.chromaKeyR);
    GetFloat(json, "chroma_key_g", cfg.beauty.chromaKeyG);
    GetFloat(json, "chroma_key_b", cfg.beauty.chromaKeyB);
    GetFloat(json, "chroma_similarity", cfg.beauty.chromaSimilarity);
    GetFloat(json, "chroma_smoothness", cfg.beauty.chromaSmoothness);
    GetFloat(json, "chroma_spill", cfg.beauty.chromaSpill);
    // Prior releases shared all three adjustments between both modes.
    if (!GetBool(json, "chroma_protect_person", cfg.beauty.chromaProtectPerson))
        cfg.beauty.chromaProtectPerson = true;
    if (!GetFloat(json, "chroma_key_similarity", cfg.beauty.chromaKeySimilarity))
        cfg.beauty.chromaKeySimilarity = cfg.beauty.chromaSimilarity;
    if (!GetFloat(json, "chroma_key_smoothness", cfg.beauty.chromaKeySmoothness))
        cfg.beauty.chromaKeySmoothness = cfg.beauty.chromaSmoothness;
    if (!GetFloat(json, "chroma_key_spill", cfg.beauty.chromaKeySpill))
        cfg.beauty.chromaKeySpill = cfg.beauty.chromaSpill;
    GetFloat(json, "chroma_bg_blur", cfg.beauty.chromaBgBlur);
    GetInt(json, "chroma_bg_mode", cfg.beauty.chromaBgMode);
    GetInt(json, "chroma_solid_index", cfg.beauty.chromaSolidIndex);
    GetString(json, "chroma_bg_path", cfg.beauty.chromaBgPath);

    GetBool(json, "mirror", cfg.beauty.mirror);
    GetString(json, "preset", cfg.preset);
    GetBool(json, "output_portrait", cfg.portraitOutput);
    GetBool(json, "fluent_mode", cfg.fluentMode);
    if (GetInt(json, "ai_matte_quality", cfg.aiMatteQuality)) {
        cfg.aiMatteQuality = std::clamp(cfg.aiMatteQuality, 0, 3);
    }
    GetBool(json, "push", cfg.push);
    GetBool(json, "minimized", cfg.minimized);

    // Hotkey bindings (optional; missing keys fall back to defaults).
    ReadHk(json, "toggle_hide", cfg.hotkeys.toggleHide);
    ReadHk(json, "split",       cfg.hotkeys.split);
    ReadHk(json, "mirror",      cfg.hotkeys.mirror);
    ReadHk(json, "grid",        cfg.hotkeys.grid);
    ReadHk(json, "snapshot",    cfg.hotkeys.snapshot);
    ReadHk(json, "crop",        cfg.hotkeys.crop);
    ReadHk(json, "save",        cfg.hotkeys.save);

    // v5.0 YY dense-warp sculpt fields (table-driven, 100% backward compatible)
    struct SculptField {
        const char* key;
        float* ptr;
        bool unit01;
    };
    FaceWarpParams& sc = cfg.beauty.sculpt;
    const SculptField kSculptFields[] = {
        {"sc_head_shrink", &sc.headShrink, true},
        {"sc_crown_h", &sc.crownHeight, false},
        {"sc_crown_w", &sc.crownWidth, false},
        {"sc_crown_wl", &sc.crownWidthL, false},
        {"sc_crown_wr", &sc.crownWidthR, false},
        {"sc_mid_face", &sc.midFace, false},
        {"sc_philtrum", &sc.philtrum, false},
        {"sc_lower_face", &sc.lowerFace, false},
        {"sc_small_face", &sc.smallFace, true},
        {"sc_carve_face", &sc.carveFace, true},
        {"sc_v_face", &sc.vFace, true},
        {"sc_narrow_face", &sc.narrowFace, true},
        {"sc_cheekbone", &sc.cheekbone, false},
        {"sc_cheekbone_l", &sc.cheekboneL, false},
        {"sc_cheekbone_r", &sc.cheekboneR, false},
        {"sc_jawbone", &sc.jawbone, false},
        {"sc_jawbone_l", &sc.jawboneL, false},
        {"sc_jawbone_r", &sc.jawboneR, false},
        {"sc_big_eye_l", &sc.bigEyeL, false},
        {"sc_big_eye_r", &sc.bigEyeR, false},
        {"sc_eye_h", &sc.eyeHeight, false},
        {"sc_eye_w", &sc.eyeWidth, false},
        {"sc_eye_dist", &sc.eyeDist, false},
        {"sc_eye_posy", &sc.eyePosY, false},
        {"sc_inner_c", &sc.innerCorner, false},
        {"sc_inner_cl", &sc.innerCornerL, false},
        {"sc_inner_cr", &sc.innerCornerR, false},
        {"sc_outer_c", &sc.outerCorner, false},
        {"sc_outer_cl", &sc.outerCornerL, false},
        {"sc_outer_cr", &sc.outerCornerR, false},
        {"sc_eye_tilt", &sc.eyeTilt, false},
        {"sc_lower_lid", &sc.lowerLid, false},
        {"sc_lower_lidl", &sc.lowerLidL, false},
        {"sc_lower_lidr", &sc.lowerLidR, false},
        {"sc_nose_wing", &sc.noseWing, false},
        {"sc_nose_wingl", &sc.noseWingL, false},
        {"sc_nose_wingr", &sc.noseWingR, false},
        {"sc_nose_bridge", &sc.noseBridge, false},
        {"sc_nose_tip", &sc.noseTip, false},
        {"sc_nose_shiftx", &sc.noseShiftX, false},
        {"sc_nose_posy", &sc.nosePosY, false},
        {"sc_mouth_size", &sc.mouthSize, false},
        {"sc_lip_plump", &sc.lipPlump, false},
        {"sc_lip_upper", &sc.lipPlumpUpper, false},
        {"sc_lip_lower", &sc.lipPlumpLower, false},
        {"sc_mouth_tilt", &sc.mouthTilt, false},
        {"sc_mouth_shiftx", &sc.mouthShiftX, false},
        {"sc_mouth_posy", &sc.mouthPosY, false},
        {"sc_brow_thick", &sc.browThick, false},
        {"sc_brow_len", &sc.browLength, false},
        {"sc_brow_lenl", &sc.browLengthL, false},
        {"sc_brow_lenr", &sc.browLengthR, false},
        {"sc_brow_dist", &sc.browDist, false},
        {"sc_brow_tilt", &sc.browTilt, false},
        {"sc_brow_posy", &sc.browPosY, false},
        {"sc_brow_arch", &sc.browArch, false},
        {"sc_brow_archl", &sc.browArchL, false},
        {"sc_brow_archr", &sc.browArchR, false},
    };
    for (const auto& sf : kSculptFields) {
        if (GetFloat(json, sf.key, *sf.ptr)) {
            if (sf.unit01) {
                if (*sf.ptr < 0.0f) *sf.ptr = 0.0f;
                if (*sf.ptr > 1.0f) *sf.ptr = 1.0f;
            } else {
                if (*sf.ptr < -1.0f) *sf.ptr = -1.0f;
                if (*sf.ptr > 1.0f) *sf.ptr = 1.0f;
            }
        }
    }
    GetBool(json, "sc_glasses_protect", sc.glassesProtect);

    // Hardware overrides: "hw.<device>.<prop>": "<value>,<a|m>"
    cfg.cameraHw.clear();
    for (const std::string& k : QuotedTokens(json)) {
        if (k.size() <= 3 || k.compare(0, 3, "hw.") != 0) continue;
        std::string raw;
        if (!FindRaw(json, k.c_str(), raw)) continue;
        const size_t comma = raw.find(',');
        if (comma == std::string::npos) continue;
        const std::string num = raw.substr(0, comma);
        const std::string mode = raw.substr(comma + 1);
        HwSetting s;
        s.value = strtol(num.c_str(), nullptr, 10);
        s.autoMode = !mode.empty() && (mode[0] == 'a' || mode[0] == 'A');
        cfg.cameraHw[k.substr(3)] = s;
    }

    if (cfg.width < 160 || cfg.height < 120) {
        cfg.width = 960;
        cfg.height = 720;
    }
    if (cfg.fps < 5 || cfg.fps > 60) cfg.fps = 30;
    if (cfg.beauty.sharpen < 0.0f) cfg.beauty.sharpen = 0.0f;
    if (cfg.beauty.sharpen > 10.0f) cfg.beauty.sharpen = 10.0f;
    if (cfg.beauty.ruddy < 0.0f) cfg.beauty.ruddy = 0.0f;
    if (cfg.beauty.ruddy > 10.0f) cfg.beauty.ruddy = 10.0f;
    auto clamp01 = [](float& v) { if (v < 0.0f) v = 0.0f; if (v > 10.0f) v = 10.0f; };
    clamp01(cfg.beauty.skinTexture);
    clamp01(cfg.beauty.slimFace);
    clamp01(cfg.beauty.bigEye);
    clamp01(cfg.beauty.noseSlim);
    clamp01(cfg.beauty.smile);
    clamp01(cfg.beauty.darkCircle);
    clamp01(cfg.beauty.nasolabial);
    clamp01(cfg.beauty.eyebrow);
    clamp01(cfg.beauty.lipstick);
    clamp01(cfg.beauty.blusher);
    clamp01(cfg.beauty.contour);
    clamp01(cfg.beauty.eyeMakeup);
    clamp01(cfg.beauty.aegyoSal);
    clamp01(cfg.beauty.contactLens);
    clamp01(cfg.beauty.brightEye);
    clamp01(cfg.beauty.whitenTeeth);
    if (cfg.beauty.browStyle < 0 || cfg.beauty.browStyle >= kBrowStyleCount) cfg.beauty.browStyle = 0;
    if (cfg.beauty.browColor < 0 || cfg.beauty.browColor >= kBrowColorCount) cfg.beauty.browColor = 0;
    if (cfg.beauty.lipstickColor < 0 || cfg.beauty.lipstickColor >= kLipShadeCount)
        cfg.beauty.lipstickColor = 0;
    if (cfg.beauty.lipFinish < 0 || cfg.beauty.lipFinish >= kLipFinishCount) cfg.beauty.lipFinish = 0;
    if (cfg.beauty.blusherStyle < 0 || cfg.beauty.blusherStyle >= kBlushStyleCount)
        cfg.beauty.blusherStyle = 0;
    if (cfg.beauty.eyeStyle < 0 || cfg.beauty.eyeStyle >= kEyeStyleCount) cfg.beauty.eyeStyle = 0;
    if (cfg.beauty.contactShade < 0 || cfg.beauty.contactShade >= kContactShadeCount)
        cfg.beauty.contactShade = 0;
    if (cfg.beauty.videoFxStyle < 0 || cfg.beauty.videoFxStyle >= kVideoFxCount)
        cfg.beauty.videoFxStyle = 0;
    clamp01(cfg.beauty.videoFxStrength);
    if (cfg.beauty.animStyle < 0 || cfg.beauty.animStyle >= kAnimStyleCount)
        cfg.beauty.animStyle = 0;
    clamp01(cfg.beauty.animStrength);
    clamp01(cfg.beauty.animSpeed);
    if (cfg.beauty.stickerScale < 0.4f) cfg.beauty.stickerScale = 0.4f;
    if (cfg.beauty.stickerScale > 2.2f) cfg.beauty.stickerScale = 2.2f;
    if (cfg.beauty.stickerOffsetY < -0.5f) cfg.beauty.stickerOffsetY = -0.5f;
    if (cfg.beauty.stickerOffsetY > 0.5f) cfg.beauty.stickerOffsetY = 0.5f;
    clamp01(cfg.beauty.shadowLift);
    clamp01(cfg.beauty.highlightRoll);
    clamp01(cfg.beauty.faceLight);
    clamp01(cfg.beauty.softGlow);
    clamp01(cfg.beauty.toneStrength);
    clamp01(cfg.beauty.lutStrength);
    auto clampSigned = [](float& v) { if (v < -5.0f) v = -5.0f; if (v > 5.0f) v = 5.0f; };
    clampSigned(cfg.beauty.chin);
    clampSigned(cfg.beauty.forehead);
    clampSigned(cfg.beauty.contrast);
    clampSigned(cfg.beauty.vibrance);
    clampSigned(cfg.beauty.warmth);
    clampSigned(cfg.beauty.tint);
    if (cfg.beauty.toneStyle < 0) cfg.beauty.toneStyle = 0;
    if (cfg.beauty.toneStyle >= kToneStyleCount) cfg.beauty.toneStyle = 0;
    if (cfg.beauty.zoom < 1.0f) cfg.beauty.zoom = 1.0f;
    if (cfg.beauty.zoom > 2.0f) cfg.beauty.zoom = 2.0f;
    if (cfg.beauty.panX < -1.0f) cfg.beauty.panX = -1.0f;
    if (cfg.beauty.panX > 1.0f) cfg.beauty.panX = 1.0f;
    if (cfg.beauty.panY < -1.0f) cfg.beauty.panY = -1.0f;
    if (cfg.beauty.panY > 1.0f) cfg.beauty.panY = 1.0f;
    cfg.beauty.rotation = cfg.beauty.rotation & 3;
    if (cfg.beauty.overlayMode < 0 || cfg.beauty.overlayMode >= kOverlayModeCount)
        cfg.beauty.overlayMode = 0;
    cfg.beauty.overlayBlend = (cfg.beauty.overlayBlend == 1) ? 1 : 0;
    clamp01(cfg.beauty.overlayOpacity);
    if (cfg.beauty.overlayScale < 0.05f) cfg.beauty.overlayScale = 0.05f;
    if (cfg.beauty.overlayScale > 0.60f) cfg.beauty.overlayScale = 0.60f;
    if (cfg.beauty.overlayMargin < 0.0f) cfg.beauty.overlayMargin = 0.0f;
    if (cfg.beauty.overlayMargin > 0.12f) cfg.beauty.overlayMargin = 0.12f;
    auto clampUnit = [](float& v) { if (v < 0.0f) v = 0.0f; if (v > 1.0f) v = 1.0f; };
    cfg.beauty.chromaKeyMode = (cfg.beauty.chromaKeyMode == 1) ? 1 : 0;
    clampUnit(cfg.beauty.chromaKeyR);
    clampUnit(cfg.beauty.chromaKeyG);
    clampUnit(cfg.beauty.chromaKeyB);
    clamp01(cfg.beauty.chromaSimilarity);
    clamp01(cfg.beauty.chromaSmoothness);
    clamp01(cfg.beauty.chromaSpill);
    clamp01(cfg.beauty.chromaKeySimilarity);
    clamp01(cfg.beauty.chromaKeySmoothness);
    clamp01(cfg.beauty.chromaKeySpill);
    clamp01(cfg.beauty.chromaBgBlur);
    if (cfg.beauty.chromaBgMode < 0 || cfg.beauty.chromaBgMode > 2) cfg.beauty.chromaBgMode = 0;
    if (cfg.beauty.chromaSolidIndex < 0 || cfg.beauty.chromaSolidIndex >= kSolidBgCount)
        cfg.beauty.chromaSolidIndex = 4;
    return true;
}

bool SaveConfig(const std::string& path, const AppConfig& cfg, std::string& error) {
    char buf[512];
    std::string out;
    out += "{\n";
    sprintf_s(buf, sizeof(buf), "  \"device\": \"%s\",\n", EscapeJson(cfg.deviceName).c_str());
    out += buf;
    sprintf_s(buf, sizeof(buf), "  \"width\": %d,\n", cfg.width);
    out += buf;
    sprintf_s(buf, sizeof(buf), "  \"height\": %d,\n", cfg.height);
    out += buf;
    sprintf_s(buf, sizeof(buf), "  \"fps\": %d,\n", cfg.fps);
    out += buf;
    sprintf_s(buf, sizeof(buf), "  \"smooth\": %.2f,\n", cfg.beauty.smooth);
    out += buf;
    sprintf_s(buf, sizeof(buf), "  \"skin_texture\": %.2f,\n", cfg.beauty.skinTexture);
    out += buf;
    sprintf_s(buf, sizeof(buf), "  \"white\": %.2f,\n", cfg.beauty.white);
    out += buf;
    sprintf_s(buf, sizeof(buf), "  \"brightness\": %.2f,\n", cfg.beauty.brightness);
    out += buf;
    sprintf_s(buf, sizeof(buf), "  \"sharpen\": %.2f,\n", cfg.beauty.sharpen);
    out += buf;
    sprintf_s(buf, sizeof(buf), "  \"ruddy\": %.2f,\n", cfg.beauty.ruddy);
    out += buf;
    // One key per line: the loader is line-oriented, multi-pair lines silently
    // stopped it from seeing everything that followed them.
    sprintf_s(buf, sizeof(buf), "  \"slim_face\": %.2f,\n", cfg.beauty.slimFace);
    out += buf;
    sprintf_s(buf, sizeof(buf), "  \"big_eye\": %.2f,\n", cfg.beauty.bigEye);
    out += buf;
    sprintf_s(buf, sizeof(buf), "  \"chin\": %.2f,\n", cfg.beauty.chin);
    out += buf;
    sprintf_s(buf, sizeof(buf), "  \"nose_slim\": %.2f,\n", cfg.beauty.noseSlim);
    out += buf;
    sprintf_s(buf, sizeof(buf), "  \"smile\": %.2f,\n", cfg.beauty.smile);
    out += buf;
    sprintf_s(buf, sizeof(buf), "  \"forehead\": %.2f,\n", cfg.beauty.forehead);
    out += buf;
    sprintf_s(buf, sizeof(buf), "  \"dark_circle\": %.2f,\n", cfg.beauty.darkCircle);
    out += buf;
    sprintf_s(buf, sizeof(buf), "  \"nasolabial\": %.2f,\n", cfg.beauty.nasolabial);
    out += buf;
    sprintf_s(buf, sizeof(buf), "  \"eyebrow\": %.2f,\n", cfg.beauty.eyebrow);
    out += buf;
    sprintf_s(buf, sizeof(buf), "  \"brow_style\": %d,\n", cfg.beauty.browStyle);
    out += buf;
    sprintf_s(buf, sizeof(buf), "  \"brow_color\": %d,\n", cfg.beauty.browColor);
    out += buf;
    sprintf_s(buf, sizeof(buf), "  \"lipstick\": %.2f,\n", cfg.beauty.lipstick);
    out += buf;
    sprintf_s(buf, sizeof(buf), "  \"lipstick_color\": %d,\n", cfg.beauty.lipstickColor);
    out += buf;
    sprintf_s(buf, sizeof(buf), "  \"lip_finish\": %d,\n", cfg.beauty.lipFinish);
    out += buf;
    sprintf_s(buf, sizeof(buf), "  \"blusher\": %.2f,\n", cfg.beauty.blusher);
    out += buf;
    sprintf_s(buf, sizeof(buf), "  \"blusher_style\": %d,\n", cfg.beauty.blusherStyle);
    out += buf;
    sprintf_s(buf, sizeof(buf), "  \"contour\": %.2f,\n", cfg.beauty.contour);
    out += buf;
    sprintf_s(buf, sizeof(buf), "  \"eye_makeup\": %.2f,\n", cfg.beauty.eyeMakeup);
    out += buf;
    sprintf_s(buf, sizeof(buf), "  \"eye_style\": %d,\n", cfg.beauty.eyeStyle);
    out += buf;
    sprintf_s(buf, sizeof(buf), "  \"aegyo_sal\": %.2f,\n", cfg.beauty.aegyoSal);
    out += buf;
    sprintf_s(buf, sizeof(buf), "  \"contact_lens\": %.2f,\n", cfg.beauty.contactLens);
    out += buf;
    sprintf_s(buf, sizeof(buf), "  \"contact_shade\": %d,\n", cfg.beauty.contactShade);
    out += buf;
    sprintf_s(buf, sizeof(buf), "  \"bright_eye\": %.2f,\n", cfg.beauty.brightEye);
    out += buf;
    sprintf_s(buf, sizeof(buf), "  \"whiten_teeth\": %.2f,\n", cfg.beauty.whitenTeeth);
    out += buf;
    sprintf_s(buf, sizeof(buf), "  \"auto_color_align\": %s,\n",
              cfg.beauty.autoColorAlign ? "true" : "false");
    out += buf;
    sprintf_s(buf, sizeof(buf), "  \"shadow_lift\": %.2f,\n", cfg.beauty.shadowLift);
    out += buf;
    sprintf_s(buf, sizeof(buf), "  \"highlight_roll\": %.2f,\n", cfg.beauty.highlightRoll);
    out += buf;
    sprintf_s(buf, sizeof(buf), "  \"face_light\": %.2f,\n", cfg.beauty.faceLight);
    out += buf;
    sprintf_s(buf, sizeof(buf), "  \"soft_glow\": %.2f,\n", cfg.beauty.softGlow);
    out += buf;
    sprintf_s(buf, sizeof(buf), "  \"contrast\": %.2f,\n", cfg.beauty.contrast);
    out += buf;
    sprintf_s(buf, sizeof(buf), "  \"vibrance\": %.2f,\n", cfg.beauty.vibrance);
    out += buf;
    sprintf_s(buf, sizeof(buf), "  \"warmth\": %.2f,\n", cfg.beauty.warmth);
    out += buf;
    sprintf_s(buf, sizeof(buf), "  \"tint\": %.2f,\n", cfg.beauty.tint);
    out += buf;
    sprintf_s(buf, sizeof(buf), "  \"tone_style\": %d,\n", cfg.beauty.toneStyle);
    out += buf;
    sprintf_s(buf, sizeof(buf), "  \"tone_strength\": %.2f,\n", cfg.beauty.toneStrength);
    out += buf;
    sprintf_s(buf, sizeof(buf), "  \"lut_path\": \"%s\",\n", EscapeJson(cfg.beauty.lutPath).c_str());
    out += buf;
    sprintf_s(buf, sizeof(buf), "  \"lut_strength\": %.2f,\n", cfg.beauty.lutStrength);
    out += buf;
    sprintf_s(buf, sizeof(buf), "  \"zoom\": %.2f,\n", cfg.beauty.zoom);
    out += buf;
    sprintf_s(buf, sizeof(buf), "  \"pan_x\": %.2f,\n", cfg.beauty.panX);
    out += buf;
    sprintf_s(buf, sizeof(buf), "  \"pan_y\": %.2f,\n", cfg.beauty.panY);
    out += buf;
    sprintf_s(buf, sizeof(buf), "  \"flip_v\": %s,\n", cfg.beauty.flipV ? "true" : "false");
    out += buf;
    sprintf_s(buf, sizeof(buf), "  \"rotation\": %d,\n", cfg.beauty.rotation & 3);
    out += buf;
    sprintf_s(buf, sizeof(buf), "  \"crop_43\": %s,\n", cfg.beauty.crop43 ? "true" : "false");
    out += buf;
    sprintf_s(buf, sizeof(buf), "  \"crop_43_auto\": %s,\n",
              cfg.beauty.crop43AutoCenter ? "true" : "false");
    out += buf;
    sprintf_s(buf, sizeof(buf), "  \"crop_43_pan\": %.2f,\n", cfg.beauty.crop43Pan);
    out += buf;
    // Free crop + canvas placement (v5.5)
    sprintf_s(buf, sizeof(buf), "  \"crop_l\": %.4f,\n", cfg.beauty.cropL);
    out += buf;
    sprintf_s(buf, sizeof(buf), "  \"crop_r\": %.4f,\n", cfg.beauty.cropR);
    out += buf;
    sprintf_s(buf, sizeof(buf), "  \"crop_t\": %.4f,\n", cfg.beauty.cropT);
    out += buf;
    sprintf_s(buf, sizeof(buf), "  \"crop_b\": %.4f,\n", cfg.beauty.cropB);
    out += buf;
    sprintf_s(buf, sizeof(buf), "  \"canvas_scale\": %.4f,\n", cfg.beauty.canvasScale);
    out += buf;
    sprintf_s(buf, sizeof(buf), "  \"canvas_off_x\": %.4f,\n", cfg.beauty.canvasOffX);
    out += buf;
    sprintf_s(buf, sizeof(buf), "  \"canvas_off_y\": %.4f,\n", cfg.beauty.canvasOffY);
    out += buf;
    // Legacy 9:16 fields are still written so older builds can read the file.
    sprintf_s(buf, sizeof(buf), "  \"portrait_916\": %s,\n",
              cfg.beauty.portrait916 ? "true" : "false");
    out += buf;
    sprintf_s(buf, sizeof(buf), "  \"portrait_native\": %s,\n",
              cfg.beauty.portraitNative ? "true" : "false");
    out += buf;
    sprintf_s(buf, sizeof(buf), "  \"video_fx_style\": %d,\n", cfg.beauty.videoFxStyle);
    out += buf;
    sprintf_s(buf, sizeof(buf), "  \"video_fx_strength\": %.2f,\n", cfg.beauty.videoFxStrength);
    out += buf;
    sprintf_s(buf, sizeof(buf), "  \"anim_style\": %d,\n", cfg.beauty.animStyle);
    out += buf;
    sprintf_s(buf, sizeof(buf), "  \"anim_strength\": %.2f,\n", cfg.beauty.animStrength);
    out += buf;
    sprintf_s(buf, sizeof(buf), "  \"anim_speed\": %.2f,\n", cfg.beauty.animSpeed);
    out += buf;
    sprintf_s(buf, sizeof(buf), "  \"expr_smile\": %s,\n", cfg.beauty.exprSmile ? "true" : "false");
    out += buf;
    sprintf_s(buf, sizeof(buf), "  \"expr_mouth\": %s,\n", cfg.beauty.exprMouth ? "true" : "false");
    out += buf;
    sprintf_s(buf, sizeof(buf), "  \"expr_wink\": %s,\n", cfg.beauty.exprWink ? "true" : "false");
    out += buf;
    sprintf_s(buf, sizeof(buf), "  \"expr_brow\": %s,\n", cfg.beauty.exprBrow ? "true" : "false");
    out += buf;
    sprintf_s(buf, sizeof(buf), "  \"sticker_path\": \"%s\",\n",
              EscapeJson(cfg.beauty.stickerPath).c_str());
    out += buf;
    sprintf_s(buf, sizeof(buf), "  \"sticker_scale\": %.2f,\n", cfg.beauty.stickerScale);
    out += buf;
    sprintf_s(buf, sizeof(buf), "  \"sticker_offset_y\": %.2f,\n", cfg.beauty.stickerOffsetY);
    out += buf;
    sprintf_s(buf, sizeof(buf), "  \"sticker_legacy_placement\": %s,\n", cfg.beauty.stickerLegacyPlacement ? "true" : "false");
    out += buf;
    sprintf_s(buf, sizeof(buf), "  \"overlay_path\": \"%s\",\n",
              EscapeJson(cfg.beauty.overlayPath).c_str());
    out += buf;
    sprintf_s(buf, sizeof(buf), "  \"overlay_mode\": %d,\n", cfg.beauty.overlayMode);
    out += buf;
    sprintf_s(buf, sizeof(buf), "  \"overlay_blend\": %d,\n", cfg.beauty.overlayBlend);
    out += buf;
    sprintf_s(buf, sizeof(buf), "  \"overlay_opacity\": %.2f,\n", cfg.beauty.overlayOpacity);
    out += buf;
    sprintf_s(buf, sizeof(buf), "  \"overlay_scale\": %.3f,\n", cfg.beauty.overlayScale);
    out += buf;
    sprintf_s(buf, sizeof(buf), "  \"overlay_margin\": %.3f,\n", cfg.beauty.overlayMargin);
    out += buf;
    sprintf_s(buf, sizeof(buf), "  \"chroma_enabled\": %s,\n",
              cfg.beauty.chromaEnabled ? "true" : "false");
    out += buf;
    sprintf_s(buf, sizeof(buf), "  \"chroma_key_mode\": %d,\n", cfg.beauty.chromaKeyMode);
    out += buf;
    out += "  \"chroma_ai_model\": 1,\n";  // Older readers select HD too.
    sprintf_s(buf, sizeof(buf), "  \"chroma_key_r\": %.3f,\n", cfg.beauty.chromaKeyR);
    out += buf;
    sprintf_s(buf, sizeof(buf), "  \"chroma_key_g\": %.3f,\n", cfg.beauty.chromaKeyG);
    out += buf;
    sprintf_s(buf, sizeof(buf), "  \"chroma_key_b\": %.3f,\n", cfg.beauty.chromaKeyB);
    out += buf;
    sprintf_s(buf, sizeof(buf), "  \"chroma_similarity\": %.2f,\n", cfg.beauty.chromaSimilarity);
    out += buf;
    sprintf_s(buf, sizeof(buf), "  \"chroma_smoothness\": %.2f,\n", cfg.beauty.chromaSmoothness);
    out += buf;
    sprintf_s(buf, sizeof(buf), "  \"chroma_spill\": %.2f,\n", cfg.beauty.chromaSpill);
    out += buf;
    sprintf_s(buf, sizeof(buf), "  \"chroma_protect_person\": %s,\n", cfg.beauty.chromaProtectPerson ? "true" : "false");
    out += buf;
    sprintf_s(buf, sizeof(buf), "  \"chroma_key_similarity\": %.2f,\n", cfg.beauty.chromaKeySimilarity);
    out += buf;
    sprintf_s(buf, sizeof(buf), "  \"chroma_key_smoothness\": %.2f,\n", cfg.beauty.chromaKeySmoothness);
    out += buf;
    sprintf_s(buf, sizeof(buf), "  \"chroma_key_spill\": %.2f,\n", cfg.beauty.chromaKeySpill);
    out += buf;
    sprintf_s(buf, sizeof(buf), "  \"chroma_bg_blur\": %.2f,\n", cfg.beauty.chromaBgBlur);
    out += buf;
    sprintf_s(buf, sizeof(buf), "  \"chroma_bg_mode\": %d,\n", cfg.beauty.chromaBgMode);
    out += buf;
    sprintf_s(buf, sizeof(buf), "  \"chroma_solid_index\": %d,\n", cfg.beauty.chromaSolidIndex);
    out += buf;
    sprintf_s(buf, sizeof(buf), "  \"chroma_bg_path\": \"%s\",\n",
              EscapeJson(cfg.beauty.chromaBgPath).c_str());
    out += buf;
    sprintf_s(buf, sizeof(buf), "  \"mirror\": %s,\n", cfg.beauty.mirror ? "true" : "false");
    out += buf;
    sprintf_s(buf, sizeof(buf), "  \"preset\": \"%s\",\n", EscapeJson(cfg.preset).c_str());
    out += buf;
    if (cfg.fluentMode) out += "  \"fluent_mode\": true,\n";
    if (cfg.aiMatteQuality > 0) {
        sprintf_s(buf, sizeof(buf), "  \"ai_matte_quality\": %d,\n",
                  std::clamp(cfg.aiMatteQuality, 0, 3));
        out += buf;
    }
    sprintf_s(buf, sizeof(buf), "  \"output_portrait\": %s,\n", cfg.portraitOutput ? "true" : "false");
    out += buf;
    sprintf_s(buf, sizeof(buf), "  \"push\": %s,\n", cfg.push ? "true" : "false");
    out += buf;
    sprintf_s(buf, sizeof(buf), "  \"minimized\": %s", cfg.minimized ? "true" : "false");
    out += buf;

    // Persist non-zero v5.0 sculpt fields cleanly (keeps config.json compact & readable)
    struct SculptOut {
        const char* key;
        float val;
    };
    const FaceWarpParams& sc = cfg.beauty.sculpt;
    const SculptOut kSculptOut[] = {
        {"sc_head_shrink", sc.headShrink},     {"sc_crown_h", sc.crownHeight},
        {"sc_crown_w", sc.crownWidth},         {"sc_crown_wl", sc.crownWidthL},
        {"sc_crown_wr", sc.crownWidthR},       {"sc_mid_face", sc.midFace},
        {"sc_philtrum", sc.philtrum},          {"sc_lower_face", sc.lowerFace},
        {"sc_small_face", sc.smallFace},        {"sc_carve_face", sc.carveFace},
        {"sc_v_face", sc.vFace},               {"sc_narrow_face", sc.narrowFace},
        {"sc_cheekbone", sc.cheekbone},        {"sc_cheekbone_l", sc.cheekboneL},
        {"sc_cheekbone_r", sc.cheekboneR},     {"sc_jawbone", sc.jawbone},
        {"sc_jawbone_l", sc.jawboneL},         {"sc_jawbone_r", sc.jawboneR},
        {"sc_big_eye_l", sc.bigEyeL},          {"sc_big_eye_r", sc.bigEyeR},
        {"sc_eye_h", sc.eyeHeight},            {"sc_eye_w", sc.eyeWidth},
        {"sc_eye_dist", sc.eyeDist},           {"sc_eye_posy", sc.eyePosY},
        {"sc_inner_c", sc.innerCorner},        {"sc_inner_cl", sc.innerCornerL},
        {"sc_inner_cr", sc.innerCornerR},      {"sc_outer_c", sc.outerCorner},
        {"sc_outer_cl", sc.outerCornerL},      {"sc_outer_cr", sc.outerCornerR},
        {"sc_eye_tilt", sc.eyeTilt},           {"sc_lower_lid", sc.lowerLid},
        {"sc_lower_lidl", sc.lowerLidL},       {"sc_lower_lidr", sc.lowerLidR},
        {"sc_nose_wing", sc.noseWing},         {"sc_nose_wingl", sc.noseWingL},
        {"sc_nose_wingr", sc.noseWingR},       {"sc_nose_bridge", sc.noseBridge},
        {"sc_nose_tip", sc.noseTip},           {"sc_nose_shiftx", sc.noseShiftX},
        {"sc_nose_posy", sc.nosePosY},         {"sc_mouth_size", sc.mouthSize},
        {"sc_lip_plump", sc.lipPlump},         {"sc_lip_upper", sc.lipPlumpUpper},
        {"sc_lip_lower", sc.lipPlumpLower},    {"sc_mouth_tilt", sc.mouthTilt},
        {"sc_mouth_shiftx", sc.mouthShiftX},   {"sc_mouth_posy", sc.mouthPosY},
        {"sc_brow_thick", sc.browThick},       {"sc_brow_len", sc.browLength},
        {"sc_brow_lenl", sc.browLengthL},      {"sc_brow_lenr", sc.browLengthR},
        {"sc_brow_dist", sc.browDist},         {"sc_brow_tilt", sc.browTilt},
        {"sc_brow_posy", sc.browPosY},         {"sc_brow_arch", sc.browArch},
        {"sc_brow_archl", sc.browArchL},       {"sc_brow_archr", sc.browArchR},
    };
    for (const auto& sf : kSculptOut) {
        if (std::fabs(sf.val) > 0.0005f) {
            sprintf_s(buf, sizeof(buf), ",\n  \"%s\": %.3f", sf.key, sf.val);
            out += buf;
        }
    }
    if (sc.glassesProtect) {
        out += ",\n  \"sc_glasses_protect\": true";
    }

    for (const auto& kv : cfg.cameraHw) {
        sprintf_s(buf, sizeof(buf), ",\n  \"hw.%s\": \"%ld,%c\"", EscapeJson(kv.first).c_str(),
                  kv.second.value, kv.second.autoMode ? 'a' : 'm');
        out += buf;
    }

    // Hotkey bindings
    out += ",\n";
    WriteHk(out, buf, sizeof(buf), "toggle_hide", cfg.hotkeys.toggleHide);
    WriteHk(out, buf, sizeof(buf), "split",       cfg.hotkeys.split);
    WriteHk(out, buf, sizeof(buf), "mirror",      cfg.hotkeys.mirror);
    WriteHk(out, buf, sizeof(buf), "grid",        cfg.hotkeys.grid);
    WriteHk(out, buf, sizeof(buf), "snapshot",    cfg.hotkeys.snapshot);
    WriteHk(out, buf, sizeof(buf), "crop",        cfg.hotkeys.crop);
    // Last key: no trailing comma.
    {
        const std::string fmt = FormatHotkey(cfg.hotkeys.save);
        snprintf(buf, sizeof(buf), "  \"hk.save\": \"%s\"", fmt.c_str());
        out += buf;
    }

    out += "\n}\n";

    const std::wstring wpath = PathToWide(path);
    const std::wstring wtmp = wpath + L".tmp";
    FILE* f = nullptr;
    if (_wfopen_s(&f, wtmp.c_str(), L"wb") != 0 || !f) {
        error = "cannot open " + path + ".tmp";
        return false;
    }
    const size_t len = out.size();
    const bool wrote = (fwrite(out.data(), 1, len, f) == len);
    fclose(f);
    if (!wrote) {
        error = "write failed: " + path + ".tmp";
        return false;
    }
    if (!MoveFileExW(wtmp.c_str(), wpath.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        error = "cannot replace " + path + " (error " + std::to_string(GetLastError()) + ")";
        return false;
    }
    return true;
}
