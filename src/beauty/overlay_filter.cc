// ------------------------------------------------------------------
// overlay_filter.cc
// ------------------------------------------------------------------
#include "beauty/overlay_filter.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <wincodec.h>

#include <gpupixel/gpupixel.h>

#include "core/gpupixel_context.h"
#include "core/gpupixel_program.h"
#include "log.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <vector>

const char* OverlayModeNameZh(int mode) {
    static const char* const kNames[kOverlayModeCount] = {
        "全屏遮罩", "左上角", "右上角", "左下角", "右下角",
    };
    if (mode < 0 || mode >= kOverlayModeCount) return kNames[0];
    return kNames[mode];
}

namespace {

std::wstring NarrowToWide(const std::string& s) {
    if (s.empty()) return {};
    int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s.c_str(), (int)s.size(), nullptr, 0);
    UINT cp = CP_UTF8;
    if (n <= 0) {
        cp = CP_ACP;
        n = MultiByteToWideChar(CP_ACP, 0, s.c_str(), (int)s.size(), nullptr, 0);
    }
    if (n <= 0) return std::wstring(s.begin(), s.end());
    std::wstring w(n, L'\0');
    MultiByteToWideChar(cp, 0, s.c_str(), (int)s.size(), w.data(), n);
    return w;
}

std::string WideToUtf8(const std::wstring& w) {
    if (w.empty()) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    if (n <= 0) return {};
    std::string s(n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), s.data(), n, nullptr, nullptr);
    return s;
}

// Decodes any PNG/JPG/BMP into straight top-down RGBA8 via Windows WIC.
bool DecodeImageWic(const std::string& path, int& outW, int& outH, std::vector<uint8_t>& rgba,
                    std::string& error) {
    outW = outH = 0;
    rgba.clear();
    const std::wstring wpath = NarrowToWide(path);
    if (wpath.empty()) {
        error = "empty path";
        return false;
    }

    HRESULT hrInit = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    const bool needUninit = SUCCEEDED(hrInit);

    IWICImagingFactory* factory = nullptr;
    IWICBitmapDecoder* decoder = nullptr;
    IWICBitmapFrameDecode* frame = nullptr;
    IWICFormatConverter* converter = nullptr;
    bool ok = false;

    do {
        HRESULT hr = CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                                      IID_PPV_ARGS(&factory));
        if (FAILED(hr) || !factory) {
            error = "WIC factory unavailable";
            break;
        }
        hr = factory->CreateDecoderFromFilename(wpath.c_str(), nullptr, GENERIC_READ,
                                                WICDecodeMetadataCacheOnDemand, &decoder);
        if (FAILED(hr) || !decoder) {
            error = "cannot decode image file";
            break;
        }
        hr = decoder->GetFrame(0, &frame);
        if (FAILED(hr) || !frame) {
            error = "cannot read image frame";
            break;
        }
        UINT w = 0, h = 0;
        frame->GetSize(&w, &h);
        if (w == 0 || h == 0 || w > 8192 || h > 8192) {
            error = "unsupported image dimensions";
            break;
        }
        hr = factory->CreateFormatConverter(&converter);
        if (FAILED(hr) || !converter) {
            error = "WIC converter failed";
            break;
        }
        hr = converter->Initialize(frame, GUID_WICPixelFormat32bppRGBA, WICBitmapDitherTypeNone,
                                   nullptr, 0.0, WICBitmapPaletteTypeCustom);
        if (FAILED(hr)) {
            error = "WIC RGBA conversion failed";
            break;
        }
        const UINT stride = w * 4;
        const UINT bufSize = stride * h;
        rgba.resize(bufSize);
        hr = converter->CopyPixels(nullptr, stride, bufSize, rgba.data());
        if (FAILED(hr)) {
            rgba.clear();
            error = "WIC CopyPixels failed";
            break;
        }
        outW = (int)w;
        outH = (int)h;
        ok = true;
    } while (false);

    if (converter) converter->Release();
    if (frame) frame->Release();
    if (decoder) decoder->Release();
    if (factory) factory->Release();
    if (needUninit) CoUninitialize();
    return ok;
}

// 2-input GLSL 1.20 fragment shader (no `precision` statement!).
// slot 0 = graded video frame, slot 1 = RGBA overlay texture.
const char* kOverlayFragmentShader = R"(
    varying vec2 textureCoordinate;
    varying vec2 textureCoordinate1;
    uniform sampler2D inputImageTexture;
    uniform sampler2D inputImageTexture1;

    uniform float opacity;
    uniform int blendMode;  // 0 = alpha over, 1 = screen (light-leak / glow mask)
    uniform vec4 ovRect;    // (x0, y0, width, height) in normalised frame coords

    void main() {
        vec4 base = texture2D(inputImageTexture, textureCoordinate);
        if (opacity <= 0.001 || ovRect.z <= 0.0001 || ovRect.w <= 0.0001) {
            gl_FragColor = base;
            return;
        }

        vec2 local = (textureCoordinate - ovRect.xy) / ovRect.zw;
        if (local.x < 0.0 || local.x > 1.0 || local.y < 0.0 || local.y > 1.0) {
            gl_FragColor = base;
            return;
        }

        vec4 ov = texture2D(inputImageTexture1, local);
        float a = ov.a * opacity;
        vec3 rgb;
        if (blendMode == 1) {
            // Screen blend: black areas vanish, highlights glow softly over the scene.
            vec3 scr = 1.0 - (1.0 - base.rgb) * (1.0 - ov.rgb);
            rgb = mix(base.rgb, scr, a);
        } else {
            rgb = mix(base.rgb, ov.rgb, a);
        }
        gl_FragColor = vec4(rgb, base.a);
    }
)";

bool Diff(float a, float b) {
    return std::fabs(a - b) > 0.001f;
}

}  // namespace

bool OverlayFilter::Init(const std::string& name) {
    bool ok = false;
    gpupixel::GPUPixelContext::GetInstance()->SyncRunWithContext([&] {
        filter_ = gpupixel::Filter::CreateWithFragmentShaderString(
            "varying vec2 textureCoordinate; uniform sampler2D inputImageTexture; "
            "void main() { gl_FragColor = texture2D(inputImageTexture, textureCoordinate); }");
        if (filter_ && filter_->InitWithFragmentShaderString(kOverlayFragmentShader, 2)) {
            filter_->SetFilterClassName(name);
            ok = true;
        }
    });
    if (!ok) {
        filter_.reset();
        return false;
    }

    const uint8_t zeroPx[4] = {0, 0, 0, 0};
    emptyTex_ = gpupixel::SourceImage::CreateFromBuffer(1, 1, 4, zeroPx);
    if (!emptyTex_) {
        Shutdown();
        return false;
    }
    BindSource(emptyTex_, 1, 1);
    return true;
}

void OverlayFilter::BindSource(const std::shared_ptr<gpupixel::SourceImage>& src, int imgW,
                               int imgH) {
    if (!filter_ || !src) return;
    if (activeTex_ && activeTex_ != src) {
        activeTex_->RemoveAllSinks();
    }
    activeTex_ = src;
    activeTex_->AddSink(filter_, 1);
    ovW_ = imgW > 0 ? imgW : 1;
    ovH_ = imgH > 0 ? imgH : 1;
    uploaded_ = false;  // recompute aspect-correct ovRect on next SetParams
}

bool OverlayFilter::SetOverlayFile(const std::string& path) {
    if (!filter_) return false;
    if (path == loadedPath_) return loaded_ || path.empty();

    loadedPath_ = path;
    lastError_.clear();
    if (path.empty()) {
        loaded_ = false;
        BindSource(emptyTex_, 1, 1);
        return true;
    }

    int w = 0, h = 0;
    std::vector<uint8_t> rgba;
    std::string err;
    if (!DecodeImageWic(path, w, h, rgba, err)) {
        lastError_ = err;
        loaded_ = false;
        BindSource(emptyTex_, 1, 1);
        Logf("[OVERLAY] load failed (%s): %s", path.c_str(), err.c_str());
        return false;
    }

    auto tex = gpupixel::SourceImage::CreateFromBuffer(w, h, 4, rgba.data());
    if (!tex) {
        lastError_ = "GPU texture upload failed";
        loaded_ = false;
        BindSource(emptyTex_, 1, 1);
        return false;
    }

    loaded_ = true;
    BindSource(tex, w, h);
    Logf("[OVERLAY] loaded '%s' (%dx%d)", path.c_str(), w, h);
    return true;
}

void OverlayFilter::SetImageSize(int width, int height) {
    if (width <= 0 || height <= 0) return;
    if (width == frameW_ && height == frameH_) return;
    frameW_ = width;
    frameH_ = height;
    uploaded_ = false;
}

void OverlayFilter::SetParams(const OverlayParams& p) {
    if (!filter_) return;
    const bool changed = !uploaded_ || p.mode != params_.mode || p.blendMode != params_.blendMode ||
                         Diff(p.opacity, params_.opacity) || Diff(p.scale, params_.scale) ||
                         Diff(p.margin, params_.margin);
    if (!changed) return;

    params_ = p;
    uploaded_ = true;

    float rx = 0.0f, ry = 0.0f, rw = 1.0f, rh = 1.0f;
    if (params_.mode != 0) {
        const float frameAspect = (float)frameW_ / (float)std::max(1, frameH_);
        const float ovAspect = (float)ovW_ / (float)std::max(1, ovH_);
        rw = std::max(0.05f, std::min(0.60f, params_.scale));
        rh = rw * (frameAspect / ovAspect);
        if (rh > 0.70f) {
            rh = 0.70f;
            rw = rh * (ovAspect / frameAspect);
        }
        const float mx = std::max(0.0f, std::min(0.15f, params_.margin));
        const float my = mx * frameAspect;
        switch (params_.mode) {
            case 1:  // Top-Left
                rx = mx;
                ry = my;
                break;
            case 2:  // Top-Right
                rx = 1.0f - mx - rw;
                ry = my;
                break;
            case 3:  // Bottom-Left
                rx = mx;
                ry = 1.0f - my - rh;
                break;
            default:  // Bottom-Right
                rx = 1.0f - mx - rw;
                ry = 1.0f - my - rh;
                break;
        }
    }

    const float op = loaded_ ? params_.opacity : 0.0f;
    gpupixel::GPUPixelContext::GetInstance()->SyncRunWithContext([&] {
        gpupixel::GPUPixelGLProgram* prog = filter_->GetGlProgram();
        if (!prog) return;
        prog->SetUniformValue("opacity", op);
        prog->SetUniformValue("blendMode", params_.blendMode);
        prog->SetUniformValue("ovRect", rx, ry, rw, rh);
    });
}

void OverlayFilter::RenderOverlayInput() {
    if (activeTex_) activeTex_->Render();
}

void OverlayFilter::BindOverlayInputOnGlThread() {
    if (filter_ && activeTex_) {
        filter_->SetInputFramebuffer(activeTex_->GetFramebuffer(), gpupixel::NoRotation, 1);
    }
}

void OverlayFilter::Shutdown() {
    if (!filter_ && !activeTex_ && !emptyTex_) return;
    auto f = filter_;
    auto a = activeTex_;
    auto e = emptyTex_;
    filter_.reset();
    activeTex_.reset();
    emptyTex_.reset();
    loadedPath_.clear();
    loaded_ = false;
    uploaded_ = false;
    gpupixel::GPUPixelContext::GetInstance()->SyncRunWithContext([&] {
        if (a) a->RemoveAllSinks();
        if (e) e->RemoveAllSinks();
        a.reset();
        e.reset();
        f.reset();
    });
}

std::vector<OverlayEntry> ScanOverlayDir(const std::string& dir) {
    std::vector<OverlayEntry> list;
    if (dir.empty()) return list;
    const std::wstring wdir = NarrowToWide(dir);
    const wchar_t* patterns[] = {L"\\*.png", L"\\*.jpg", L"\\*.jpeg"};
    for (const wchar_t* pat : patterns) {
        const std::wstring fullPat = wdir + pat;
        WIN32_FIND_DATAW fd = {};
        HANDLE h = FindFirstFileW(fullPat.c_str(), &fd);
        if (h == INVALID_HANDLE_VALUE) continue;
        do {
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
            std::wstring fname = fd.cFileName;
            std::wstring stem = fname;
            const size_t dot = stem.rfind(L'.');
            if (dot != std::wstring::npos) stem = stem.substr(0, dot);
            OverlayEntry e;
            e.name = WideToUtf8(stem);
            e.fullPath = WideToUtf8(wdir + L"\\" + fname);
            list.push_back(std::move(e));
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }
    std::sort(list.begin(), list.end(),
              [](const OverlayEntry& a, const OverlayEntry& b) { return a.name < b.name; });
    return list;
}
