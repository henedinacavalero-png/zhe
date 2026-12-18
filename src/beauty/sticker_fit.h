#pragma once

#include <string>
#include <string_view>

// Pixel coordinates in the original artwork, NOT the alpha-trimmed texture.
// The midpoint of the two horizontal contacts is the pivot. span scales their
// separation relative to the named feature; lift is in forehead-to-chin units.
namespace sticker_fit {
// Five UI groups; the overhead and eye groups each have two fitting rules.
enum class Anchor { Band, Brim, Float, Clip, Lenses, Corners, Cheeks };
struct Fit {
    const char* file;
    Anchor anchor;
    int imageHeight;  // All twelve originals are 512 px wide.
    float left, right, y;
    float span, lift;
};

inline constexpr Fit kFits[] = {
    // Ends of the arch, not the tips of the ears or antlers.
    {"软萌猫耳发箍.png", Anchor::Band,   256, 102, 410, 217, 0.95f, -0.030f},
    {"奶油兔耳发箍.png", Anchor::Band,   256, 122, 390, 236, 0.95f, -0.030f},
    {"圣诞麋鹿角.png",   Anchor::Band,   256, 116, 396, 226, 0.95f, -0.030f},
    {"元气星光头饰.png", Anchor::Float,  220,  86, 426, 165, 1.05f,  0.21f},
    // Cap brim (exclude tassel), crown base, then the halo's horizontal axis.
    {"学霸博士帽.png",   Anchor::Brim,   256, 157, 356, 191, 0.84f,  0.075f},
    {"金色小皇冠.png",   Anchor::Brim,   256,  94, 419, 211, 0.67f,  0.155f},
    {"天使光环.png",     Anchor::Float,  200,  47, 466, 101, 1.04f,  0.405f},
    // Two outer blossoms / bow wings, pivoting at the clip or knot.
    {"樱花发卡.png",     Anchor::Clip,   256, 158, 354, 150, 0.33f,  0.095f},
    {"粉色蝴蝶结.png",   Anchor::Clip,   256, 115, 397, 128, 0.47f,  0.105f},
    // Lens centres, main yellow stars and large heart centres respectively.
    {"潮流黑框墨镜.png", Anchor::Lenses, 210, 143, 369, 110, 1.00f,  0.0f},
    {"星星眼角贴.png",   Anchor::Corners,192,  94, 418,  91, 1.15f, -0.035f},
    {"爱心腮红贴.png",   Anchor::Cheeks, 192, 120, 392,  98, 1.00f,  0.0f},
};

inline std::string_view Filename(std::string_view path) {
    return path.substr(path.find_last_of("/\\") + 1);
}
// Preserve the old custom placement hints, but never classify a user image
// as factory artwork because a keyword occurred in a parent directory.
inline Anchor LegacyAnchor(std::string_view path) {
    const auto name = Filename(path);
    auto has = [&](std::string_view s) { return name.find(s) != std::string_view::npos; };
    if (has("墨镜") || has("眼镜") || has("眼角") || has("glasses") || has("sunglass"))
        return Anchor::Lenses;
    if (has("腮红") || has("脸颊") || has("cheek")) return Anchor::Cheeks;
    return Anchor::Band;
}
inline const Fit* Lookup(std::string_view path) {
    const auto name = Filename(path);
    for (const Fit& f : kFits) if (name == f.file) return &f;
    return nullptr;
}
}  // namespace sticker_fit

inline bool IsBuiltinSticker(const std::string& fullPath) {
    return sticker_fit::Lookup(fullPath) != nullptr;
}

inline const char* StickerFitHintZh(const std::string& fullPath) {
    using sticker_fit::Anchor;
    if (const auto* f = sticker_fit::Lookup(fullPath)) {
        switch (f->anchor) {
            case Anchor::Band: return "发箍贴合头围";
            case Anchor::Brim: return "帽冠贴合头顶";
            case Anchor::Float: return "头顶悬浮";
            case Anchor::Clip: return "侧发自动贴合";
            case Anchor::Lenses: return "镜片对准双眼";
            case Anchor::Corners: return "外眼角自动贴合";
            case Anchor::Cheeks: return "脸颊自动贴合";
        }
    }
    switch (sticker_fit::LegacyAnchor(fullPath)) {
        case Anchor::Lenses: return "自定义贴纸 · 眼部";
        case Anchor::Cheeks: return "自定义贴纸 · 脸颊";
        default: return "自定义贴纸 · 头顶";
    }
}
