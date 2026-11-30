// ------------------------------------------------------------------
// capture_config.cc - enum <-> string helpers for the capture config.
//
// Kept separate from mf_capture.cc so config.cc (which has no Media
// Foundation dependency) can parse/serialise the same keys.
// ------------------------------------------------------------------
#include "capture/icapture_source.h"

const char* CaptureFormatKey(CaptureFormat f) {
    switch (f) {
        case CaptureFormat::Mjpeg: return "mjpg";
        case CaptureFormat::Nv12: return "nv12";
        case CaptureFormat::Yuy2: return "yuy2";
        case CaptureFormat::Rgb32: return "rgb32";
        default: return "auto";
    }
}

const char* CaptureFormatLabel(CaptureFormat f) {
    switch (f) {
        case CaptureFormat::Mjpeg: return "MJPEG";
        case CaptureFormat::Nv12: return "NV12";
        case CaptureFormat::Yuy2: return "YUY2";
        case CaptureFormat::Rgb32: return "RGB32";
        default: return "自动（优先 MJPEG）";
    }
}

CaptureFormat CaptureFormatFromKey(const std::string& key) {
    if (key == "mjpg" || key == "mjpeg") return CaptureFormat::Mjpeg;
    if (key == "nv12") return CaptureFormat::Nv12;
    if (key == "yuy2") return CaptureFormat::Yuy2;
    if (key == "rgb32") return CaptureFormat::Rgb32;
    return CaptureFormat::Auto;
}

const char* ColorSpaceKey(ColorSpace c) {
    switch (c) {
        case ColorSpace::BT601: return "601";
        case ColorSpace::BT709: return "709";
        default: return "auto";
    }
}

const char* ColorSpaceLabel(ColorSpace c) {
    switch (c) {
        case ColorSpace::BT601: return "BT.601";
        case ColorSpace::BT709: return "BT.709";
        default: return "自动";
    }
}

ColorSpace ColorSpaceFromKey(const std::string& key) {
    if (key == "601" || key == "bt601") return ColorSpace::BT601;
    if (key == "709" || key == "bt709") return ColorSpace::BT709;
    return ColorSpace::Auto;
}

const char* ColorRangeKey(ColorRange r) {
    switch (r) {
        case ColorRange::Limited: return "limited";
        case ColorRange::Full: return "full";
        default: return "default";
    }
}

const char* ColorRangeLabel(ColorRange r) {
    switch (r) {
        case ColorRange::Limited: return "局部 (16-235)";
        case ColorRange::Full: return "全范围 (0-255)";
        default: return "默认";
    }
}

ColorRange ColorRangeFromKey(const std::string& key) {
    if (key == "limited") return ColorRange::Limited;
    if (key == "full") return ColorRange::Full;
    return ColorRange::Default;
}

CaptureConfig RecommendCaptureConfig(const std::vector<NativeFormat>& formats) {
    CaptureConfig best;
    best.width = 0;
    best.height = 0;
    best.fps = 0;

    auto bestFormat = [](const NativeFormat& n) {
        if (n.formats.empty()) return CaptureFormat::Auto;
        return n.formats.front();  // MJPEG -> NV12 -> YUY2 -> RGB32
    };

    auto consider = [&](const NativeFormat& n, int fps) {
        const long long area = (long long)n.width * n.height;
        const long long bestArea = (long long)best.width * best.height;
        if (area > bestArea || (area == bestArea && fps > best.fps)) {
            best.width = n.width;
            best.height = n.height;
            best.fps = fps;
            best.format = bestFormat(n);
        }
    };

    for (const NativeFormat& n : formats) {
        if (n.width == 1920 && n.height == 1080) {
            for (int f : n.fps) {
                if (f >= 30) {
                    best.width = 1920;
                    best.height = 1080;
                    best.fps = 30;
                    best.format = bestFormat(n);
                    return best;
                }
            }
        }
    }
    for (const NativeFormat& n : formats) {
        for (int f : n.fps) {
            if (f >= 30) {
                consider(n, 30);
                break;
            }
        }
    }
    if (best.width > 0) return best;
    for (const NativeFormat& n : formats) {
        if (!n.fps.empty()) consider(n, n.fps.back());
    }
    return best;
}