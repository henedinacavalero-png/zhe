// ------------------------------------------------------------------
// animated_fx_filter.cc
// ------------------------------------------------------------------
#include "beauty/animated_fx_filter.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <wincodec.h>
#include <wrl/client.h>

#include <gpupixel/gpupixel.h>

#include "core/gpupixel_context.h"
#include "core/gpupixel_program.h"
#include "log.h"

#include <algorithm>
#include <cmath>
#include <cstring>

using Microsoft::WRL::ComPtr;

const char* AnimStyleNameZh(int index) {
    static const char* const kNames[kAnimStyleCount] = {
        "关闭动画",
        "星光闪烁",
        "樱花飘落",
        "浪漫爱心",
        "冬日飘雪",
        "梦幻气泡",
        "舞台追光",
    };
    if (index < 0 || index >= kAnimStyleCount) return kNames[0];
    return kNames[index];
}

const char* VideoFxNameZh(int index) {
    static const char* const kNames[kVideoFxCount] = {
        "关闭特效",   "二次元漫画", "油画名画",   "复古 CCD",
        "VHS 录像带", "赛博故障",   "仙女闪光",   "复古胶片漏光",
        "四格分身",   "三分屏大片", "九宫格分身", "万花筒镜像",
        "高级黑白电影",
    };
    if (index < 0 || index >= kVideoFxCount) return kNames[0];
    return kNames[index];
}

const char* VideoFxThumbFile(int index) {
    static const char* const kFiles[kVideoFxCount] = {
        "",
        "01_comic.png",
        "02_oil.png",
        "03_ccd.png",
        "04_vhs.png",
        "05_glitch.png",
        "06_sparkle.png",
        "07_filmleak.png",
        "08_quad.png",
        "09_triple.png",
        "10_grid9.png",
        "11_mirror.png",
        "12_bwcinema.png",
    };
    if (index < 0 || index >= kVideoFxCount) return "";
    return kFiles[index];
}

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

bool HasImageExt(const std::wstring& name) {
    const size_t dot = name.rfind(L'.');
    if (dot == std::wstring::npos) return false;
    std::wstring ext = name.substr(dot);
    for (wchar_t& c : ext) c = (wchar_t)towlower(c);
    return ext == L".png" || ext == L".jpg" || ext == L".jpeg" || ext == L".bmp";
}

bool DecodeStickerWicRgba(const std::string& utf8Path, std::vector<uint8_t>& outRgba, int& outW,
                          int& outH) {
    const std::wstring wpath = Utf8ToWide(utf8Path);
    if (wpath.empty()) return false;

    const HRESULT hrCo = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    const bool didInit = SUCCEEDED(hrCo);
    bool ok = false;
    {
        ComPtr<IWICImagingFactory> factory;
        HRESULT hr = CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                                      IID_PPV_ARGS(&factory));
        ComPtr<IWICBitmapDecoder> decoder;
        if (SUCCEEDED(hr)) {
            hr = factory->CreateDecoderFromFilename(wpath.c_str(), nullptr, GENERIC_READ,
                                                    WICDecodeMetadataCacheOnLoad, &decoder);
        }
        ComPtr<IWICBitmapFrameDecode> frame;
        if (SUCCEEDED(hr)) hr = decoder->GetFrame(0, &frame);
        UINT w = 0, h = 0;
        if (SUCCEEDED(hr)) hr = frame->GetSize(&w, &h);
        if (SUCCEEDED(hr) && w > 0 && h > 0 && w <= 2048 && h <= 2048) {
            ComPtr<IWICFormatConverter> conv;
            hr = factory->CreateFormatConverter(&conv);
            if (SUCCEEDED(hr)) {
                hr = conv->Initialize(frame.Get(), GUID_WICPixelFormat32bppRGBA,
                                      WICBitmapDitherTypeNone, nullptr, 0.0,
                                      WICBitmapPaletteTypeCustom);
            }
            if (SUCCEEDED(hr)) {
                const UINT stride = w * 4;
                outRgba.resize((size_t)stride * h);
                hr = conv->CopyPixels(nullptr, stride, (UINT)outRgba.size(), outRgba.data());
                if (SUCCEEDED(hr)) {
                    outW = (int)w;
                    outH = (int)h;
                    ok = true;
                }
            }
        }
    }
    if (didInit) CoUninitialize();
    return ok;
}

// Trim once on load. Keep custom artwork intact: its margins can be part of
// the design (e.g. a single flower deliberately offset to one side).
bool PrepareSticker(std::vector<uint8_t>& rgba, int& w, int& h, bool trim, int& x0, int& y0) {
    int left = w, top = h, right = -1, bottom = -1;
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            const int alpha = rgba[(size_t(y) * w + x) * 4 + 3];
            if (!trim && alpha != 0) return true;
            if (alpha <= 8) continue;
            left = std::min(left, x);
            top = std::min(top, y);
            right = std::max(right, x);
            bottom = std::max(bottom, y);
        }
    }
    if (right < left) return false;
    x0 = std::max(0, left - 2);
    y0 = std::max(0, top - 2);
    const int tw = std::min(w, right + 3) - x0, th = std::min(h, bottom + 3) - y0;
    for (int y = 0; y < th; ++y) {
        std::memmove(rgba.data() + size_t(y) * tw * 4,
                     rgba.data() + (size_t(y + y0) * w + x0) * 4, size_t(tw) * 4);
    }
    w = tw;
    h = th;
    rgba.resize(size_t(w) * h * 4);
    return true;
}

struct Point {
    float x, y;
    Point operator+(Point b) const { return {x + b.x, y + b.y}; }
    Point operator-(Point b) const { return {x - b.x, y - b.y}; }
    Point operator*(float k) const { return {x * k, y * k}; }
    float Length() const { return std::hypot(x, y); }
    float Dot(Point b) const { return x * b.x + y * b.y; }
};

const char* kPassthroughFrag = R"(
    varying vec2 textureCoordinate;
    uniform sampler2D inputImageTexture;
    void main() {
        gl_FragColor = texture2D(inputImageTexture, textureCoordinate);
    }
)";

// 2-input GLSL 1.20 shader (NEVER write `precision` or `active`!).
// Slot 0 = live frame, Slot 1 = face-anchored PNG sticker.
const char* kAnimatedFxFragmentShader = R"(
    varying vec2 textureCoordinate;
    varying vec2 textureCoordinate1;
    uniform sampler2D inputImageTexture;
    uniform sampler2D inputImageTexture1;

    uniform float fxOn;
    uniform float aspect;
    uniform float timeSec;
    uniform vec2 texelSize;

    // Douyin-style creative camera effects (0..12)
    uniform float videoFxStyle;
    uniform float videoFxStrength;

    // Full-screen ambient animation
    uniform float animStyle;    // 0..6
    uniform float animStrength; // 0..1
    uniform float animSpeed;    // 0.35..2.2

    // Micro-expression triggered bursts (0..1)
    uniform float smileBurst;
    uniform float mouthBurst;
    uniform float winkBurst;
    uniform float browBurst;
    uniform float faceAnchorX;
    uniform float faceAnchorY;
    uniform float winkPosX;
    uniform float winkPosY;
    uniform float faceSize;     // inter-ocular distance in aspect-normalized space
    uniform float faceAngle;    // head roll angle (radians)

    // Face-anchored transparent PNG sticker
    uniform float stickerOn;
    uniform float stickerCx;
    uniform float stickerCy;
    uniform float stickerHx;
    uniform float stickerHy;
    uniform float stickerAngle;

    float hash11(float p) {
        p = fract(p * 0.1031);
        p *= p + 33.33;
        p *= p + p;
        return fract(p);
    }

    // 4-point crisp star sparkle mask
    float star4(vec2 d, float r) {
        vec2 a = abs(d) / max(r, 0.0005);
        float cross1 = exp(-a.x * 5.2 - a.y * 1.1) + exp(-a.y * 5.2 - a.x * 1.1);
        float core = exp(-dot(a, a) * 3.8);
        return clamp(core * 0.9 + cross1 * 0.55, 0.0, 1.0);
    }

    // Smooth heart SDF (returns positive inside, 0 outside)
    float heartMask(vec2 d, float r) {
        vec2 p = vec2(d.x, -d.y) / max(r, 0.001);
        p.y += 0.25;
        p.x = abs(p.x);
        float q = p.x * p.x + pow(p.y - sqrt(max(p.x, 0.0)) * 0.65, 2.0);
        return smoothstep(0.68, 0.38, q);
    }

    void main() {
        vec4 base = texture2D(inputImageTexture, textureCoordinate);
        if (fxOn < 0.5) {
            gl_FragColor = base;
            return;
        }

        vec3 rgb = base.rgb;
        vec2 uv = textureCoordinate;
        vec2 ap = vec2(uv.x * aspect, uv.y);
        float t = timeSec * animSpeed;

        // ---- 0. Douyin-style Real-Time GPU Creative Camera Effects (1..12) ----
        if (videoFxStyle > 0.5 && videoFxStrength > 0.005) {
            int vf = int(videoFxStyle + 0.5);
            vec3 fxRgb = rgb;
            vec2 px = max(texelSize, vec2(1.0 / 1920.0, 1.0 / 1080.0));

            if (vf == 1) {
                // 1 二次元漫画: Sobel ink contours + cel-shaded color bands + vibrant anime pop
                vec3 cTL = texture2D(inputImageTexture, uv + vec2(-px.x, -px.y) * 1.4).rgb;
                vec3 cTR = texture2D(inputImageTexture, uv + vec2( px.x, -px.y) * 1.4).rgb;
                vec3 cBL = texture2D(inputImageTexture, uv + vec2(-px.x,  px.y) * 1.4).rgb;
                vec3 cBR = texture2D(inputImageTexture, uv + vec2( px.x,  px.y) * 1.4).rgb;
                vec3 gx = (cTR + cBR) - (cTL + cBL);
                vec3 gy = (cBL + cBR) - (cTL + cTR);
                float edge = length(gx) + length(gy);
                float ink = 1.0 - smoothstep(0.18, 0.42, edge) * 0.82;
                vec3 sm = (rgb * 2.0 + cTL + cTR + cBL + cBR) / 6.0;
                // Soft cel quantization (6 tonal steps)
                vec3 cel = floor(sm * 6.0 + 0.35) / 6.0;
                cel = mix(sm, cel, 0.65);
                float cl = dot(cel, vec3(0.299, 0.587, 0.114));
                cel = clamp(mix(vec3(cl), cel, 1.38) + vec3(0.03), 0.0, 1.0);
                fxRgb = cel * ink;
            } else if (vf == 2) {
                // 2 油画名画: 9-tap painterly cluster + subtle linen canvas weave + warm pigment pop
                vec3 acc = rgb;
                vec3 best = rgb;
                float bestDiff = 9.0;
                for (int dy = -1; dy <= 1; ++dy) {
                    for (int dx = -1; dx <= 1; ++dx) {
                        vec3 s = texture2D(inputImageTexture, uv + vec2(float(dx), float(dy)) * px * 3.2).rgb;
                        acc += s;
                        float d = abs(dot(s - rgb, vec3(0.299, 0.587, 0.114)));
                        if (d < bestDiff && (dx != 0 || dy != 0)) {
                            bestDiff = d;
                            best = s;
                        }
                    }
                }
                vec3 painted = mix(acc / 10.0, best, 0.45);
                painted = floor(painted * 10.0 + 0.5) / 10.0;
                painted = mix(acc / 10.0, painted, 0.45);
                float weave = (sin(uv.x * 420.0) * sin(uv.y * 240.0)) * 0.018;
                float pl = dot(painted, vec3(0.299, 0.587, 0.114));
                painted = mix(vec3(pl), painted, 1.24);
                painted = clamp((painted - vec3(0.5)) * 1.14 + vec3(0.52, 0.505, 0.48) + vec3(weave), 0.0, 1.0);
                fxRgb = painted;
            } else if (vf == 3) {
                // 3 复古 CCD: Y2K flash pop, cool-mint cast, subtle CA, crisp digital grain + retro vignette
                float ca = 0.0022 * videoFxStrength;
                float rC = texture2D(inputImageTexture, uv + vec2(ca, 0.0)).r;
                float gC = rgb.g;
                float bC = texture2D(inputImageTexture, uv - vec2(ca, 0.0)).b;
                vec3 ccd = vec3(rC, gC, bC);
                vec2 dv = (uv - vec2(0.5)) * vec2(1.1, 1.0);
                float flash = clamp(1.12 - dot(dv, dv) * 0.62, 0.68, 1.12);
                ccd = ccd * flash;
                ccd = ccd * vec3(0.95, 1.03, 0.99) + vec3(0.015, 0.025, 0.018);
                float gr = (hash11(dot(floor(uv * vec2(480.0, 270.0)), vec2(12.9898, 78.233)) + floor(timeSec * 12.0)) - 0.5) * 0.065;
                // Classic glowing orange retro CCD date indicator glow in bottom-right corner
                vec2 dp = uv - vec2(0.86, 0.91);
                float dotBlink = 0.65 + 0.35 * sin(timeSec * 3.0);
                float dateBar = smoothstep(0.075, 0.065, abs(dp.x)) * smoothstep(0.016, 0.010, abs(dp.y));
                float seg = step(0.30, fract(dp.x * 75.0)) * step(0.25, fract(dp.y * 90.0));
                ccd = clamp(ccd + vec3(gr), 0.0, 1.0);
                ccd = mix(ccd, vec3(1.0, 0.58, 0.14), dateBar * seg * 0.72 * dotBlink);
                fxRgb = ccd;
            } else if (vf == 4) {
                // 4 VHS 录像带: analog scanlines + RGB chroma bleed + periodic tracking wobble
                float wobble = sin(uv.y * 18.0 + timeSec * 4.5) * 0.0018 * smoothstep(0.7, 1.0, sin(timeSec * 1.3 + uv.y * 5.0));
                vec2 vuv = clamp(uv + vec2(wobble, 0.0), vec2(0.0), vec2(1.0));
                float split = 0.0045 * videoFxStrength;
                float rV = texture2D(inputImageTexture, clamp(vuv + vec2(split, 0.0), vec2(0.0), vec2(1.0))).r;
                float gV = texture2D(inputImageTexture, vuv).g;
                float bV = texture2D(inputImageTexture, clamp(vuv - vec2(split, 0.0), vec2(0.0), vec2(1.0))).b;
                vec3 vhs = vec3(rV, gV, bV);
                float scan = 0.88 + 0.12 * sin(uv.y * 720.0);
                float gr = (hash11(dot(floor(uv * vec2(320.0, 200.0)), vec2(27.1, 91.7)) + floor(timeSec * 15.0)) - 0.5) * 0.09;
                vhs = vhs * scan * vec3(0.98, 0.95, 1.04) + vec3(0.03, 0.02, 0.04) + vec3(gr);
                fxRgb = clamp(vhs, 0.0, 1.0);
            } else if (vf == 5) {
                // 5 赛博故障 Glitch: rhythmic horizontal slice offsets + cyan/magenta RGB split
                float beat = pow(max(0.0, sin(timeSec * 4.2)), 4.0);
                float band = floor(uv.y * 22.0);
                float bh = hash11(band * 13.7 + floor(timeSec * 8.0));
                float sliceOff = (bh > 0.78) ? ((bh - 0.89) * 0.14 * (0.45 + 0.85 * beat)) : 0.0;
                vec2 guv = clamp(uv + vec2(sliceOff, 0.0), vec2(0.0), vec2(1.0));
                float sp = (0.006 + 0.010 * beat) * videoFxStrength;
                float rG = texture2D(inputImageTexture, clamp(guv + vec2(sp, 0.0), vec2(0.0), vec2(1.0))).r;
                float gG = texture2D(inputImageTexture, guv).g;
                float bG = texture2D(inputImageTexture, clamp(guv - vec2(sp, 0.0), vec2(0.0), vec2(1.0))).b;
                vec3 cy = vec3(rG, gG, bG);
                cy = cy * vec3(1.04, 0.92, 1.12) + vec3(0.02, 0.0, 0.04);
                if (bh > 0.90) cy = mix(cy, vec3(0.08, 0.95, 1.0), 0.28);
                else if (bh > 0.84) cy = mix(cy, vec3(1.0, 0.18, 0.68), 0.24);
                fxRgb = clamp(cy, 0.0, 1.0);
            } else if (vf == 6) {
                // 6 仙女闪光星芒: dreamy highlight bloom + twinkling 4-point sparkles on highlights
                vec3 b1 = texture2D(inputImageTexture, uv + vec2( px.x,  px.y) * 4.5).rgb;
                vec3 b2 = texture2D(inputImageTexture, uv + vec2(-px.x,  px.y) * 4.5).rgb;
                vec3 b3 = texture2D(inputImageTexture, uv + vec2( px.x, -px.y) * 4.5).rgb;
                vec3 b4 = texture2D(inputImageTexture, uv + vec2(-px.x, -px.y) * 4.5).rgb;
                vec3 glow = 0.25 * (b1 + b2 + b3 + b4);
                vec3 dream = 1.0 - (1.0 - rgb) * (1.0 - glow * 0.42);
                dream = mix(dream, dream * vec3(1.03, 0.99, 1.04) + vec3(0.025, 0.015, 0.025), 0.55);
                // 12 soft twinkling diamond stars on frame
                vec3 stAdd = vec3(0.0);
                for (int i = 0; i < 12; ++i) {
                    float fi = float(i) + 1.0;
                    float sx = (0.08 + 0.84 * hash11(fi * 19.3)) * aspect;
                    float sy = 0.08 + 0.84 * hash11(fi * 37.1);
                    float pulse = pow(max(0.0, 0.5 + 0.5 * sin(timeSec * (2.2 + hash11(fi * 6.3)) + fi * 2.1)), 3.0);
                    float sm = star4(ap - vec2(sx, sy), 0.022 + 0.016 * hash11(fi * 8.9)) * pulse;
                    stAdd += vec3(1.0, 0.96, 0.86) * sm * 0.88;
                }
                fxRgb = clamp(dream + stAdd, 0.0, 1.0);
            } else if (vf == 7) {
                // 7 复古胶片漏光: warm Kodak amber/rose animated edge light-leak + film grain + vignette
                float l1 = exp(-pow(uv.x - (0.06 + 0.05 * sin(timeSec * 0.7)), 2.0) * 14.0) *
                           exp(-pow(uv.y - (0.42 + 0.14 * cos(timeSec * 0.5)), 2.0) * 2.4);
                float l2 = exp(-pow(uv.x - (0.94 + 0.04 * cos(timeSec * 0.6)), 2.0) * 18.0) *
                           exp(-pow(uv.y - (0.28 + 0.16 * sin(timeSec * 0.45)), 2.0) * 3.0);
                vec3 film = rgb * vec3(1.05, 0.99, 0.88) + vec3(0.025, 0.015, 0.005);
                film = 1.0 - (1.0 - film) * (1.0 - vec3(1.0, 0.46, 0.16) * l1 * 0.62);
                film = 1.0 - (1.0 - film) * (1.0 - vec3(1.0, 0.28, 0.42) * l2 * 0.46);
                vec2 dv = (uv - vec2(0.5)) * vec2(1.05, 0.95);
                film *= clamp(1.04 - dot(dv, dv) * 0.45, 0.65, 1.02);
                float gr = (hash11(dot(floor(uv * vec2(520.0, 300.0)), vec2(17.1, 63.7)) + floor(timeSec * 12.0)) - 0.5) * 0.045;
                fxRgb = clamp(film + vec3(gr), 0.0, 1.0);
            } else if (vf == 8) {
                // 8 四格分身 (2x2 live quad clone with crisp white borders)
                vec2 q = fract(uv * 2.0);
                vec2 cell = floor(uv * 2.0);
                if (mod(cell.x + cell.y, 2.0) > 0.5) q.x = 1.0 - q.x;
                fxRgb = texture2D(inputImageTexture, q).rgb;
                float bdr = step(abs(uv.x - 0.5), px.x * 2.0) + step(abs(uv.y - 0.5), px.y * 2.0);
                if (bdr > 0.5) fxRgb = vec3(1.0);
            } else if (vf == 9) {
                // 9 三分屏大片 (3 horizontal cinema bands)
                float row = floor(uv.y * 3.0);
                float ty = 0.22 + fract(uv.y * 3.0) * 0.56;
                fxRgb = texture2D(inputImageTexture, vec2(uv.x, ty)).rgb;
                if (row < 0.5) fxRgb *= vec3(0.95, 0.99, 1.04);
                else if (row > 1.5) fxRgb *= vec3(1.04, 0.98, 0.94);
                float lineY = min(abs(uv.y - 0.333333), abs(uv.y - 0.666667));
                if (lineY < px.y * 2.0) fxRgb = vec3(1.0);
            } else if (vf == 10) {
                // 10 九宫格分身 (3x3 live clone grid)
                vec2 g = fract(uv * 3.0);
                fxRgb = texture2D(inputImageTexture, g).rgb;
                float lx = min(abs(uv.x - 0.333333), abs(uv.x - 0.666667));
                float ly = min(abs(uv.y - 0.333333), abs(uv.y - 0.666667));
                if (lx < px.x * 2.0 || ly < px.y * 2.0) fxRgb = vec3(1.0);
            } else if (vf == 11) {
                // 11 万花筒镜像 (horizontal symmetry mirror)
                vec2 muv = vec2(uv.x < 0.5 ? uv.x : (1.0 - uv.x), uv.y);
                fxRgb = texture2D(inputImageTexture, muv).rgb;
                float seam = exp(-abs(uv.x - 0.5) * 140.0) * 0.16;
                fxRgb = clamp(fxRgb + vec3(seam), 0.0, 1.0);
            } else if (vf == 12) {
                // 12 高级黑白电影 (silver-halide monochrome + dramatic vignette + fine grain)
                float bw = dot(rgb, vec3(0.32, 0.56, 0.12));
                bw = clamp((bw - 0.48) * 1.32 + 0.50, 0.0, 1.0);
                vec2 dv = (uv - vec2(0.5)) * vec2(1.08, 0.95);
                bw *= clamp(1.06 - dot(dv, dv) * 0.58, 0.52, 1.04);
                float gr = (hash11(dot(floor(uv * vec2(540.0, 300.0)), vec2(12.9, 78.2)) + floor(timeSec * 12.0)) - 0.5) * 0.04;
                fxRgb = vec3(clamp(bw + gr, 0.0, 1.0));
            }

            // Geometric split/mirror effects (8..11) apply crisp at full frame; tonal/artistic effects blend smoothly by strength
            float mixAmt = (vf >= 8 && vf <= 11) ? smoothstep(0.0, 0.15, videoFxStrength) : videoFxStrength;
            rgb = mix(rgb, fxRgb, clamp(mixAmt, 0.0, 1.0));
        }

        // ---- 1. Face-anchored transparent PNG sticker (alpha-blended) ----
        if (stickerOn > 0.5) {
            vec2 d = ap - vec2(stickerCx * aspect, stickerCy);
            float ca = cos(-stickerAngle);
            float sa = sin(-stickerAngle);
            vec2 r = vec2(ca * d.x - sa * d.y, sa * d.x + ca * d.y);
            vec2 suv = r / (vec2(stickerHx, stickerHy) * 2.0) + vec2(0.5);
            if (suv.x >= 0.0 && suv.x <= 1.0 && suv.y >= 0.0 && suv.y <= 1.0) {
                vec4 st = texture2D(inputImageTexture1, suv);
                rgb = mix(rgb, st.rgb, clamp(st.a, 0.0, 1.0));
            }
        }

        // ---- 2. Full-screen GPU Ambient Animations (styles 1..6) ----
)";
static const char* kAnimatedFxFragmentShaderPart2 = R"(
        if (animStyle > 0.5 && animStrength > 0.005) {
            int st = int(animStyle + 0.5);
            vec3 addCol = vec3(0.0);
            vec3 blendCol = vec3(0.0);
            float blendA = 0.0;

            if (st == 1) {
                // 星光闪烁: 18 twinkling golden-white sparkles
                for (int i = 0; i < 18; ++i) {
                    float fi = float(i) + 1.0;
                    float px = (0.06 + 0.88 * hash11(fi * 17.3)) * aspect;
                    float py = 0.06 + 0.88 * hash11(fi * 31.7);
                    float phase = t * (1.8 + 1.4 * hash11(fi * 7.1)) + fi * 2.3;
                    float pulse = pow(max(0.0, 0.5 + 0.5 * sin(phase)), 3.0);
                    float rad = 0.016 + 0.018 * hash11(fi * 11.9);
                    float m = star4(ap - vec2(px, py), rad) * pulse;
                    vec3 c = mix(vec3(1.0, 0.95, 0.78), vec3(1.0, 0.84, 0.48), hash11(fi * 5.3));
                    addCol += c * m * 0.95;
                }
            } else if (st == 2) {
                // 樱花飘落: 16 softly rotating sakura petals
                for (int i = 0; i < 16; ++i) {
                    float fi = float(i) + 1.0;
                    float spd = 0.14 + 0.14 * hash11(fi * 13.7);
                    float y = fract(hash11(fi * 23.1) + t * spd);
                    float sway = sin(t * (1.4 + hash11(fi * 3.7)) + fi) * 0.05;
                    float x = fract(hash11(fi * 41.3) + t * 0.04 + sway) * aspect;
                    vec2 d = ap - vec2(x, y);
                    float ang = t * (1.6 + hash11(fi * 5.9)) + fi;
                    float ca = cos(ang), sa = sin(ang);
                    vec2 rd = vec2(ca * d.x - sa * d.y, sa * d.x + ca * d.y);
                    float sz = 0.014 + 0.010 * hash11(fi * 19.3);
                    float ell = length(vec2(rd.x / (sz * 1.45), rd.y / (sz * 0.72)));
                    float m = smoothstep(1.0, 0.35, ell) * (0.7 + 0.3 * smoothstep(0.0, 0.08, y) * smoothstep(1.0, 0.88, y));
                    vec3 pc = mix(vec3(1.0, 0.78, 0.86), vec3(1.0, 0.90, 0.94), hash11(fi * 9.1));
                    blendCol += pc * m;
                    blendA = max(blendA, m * 0.80);
                }
            } else if (st == 3) {
                // 浪漫爱心: 14 rising translucent pink hearts
                for (int i = 0; i < 14; ++i) {
                    float fi = float(i) + 1.0;
                    float spd = 0.12 + 0.12 * hash11(fi * 15.1);
                    float y = 1.0 - fract(hash11(fi * 29.3) + t * spd);
                    float x = (0.08 + 0.84 * hash11(fi * 37.9) + sin(t * 1.3 + fi) * 0.03) * aspect;
                    float sz = 0.018 + 0.016 * hash11(fi * 7.7);
                    float fade = smoothstep(0.0, 0.18, y) * smoothstep(1.0, 0.80, y);
                    float m = heartMask(ap - vec2(x, y), sz) * fade;
                    vec3 hc = mix(vec3(1.0, 0.45, 0.62), vec3(1.0, 0.68, 0.78), hash11(fi * 4.3));
                    blendCol += hc * m;
                    blendA = max(blendA, m * 0.72);
                }
            } else if (st == 4) {
                // 冬日飘雪: 22 soft dual-depth snow flakes
                for (int i = 0; i < 22; ++i) {
                    float fi = float(i) + 1.0;
                    float spd = 0.09 + 0.13 * hash11(fi * 11.3);
                    float y = fract(hash11(fi * 19.7) + t * spd);
                    float x = fract(hash11(fi * 43.1) + sin(t * 0.9 + fi * 1.7) * 0.035) * aspect;
                    float sz = 0.008 + 0.015 * hash11(fi * 27.3);
                    float d = length(ap - vec2(x, y));
                    float m = smoothstep(sz, sz * 0.18, d) * (0.45 + 0.55 * hash11(fi * 6.1));
                    addCol += vec3(0.92, 0.96, 1.0) * m * 0.75;
                }
            } else if (st == 5) {
                // 梦幻气泡: 14 rising iridescent translucent bubbles
                for (int i = 0; i < 14; ++i) {
                    float fi = float(i) + 1.0;
                    float spd = 0.09 + 0.09 * hash11(fi * 17.9);
                    float y = 1.0 - fract(hash11(fi * 23.7) + t * spd);
                    float x = (0.08 + 0.84 * hash11(fi * 53.3) + sin(t * 1.1 + fi) * 0.03) * aspect;
                    float sz = 0.022 + 0.024 * hash11(fi * 13.1);
                    vec2 d = ap - vec2(x, y);
                    float r = length(d) / sz;
                    float rim = smoothstep(0.65, 0.94, r) * smoothstep(1.05, 0.95, r);
                    float hi = smoothstep(0.35, 0.05, length(d / sz - vec2(-0.32, -0.32)));
                    float fade = smoothstep(0.0, 0.15, y) * smoothstep(1.0, 0.85, y);
                    vec3 irid = 0.65 + 0.35 * cos(vec3(0.0, 2.1, 4.2) + fi + r * 3.0);
                    addCol += (irid * rim * 0.65 + vec3(1.0) * hi * 0.55) * fade;
                }
            } else if (st == 6) {
                // 舞台追光: sweeping warm/cool studio spotlight beams
                float ang1 = -0.32 + 0.22 * sin(t * 0.75);
                float ang2 =  0.32 + 0.22 * cos(t * 0.63);
                vec2 o1 = vec2(0.18 * aspect, -0.15);
                vec2 o2 = vec2(0.82 * aspect, -0.15);
                vec2 v1 = ap - o1;
                vec2 v2 = ap - o2;
                float b1 = exp(-pow(atan(v1.x, max(v1.y, 0.01)) - ang1, 2.0) * 18.0) * smoothstep(1.35, 0.0, length(v1));
                float b2 = exp(-pow(atan(v2.x, max(v2.y, 0.01)) - ang2, 2.0) * 18.0) * smoothstep(1.35, 0.0, length(v2));
                addCol += vec3(1.0, 0.92, 0.72) * b1 * 0.42 + vec3(0.68, 0.86, 1.0) * b2 * 0.40;
            }

            if (blendA > 0.001) {
                rgb = mix(rgb, clamp(blendCol, 0.0, 1.0), clamp(blendA * animStrength, 0.0, 0.85));
            }
            rgb = clamp(rgb + addCol * animStrength, 0.0, 1.0);
        }

        // ---- 3. Real-time 468-pt Micro-Expression Trigger Bursts ----
        vec3 exprAdd = vec3(0.0);
        vec2 fa = vec2(faceAnchorX * aspect, faceAnchorY);
        float fs = max(faceSize, 0.08);

        if (smileBurst > 0.01) {
            // Floating pink hearts rising around cheeks on smile
            for (int i = 0; i < 8; ++i) {
                float fi = float(i);
                float side = (i < 4) ? -1.0 : 1.0;
                float k = mod(fi, 4.0);
                float prog = 1.0 - smileBurst;
                float bx = fa.x + side * fs * (0.95 + 0.35 * k) + sin(timeSec * 3.0 + fi) * 0.015;
                float by = fa.y + fs * 0.55 - (prog * 0.28 + k * 0.045);
                float m = heartMask(ap - vec2(bx, by), fs * (0.18 + 0.04 * hash11(fi * 9.3)));
                exprAdd += vec3(1.0, 0.38, 0.58) * m * smileBurst * 0.95;
            }
        }
        if (mouthBurst > 0.01) {
            // Radial starburst confetti around face on surprised mouth open
            float prog = 1.0 - mouthBurst;
            for (int i = 0; i < 12; ++i) {
                float fi = float(i);
                float ang = fi * 0.523598 + 0.25;
                float dist = fs * (0.95 + prog * 1.45 + 0.25 * hash11(fi * 5.1));
                vec2 p = fa + vec2(cos(ang), sin(ang)) * dist;
                float m = star4(ap - p, fs * 0.22);
                vec3 col = 0.55 + 0.45 * cos(vec3(0.0, 2.0, 4.0) + fi * 0.9);
                exprAdd += col * m * mouthBurst * 1.1;
            }
        }
        if (winkBurst > 0.01) {
            // Golden 4-pt sparkle glint right at the winking eye
            vec2 wp = vec2(winkPosX * aspect, winkPosY);
            float m1 = star4(ap - wp, fs * (0.42 + 0.25 * (1.0 - winkBurst)));
            float m2 = star4(ap - wp - vec2(fs * 0.25, -fs * 0.18), fs * 0.20);
            exprAdd += vec3(1.0, 0.92, 0.52) * (m1 + m2 * 0.8) * winkBurst * 1.15;
        }
        if (browBurst > 0.01) {
            // Golden spotlight halo ring above forehead on brow raise
            vec2 hp = vec2(fa.x, fa.y - fs * 0.78);
            vec2 d = ap - hp;
            float ring = length(vec2(d.x / (fs * 0.95), d.y / (fs * 0.24)));
            float rim = exp(-pow(ring - 1.0, 2.0) * 28.0);
            float glow = exp(-pow(ring - 1.0, 2.0) * 5.0) * 0.35;
            exprAdd += vec3(1.0, 0.88, 0.45) * (rim + glow) * browBurst * 1.05;
        }

        rgb = clamp(rgb + exprAdd, 0.0, 1.0);
        gl_FragColor = vec4(rgb, base.a);
    }
)";

}  // namespace

std::vector<StickerEntry> ScanStickerDir(const std::string& dirUtf8) {
    std::vector<StickerEntry> out;
    const std::wstring wdir = Utf8ToWide(dirUtf8);
    if (wdir.empty()) return out;

    WIN32_FIND_DATAW fd = {};
    const std::wstring pattern = wdir + L"\\*";
    HANDLE h = FindFirstFileW(pattern.c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return out;
    do {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        const std::wstring fn = fd.cFileName;
        if (!HasImageExt(fn)) continue;
        const size_t dot = fn.rfind(L'.');
        const std::wstring stem = (dot != std::wstring::npos) ? fn.substr(0, dot) : fn;
        StickerEntry e;
        e.name = WideToUtf8(stem);
        e.fullPath = WideToUtf8(wdir + L"\\" + fn);
        out.push_back(std::move(e));
    } while (FindNextFileW(h, &fd));
    FindClose(h);

    std::sort(out.begin(), out.end(),
              [](const StickerEntry& a, const StickerEntry& b) { return a.name < b.name; });
    return out;
}

bool AnimatedFxFilter::Init(const std::string& name) {
    bool ok = false;
    gpupixel::GPUPixelContext::GetInstance()->SyncRunWithContext([&] {
        const std::string frag =
            std::string(kAnimatedFxFragmentShader) + kAnimatedFxFragmentShaderPart2;
        filter_ = gpupixel::Filter::CreateWithFragmentShaderString(kPassthroughFrag);
        if (filter_ && filter_->InitWithFragmentShaderString(frag, 2)) {
            filter_->SetFilterClassName(name);
            ok = true;
        }
    });
    if (!ok) {
        filter_.reset();
        return false;
    }

    const uint8_t px[4] = {0, 0, 0, 0};
    dummySource_ = gpupixel::SourceImage::CreateFromBuffer(1, 1, 4, px);
    if (dummySource_) dummySource_->AddSink(filter_, 1);
    return true;
}

void AnimatedFxFilter::Shutdown() {
    if (!filter_ && !stickerSource_ && !dummySource_) return;
    auto f = filter_;
    auto st = stickerSource_;
    auto dm = dummySource_;
    filter_.reset();
    stickerSource_.reset();
    dummySource_.reset();
    stickerLoaded_ = false;
    loadedPath_.clear();
    wasActive_ = true;
    gpupixel::GPUPixelContext::GetInstance()->SyncRunWithContext([&] {
        st.reset();
        dm.reset();
        f.reset();
    });
}

void AnimatedFxFilter::SetImageSize(int width, int height) {
    if (width > 0 && height > 0) {
        if (width != width_ || height != height_) lastSpan_ = 0.0f;
        width_ = width;
        height_ = height;
    }
}

bool AnimatedFxFilter::SetStickerFile(const std::string& utf8Path) {
    if (utf8Path == loadedPath_) return stickerLoaded_;
    loadedPath_ = utf8Path;
    lastSpan_ = 0.0f;
    stickerTrimX_ = stickerTrimY_ = 0;
    stickerFit_ = nullptr;
    auto clear = [&] {
        stickerLoaded_ = false;
        stickerSource_.reset();
        if (dummySource_ && filter_) dummySource_->AddSink(filter_, 1);
        return false;
    };
    if (utf8Path.empty()) return clear();
    std::vector<uint8_t> rgba;
    int w = 0, h = 0;
    if (!DecodeStickerWicRgba(utf8Path, rgba, w, h)) {
        Logf("[FX] failed to decode sticker '%s'", utf8Path.c_str());
        return clear();
    }
    legacyAnchor_ = sticker_fit::LegacyAnchor(utf8Path);
    const auto* fit = sticker_fit::Lookup(utf8Path);
    if (fit && w == 512 && h == fit->imageHeight) stickerFit_ = fit;
    if (!PrepareSticker(rgba, w, h, stickerFit_ != nullptr, stickerTrimX_, stickerTrimY_)) {
        Logf("[FX] empty sticker '%s'", utf8Path.c_str());
        return clear();
    }
    auto src = gpupixel::SourceImage::CreateFromBuffer(w, h, 4, rgba.data());
    if (!src) return clear();
    src->AddSink(filter_, 1);
    stickerSource_ = src;
    stickerW_ = w;
    stickerH_ = h;
    stickerLoaded_ = true;
    Logf("[FX] loaded '%s' (%dx%d at %d,%d, %s)", utf8Path.c_str(), w, h,
         stickerTrimX_, stickerTrimY_, stickerFit_ ? StickerFitHintZh(utf8Path) : "custom");
    return true;
}

// Work in pixel space so all distances and rotations remain isotropic in
// portrait, wide and cropped outputs. A true 4:3 crop is applied *after* FX.
bool AnimatedFxFilter::PlaceSticker(const FaceLandmarks& lm, const TransformParams& xf,
                                    const AnimatedFxParams& p, StickerPlacement& out) {
    const float aspect = float(width_) / height_;
    auto pt = [&](int id) {
        float x = lm.pts[2 * id], y = lm.pts[2 * id + 1];
        TransformFilter::MapPointForward(xf, aspect, x, y);
        return Point{x * width_, y * height_};
    };
    const Point lo = pt(33), ro = pt(263);
    const Point l = (lo + pt(133)) * 0.5f, r = (ro + pt(362)) * 0.5f;
    const Point eyes = (r + l) * 0.5f, forehead = pt(10), axis = pt(152) - forehead;
    const float iod = (r - l).Length(), height = axis.Length();
    // Reject degenerate snapshots instead of clamping a tiny face to a giant
    // sticker. The independent expression denominator clamp remains in Update.
    if (!(iod >= 2.0f && iod <= 2.0f * std::max(width_, height_) &&
          height > 1.35f * iod && height < 6.0f * iod &&
          (eyes - forehead).Length() < height && (lo - ro).Length() < 2.5f * iod)) return false;
    Point right = (r - l) * (1.0f / iod);
    Point down{-right.y, right.x};
    const float projected = axis.Dot(down);
    if (std::abs(projected) < 0.45f * height) return false;
    // Keep the artwork upright relative to the chin, not the screen, including
    // mirrored and post-sculpt meshes where xf may already be the identity.
    const bool mirrored = projected < 0.0f;
    if (p.legacyPlacement ? right.x < 0.0f : mirrored) {
        right = right * -1.0f;
        down = down * -1.0f;
    }

    const float scale = std::clamp(p.stickerScale, 0.35f, 2.5f);
    const float offset = std::clamp(p.stickerOffsetY, -0.5f, 0.5f);
    const auto* fit = stickerFit_;
    Point pivot = forehead;
    float px, py, sx, sy;
    if (!fit || p.legacyPlacement) {
        // Reconstruct the old *uncropped* canvas and centre even when switching
        // modes without reloading the PNG. Don't apply old tuning to a new fit.
        lastSpan_ = 0.0f;
        const bool eye = legacyAnchor_ == sticker_fit::Anchor::Lenses;
        const bool cheek = legacyAnchor_ == sticker_fit::Anchor::Cheeks;
        if (eye) pivot = eyes;
        else if (cheek) pivot = eyes * 0.48f + pt(4) * 0.52f;
        pivot = pivot + down * (iod * ((eye || cheek) ? 1.2f * offset : 1.4f * offset - 0.45f));
        const float w = fit ? 512.0f : float(stickerW_);
        const float h = fit ? float(fit->imageHeight) : float(stickerH_);
        px = w * 0.5f;
        py = h * 0.5f;
        sx = iod * (eye ? 2.15f : cheek ? 2.25f : 2.35f) * scale / w;
        sy = p.legacyPlacement ? sx * std::min(1.0f, 4.0f * w / h) : sx;
    } else {
        using sticker_fit::Anchor;
        float span = 0;
        switch (fit->anchor) {
            case Anchor::Lenses:
                pivot = eyes;
                span = iod;
                break;
            case Anchor::Corners:
                pivot = (lo + ro) * 0.5f;
                span = (lo - ro).Length();
                break;
            case Anchor::Cheeks: {
                const Point a = (pt(50) + pt(117)) * 0.5f, b = (pt(280) + pt(346)) * 0.5f;
                pivot = (a + b) * 0.5f;
                span = (a - b).Length();
                break;
            }
            default: {
                const float temples = (pt(356) - pt(127)).Length();
                const float jaw = (pt(454) - pt(234)).Length();
                // Use both widths, with a small eye-distance floor for foreshortening.
                if (!(temples > iod && temples < 4.5f * iod && jaw > iod && jaw < 4.5f * iod))
                    return false;
                span = std::max(temples * 0.7f + jaw * 0.3f, iod * 2.25f);
                if (fit->anchor == Anchor::Clip) {
                    // Consistently on the viewer's right when switching mirror.
                    pivot = mirrored ? (pt(103) + pt(54)) * 0.5f : (pt(332) + pt(284)) * 0.5f;
                }
                break;
            }
        }
        if (!(span > 0.65f * iod && span < 4.5f * iod && (pivot - eyes).Length() < height))
            return false;
        // One-Euro filtering already smooths the mesh. Suppress only residual
        // micro-jitter, never interpolate across a move, zoom or slider change.
        if (std::abs(span - lastSpan_) < std::min(1.0f, 0.015f * span))
            span += (lastSpan_ - span) * 0.4f;
        lastSpan_ = span;
        const bool onFace = fit->anchor == Anchor::Lenses || fit->anchor == Anchor::Corners ||
                            fit->anchor == Anchor::Cheeks;
        pivot = pivot + down * (offset * iod * (onFace ? 1.2f : 1.4f) - fit->lift * height);
        px = (fit->left + fit->right) * 0.5f;
        py = fit->y;
        sx = sy = span * fit->span * scale / (fit->right - fit->left);
    }
    // Place the centre of the trimmed texture relative to the original pivot.
    const Point center = pivot + right * ((stickerTrimX_ + stickerW_ * 0.5f - px) * sx)
                               + down * ((stickerTrimY_ + stickerH_ * 0.5f - py) * sy);
    out = {center.x / width_, center.y / height_, stickerW_ * sx * 0.5f / height_,
           stickerH_ * sy * 0.5f / height_, std::atan2(right.y, right.x)};
    return std::isfinite(out.cx) && std::isfinite(out.cy) && out.hx > 0 && out.hy > 0;
}

void AnimatedFxFilter::Update(const FaceLandmarks& lm, const TransformParams& xf,
                              const AnimatedFxParams& p, float timeSec, float dtSec) {
    if (!filter_) return;

    const float dt = std::max(0.001f, std::min(0.15f, dtSec));
    const float decay = dt * 0.72f;  // ~1.4s cinematic burst fade
    smileBurst_ = std::max(0.0f, smileBurst_ - decay);
    mouthBurst_ = std::max(0.0f, mouthBurst_ - decay);
    winkBurst_ = std::max(0.0f, winkBurst_ - decay * 1.25f);
    browBurst_ = std::max(0.0f, browBurst_ - decay);

    const float aspect = (float)width_ / (float)std::max(1, height_);
    auto pt = [&](int id, float& ox, float& oy) {
        ox = lm.pts[id * 2 + 0];
        oy = lm.pts[id * 2 + 1];
        TransformFilter::MapPointForward(xf, aspect, ox, oy);
    };

    const bool hasFace = lm.valid && lm.weight > 0.15f;
    float anchorX = 0.5f, anchorY = 0.35f;
    float faceSize = 0.14f, faceAng = 0.0f;
    StickerPlacement st;
    const bool stOn = p.stickerEnabled && stickerLoaded_ && hasFace && PlaceSticker(lm, xf, p, st);
    if (!stOn) lastSpan_ = 0.0f;

    liveExpr_ = {};
    const bool anyExpr = p.exprSmile || p.exprMouth || p.exprWink || p.exprBrow;
    if (hasFace && (anyExpr || smileBurst_ > 0.01f || mouthBurst_ > 0.01f ||
                    winkBurst_ > 0.01f || browBurst_ > 0.01f)) {
        float lx, ly, rx, ry;
        pt(33, lx, ly);   // right-side outer eye
        pt(263, rx, ry);  // left-side outer eye
        float lInX, lInY, rInX, rInY;
        pt(133, lInX, lInY);
        pt(362, rInX, rInY);

        const float eyeLx = 0.5f * (lx + lInX), eyeLy = 0.5f * (ly + lInY);
        const float eyeRx = 0.5f * (rx + rInX), eyeRy = 0.5f * (ry + rInY);
        const float dxEye = (eyeRx - eyeLx) * aspect;
        const float dyEye = (eyeRy - eyeLy);
        const float iod = std::max(0.04f, std::hypot(dxEye, dyEye));
        faceSize = iod;
        // Keep angle upright even when horizontally mirrored
        if (dxEye >= 0.0f) {
            faceAng = std::atan2(dyEye, dxEye);
        } else {
            faceAng = std::atan2(-dyEye, -dxEye);
        }

        anchorX = 0.5f * (eyeLx + eyeRx);
        anchorY = 0.5f * (eyeLy + eyeRy);

        // ---- 468-pt micro-expression metrics (0 extra AI models!) ----
        if (anyExpr) {
            // Mouth width & aperture
            float mLx, mLy, mRx, mRy, mTx, mTy, mBx, mBy;
            pt(61, mLx, mLy);
            pt(291, mRx, mRy);
            pt(13, mTx, mTy);
            pt(14, mBx, mBy);
            const float mouthW = std::max(0.01f, std::hypot((mRx - mLx) * aspect, mRy - mLy));
            const float mouthH = std::hypot((mBx - mTx) * aspect, mBy - mTy);
            const float mar = mouthH / mouthW;
            const float smileRatio = mouthW / iod;

            // Left / Right Eye Aspect Ratios (EAR)
            float eLTx, eLTy, eLBx, eLBy, eRTx, eRTy, eRBx, eRBy;
            pt(159, eLTx, eLTy);
            pt(145, eLBx, eLBy);
            pt(386, eRTx, eRTy);
            pt(374, eRBx, eRBy);
            const float lEyeW = std::max(0.01f, std::hypot((lInX - lx) * aspect, lInY - ly));
            const float rEyeW = std::max(0.01f, std::hypot((rx - rInX) * aspect, ry - rInY));
            const float earL = std::hypot((eLBx - eLTx) * aspect, eLBy - eLTy) / lEyeW;
            const float earR = std::hypot((eRBx - eRTx) * aspect, eRBy - eRTy) / rEyeW;
            const float earAvg = 0.5f * (earL + earR);

            // Brow-to-eye gap normalised by IOD
            float bLx, bLy, bRx, bRy;
            pt(105, bLx, bLy);
            pt(334, bRx, bRy);
            const float gapL = std::hypot((eLTx - bLx) * aspect, eLTy - bLy) / iod;
            const float gapR = std::hypot((eRTx - bRx) * aspect, eRTy - bRy) / iod;
            const float browGap = 0.5f * (gapL + gapR);

            // Slow adaptive neutral baseline so every face shape works cleanly
            if (!basePrimed_) {
                baseSmileRatio_ = smileRatio;
                baseEar_ = earAvg;
                baseBrowGap_ = browGap;
                basePrimed_ = true;
            } else {
                baseSmileRatio_ += (smileRatio - baseSmileRatio_) * 0.012f;
                if (earAvg > 0.16f) baseEar_ += (earAvg - baseEar_) * 0.015f;
                baseBrowGap_ += (browGap - baseBrowGap_) * 0.012f;
            }

            // 1. Smile: mouth noticeably wider than neutral
            if (p.exprSmile && smileRatio > std::max(0.84f, baseSmileRatio_ * 1.11f)) {
                liveExpr_.smile = true;
                smileBurst_ = 1.0f;
            }
            // 2. Surprised mouth open: MAR > 0.28
            if (p.exprMouth && mar > 0.28f) {
                liveExpr_.mouthOpen = true;
                mouthBurst_ = 1.0f;
            }
            // 3. Wink: one eye closed sharply while the other stays open (or deliberate blink)
            if (p.exprWink) {
                const float closedThr = std::min(0.15f, baseEar_ * 0.58f);
                const bool lClosed = (earL < closedThr) && (earR > closedThr * 1.28f);
                const bool rClosed = (earR < closedThr) && (earL > closedThr * 1.28f);
                if (lClosed || rClosed) {
                    liveExpr_.wink = true;
                    winkBurst_ = 1.0f;
                    winkPosX_ = lClosed ? eyeLx : eyeRx;
                    winkPosY_ = lClosed ? eyeLy : eyeRy;
                }
            }
            // 4. Brow raise: brow gap jumps >= 14% above neutral
            if (p.exprBrow && browGap > baseBrowGap_ * 1.14f) {
                liveExpr_.browRaise = true;
                browBurst_ = 1.0f;
            }
        }
    }

    const bool videoFxOn =
        (p.videoFxStyle > 0 && p.videoFxStyle < kVideoFxCount && p.videoFxStrength > 0.005f);
    const bool animOn = (p.animStyle > 0 && p.animStyle < kAnimStyleCount && p.animStrength > 0.005f);
    const bool burstOn = (smileBurst_ > 0.01f || mouthBurst_ > 0.01f || winkBurst_ > 0.01f ||
                          browBurst_ > 0.01f);
    const bool anyOn = videoFxOn || animOn || burstOn || stOn;

    if (!anyOn) {
        if (wasActive_) {
            wasActive_ = false;
            gpupixel::GPUPixelContext::GetInstance()->SyncRunWithContext([&] {
                gpupixel::GPUPixelGLProgram* prog = filter_->GetGlProgram();
                if (prog) prog->SetUniformValue("fxOn", 0.0f);
            });
        }
        return;
    }
    wasActive_ = true;

    const float spd = 0.35f + std::max(0.0f, std::min(1.0f, p.animSpeed)) * 1.85f;
    gpupixel::GPUPixelContext::GetInstance()->SyncRunWithContext([&] {
        gpupixel::GPUPixelGLProgram* prog = filter_->GetGlProgram();
        if (!prog) return;
        prog->SetUniformValue("fxOn", 1.0f);
        prog->SetUniformValue("aspect", aspect);
        prog->SetUniformValue("timeSec", timeSec);
        prog->SetUniformValue("texelSize",
                              gpupixel::Vector2(1.0f / (float)std::max(1, width_),
                                                1.0f / (float)std::max(1, height_)));
        prog->SetUniformValue("videoFxStyle", videoFxOn ? (float)p.videoFxStyle : 0.0f);
        prog->SetUniformValue("videoFxStrength", videoFxOn ? p.videoFxStrength : 0.0f);
        prog->SetUniformValue("animStyle", animOn ? (float)p.animStyle : 0.0f);
        prog->SetUniformValue("animStrength", animOn ? p.animStrength : 0.0f);
        prog->SetUniformValue("animSpeed", spd);
        prog->SetUniformValue("smileBurst", smileBurst_);
        prog->SetUniformValue("mouthBurst", mouthBurst_);
        prog->SetUniformValue("winkBurst", winkBurst_);
        prog->SetUniformValue("browBurst", browBurst_);
        prog->SetUniformValue("faceAnchorX", anchorX);
        prog->SetUniformValue("faceAnchorY", anchorY);
        prog->SetUniformValue("winkPosX", winkPosX_);
        prog->SetUniformValue("winkPosY", winkPosY_);
        prog->SetUniformValue("faceSize", faceSize);
        prog->SetUniformValue("faceAngle", faceAng);
        prog->SetUniformValue("stickerOn", stOn ? 1.0f : 0.0f);
        prog->SetUniformValue("stickerCx", st.cx);
        prog->SetUniformValue("stickerCy", st.cy);
        prog->SetUniformValue("stickerHx", st.hx);
        prog->SetUniformValue("stickerHy", st.hy);
        prog->SetUniformValue("stickerAngle", st.angle);
    });
}

void AnimatedFxFilter::RenderStickerInput() {
    if (!filter_) return;
    auto& activeSrc = (stickerLoaded_ && stickerSource_) ? stickerSource_ : dummySource_;
    if (activeSrc) activeSrc->Render();
}

void AnimatedFxFilter::BindStickerInputOnGlThread() {
    if (!filter_) return;
    auto& activeSrc = (stickerLoaded_ && stickerSource_) ? stickerSource_ : dummySource_;
    if (activeSrc) filter_->SetInputFramebuffer(activeSrc->GetFramebuffer(), gpupixel::NoRotation, 1);
}
