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
const char* kStickerFragmentShader = R"(
    varying vec2 textureCoordinate;
    varying vec2 textureCoordinate1;
    uniform sampler2D inputImageTexture;
    uniform sampler2D inputImageTexture1;

    uniform float stickerOn;
    uniform float aspect;
    uniform float stickerCx;
    uniform float stickerCy;
    uniform float stickerHx;
    uniform float stickerHy;
    uniform float stickerAngle;

    void main() {
        vec4 base = texture2D(inputImageTexture, textureCoordinate);
        if (stickerOn < 0.5) {
            gl_FragColor = base;
            return;
        }

        vec3 rgb = base.rgb;
        // GPUPixel binds an attribute for each input, even if GLSL optimized it out.
        vec2 ap = vec2(textureCoordinate1.x * aspect, textureCoordinate1.y);
        vec2 d = ap - vec2(stickerCx * aspect, stickerCy);
        float ca = cos(-stickerAngle);
        float sa = sin(-stickerAngle);
        vec2 r = vec2(ca * d.x - sa * d.y, sa * d.x + ca * d.y);
        vec2 suv = r / (vec2(stickerHx, stickerHy) * 2.0) + vec2(0.5);
        if (suv.x >= 0.0 && suv.x <= 1.0 && suv.y >= 0.0 && suv.y <= 1.0) {
            vec4 st = texture2D(inputImageTexture1, suv);
            rgb = mix(rgb, st.rgb, clamp(st.a, 0.0, 1.0));
        }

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
        filter_ = gpupixel::Filter::CreateWithFragmentShaderString(kPassthroughFrag);
        if (filter_ && filter_->InitWithFragmentShaderString(kStickerFragmentShader, 2)) {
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
                              const AnimatedFxParams& p) {
    if (!filter_) return;

    const float aspect = (float)width_ / (float)std::max(1, height_);
    const bool hasFace = lm.valid && lm.weight > 0.15f;
    StickerPlacement st;
    const bool stOn = p.stickerEnabled && stickerLoaded_ && hasFace && PlaceSticker(lm, xf, p, st);
    if (!stOn) lastSpan_ = 0.0f;

    if (!stOn) {
        if (wasActive_) {
            wasActive_ = false;
            gpupixel::GPUPixelContext::GetInstance()->SyncRunWithContext([&] {
                gpupixel::GPUPixelGLProgram* prog = filter_->GetGlProgram();
                if (prog) prog->SetUniformValue("stickerOn", 0.0f);
            });
        }
        return;
    }
    wasActive_ = true;

    gpupixel::GPUPixelContext::GetInstance()->SyncRunWithContext([&] {
        gpupixel::GPUPixelGLProgram* prog = filter_->GetGlProgram();
        if (!prog) return;
        prog->SetUniformValue("aspect", aspect);
        prog->SetUniformValue("stickerOn", 1.0f);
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
