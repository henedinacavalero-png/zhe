// ------------------------------------------------------------------
// ar_face_mesh_filter.cc - True OpenGL 468-Vertex 3D AR Face Mesh UV Renderer
// ------------------------------------------------------------------
#include "beauty/ar_face_mesh_filter.h"

#include "beauty/mediapipe_face_uv.h"
#include "log.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <wincodec.h>

#include <core/gpupixel_context.h>
#include <core/gpupixel_framebuffer.h>
#include <core/gpupixel_program.h>
#include <gpupixel/filter/filter.h>
#include <gpupixel/source/source_image.h>

#include <algorithm>
#include <cmath>
#include <cwctype>

namespace {

// Load both GL 1.1 (from opengl32.dll) and GL 2.0 (via wglGetProcAddress) directly
// into local function pointers so we never depend on GLAD's internal table inside
// gpupixel.dll and never clash with <GL/gl.h>.
typedef void(APIENTRY* PFN_bw_glClearColor)(GLfloat r, GLfloat g, GLfloat b, GLfloat a);
typedef void(APIENTRY* PFN_bw_glClear)(GLbitfield mask);
typedef void(APIENTRY* PFN_bw_glDisable)(GLenum cap);
typedef void(APIENTRY* PFN_bw_glBindTexture)(GLenum target, GLuint texture);
typedef void(APIENTRY* PFN_bw_glDrawElements)(GLenum mode, GLsizei count, GLenum type,
                                              const void* indices);
typedef void(APIENTRY* PFN_bw_glActiveTexture)(GLenum texture);
typedef void(APIENTRY* PFN_bw_glEnableVertexAttribArray)(GLuint index);
typedef void(APIENTRY* PFN_bw_glDisableVertexAttribArray)(GLuint index);
typedef void(APIENTRY* PFN_bw_glVertexAttribPointer)(GLuint index, GLint size, GLenum type,
                                                     GLboolean normalized, GLsizei stride,
                                                     const void* pointer);
typedef void(APIENTRY* PFN_bw_glBindBuffer)(GLenum target, GLuint buffer);

PFN_bw_glClearColor pGlClearColor = nullptr;
PFN_bw_glClear pGlClear = nullptr;
PFN_bw_glDisable pGlDisable = nullptr;
PFN_bw_glBindTexture pGlBindTexture = nullptr;
PFN_bw_glDrawElements pGlDrawElements = nullptr;
PFN_bw_glActiveTexture pGlActiveTexture = nullptr;
PFN_bw_glEnableVertexAttribArray pGlEnableVertexAttribArray = nullptr;
PFN_bw_glDisableVertexAttribArray pGlDisableVertexAttribArray = nullptr;
PFN_bw_glVertexAttribPointer pGlVertexAttribPointer = nullptr;
PFN_bw_glBindBuffer pGlBindBuffer = nullptr;

std::wstring Utf8ToWide(const std::string& s) {
    if (s.empty()) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), nullptr, 0);
    if (n <= 0) return {};
    std::wstring w((size_t)n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), w.data(), n);
    return w;
}

std::string WideToUtf8(const std::wstring& w) {
    if (w.empty()) return {};
    const int n =
        WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    if (n <= 0) return {};
    std::string s((size_t)n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), s.data(), n, nullptr, nullptr);
    return s;
}

bool HasImageExt(const std::wstring& name) {
    const size_t dot = name.rfind(L'.');
    if (dot == std::wstring::npos) return false;
    std::wstring ext = name.substr(dot + 1);
    for (wchar_t& c : ext) c = (wchar_t)towlower(c);
    return ext == L"png" || ext == L"jpg" || ext == L"jpeg";
}

// Strips optional "01_" / "12_" numeric prefix for clean display titles.
std::string CleanDisplayName(const std::string& stem) {
    if (stem.size() > 3 && stem[0] >= '0' && stem[0] <= '9' && stem[1] >= '0' &&
        stem[1] <= '9' && (stem[2] == '_' || stem[2] == '-')) {
        return stem.substr(3);
    }
    return stem;
}

bool LoadRgbaWic(const std::string& utf8Path, std::vector<uint8_t>& outRgba, int& outW, int& outH) {
    const std::wstring wpath = Utf8ToWide(utf8Path);
    if (wpath.empty()) return false;

    const HRESULT hrInit = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    const bool didInit = SUCCEEDED(hrInit);

    bool ok = false;
    IWICImagingFactory* factory = nullptr;
    IWICBitmapDecoder* decoder = nullptr;
    IWICBitmapFrameDecode* frame = nullptr;
    IWICFormatConverter* conv = nullptr;

    if (SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                                   IID_PPV_ARGS(&factory))) &&
        SUCCEEDED(factory->CreateDecoderFromFilename(wpath.c_str(), nullptr, GENERIC_READ,
                                                     WICDecodeMetadataCacheOnDemand, &decoder)) &&
        SUCCEEDED(decoder->GetFrame(0, &frame)) &&
        SUCCEEDED(factory->CreateFormatConverter(&conv)) &&
        SUCCEEDED(conv->Initialize(frame, GUID_WICPixelFormat32bppRGBA, WICBitmapDitherTypeNone,
                                   nullptr, 0.0, WICBitmapPaletteTypeCustom))) {
        UINT w = 0, h = 0;
        if (SUCCEEDED(conv->GetSize(&w, &h)) && w > 0 && h > 0 && w <= 4096 && h <= 4096) {
            outRgba.resize((size_t)w * h * 4);
            if (SUCCEEDED(conv->CopyPixels(nullptr, w * 4, (UINT)outRgba.size(), outRgba.data()))) {
                outW = (int)w;
                outH = (int)h;
                ok = true;
            }
        }
    }
    if (conv) conv->Release();
    if (frame) frame->Release();
    if (decoder) decoder->Release();
    if (factory) factory->Release();
    if (didInit) CoUninitialize();
    return ok;
}

// Pass 1: Renders the 468-vertex 852-triangle canonical face mesh into meshFb_.
static const char* kMeshVertShader = R"(
    attribute vec2 position;
    attribute vec2 inputTextureCoordinate;
    varying vec2 vUv;
    void main() {
        gl_Position = vec4(position, 0.0, 1.0);
        vUv = inputTextureCoordinate;
    }
)";

static const char* kMeshFragShader = R"(
    varying vec2 vUv;
    uniform sampler2D inputImageTexture;
    void main() {
        gl_FragColor = texture2D(inputImageTexture, vUv);
    }
)";

static const char* kPassthroughFrag = R"(
    varying vec2 textureCoordinate;
    uniform sampler2D inputImageTexture;
    void main() {
        gl_FragColor = texture2D(inputImageTexture, textureCoordinate);
    }
)";

// Pass 2: Composites the GPU-rasterized AR UV mesh (inputImageTexture1) onto
// the live beauty frame (inputImageTexture) with a skin-aware cosmetic shader:
//   - Dark strokes (lashes, eyeliner, cat nose/whiskers, brows): rich natural ink
//   - Midtone pigments (eyeshadow, blush, contour, lip tint, freckles): soft-light + multiply
//   - Luminous highlights (pearl shimmer, glowing aegyo-sal, face glitter): screen lift
static const char* kCompositeFragShader = R"(
    varying vec2 textureCoordinate;
    uniform sampler2D inputImageTexture;
    uniform sampler2D inputImageTexture1;

    uniform float arActive;
    uniform float arWeight;

    float softLightCh(float b, float s) {
        return (s < 0.5)
            ? (b - (1.0 - 2.0 * s) * b * (1.0 - b))
            : (b + (2.0 * s - 1.0) * (sqrt(max(b, 0.0001)) - b));
    }

    vec3 softLight(vec3 b, vec3 s) {
        return vec3(softLightCh(b.r, s.r), softLightCh(b.g, s.g), softLightCh(b.b, s.b));
    }

    void main() {
        vec4 base = texture2D(inputImageTexture, textureCoordinate);
        if (arActive < 0.5 || arWeight < 0.005) {
            gl_FragColor = base;
            return;
        }
        vec4 fg = texture2D(inputImageTexture1, textureCoordinate);
        float a = clamp(fg.a * arWeight, 0.0, 1.0);
        if (a < 0.002) {
            gl_FragColor = base;
            return;
        }

        vec3 bg = base.rgb;
        vec3 col = fg.rgb;
        float fgLuma = dot(col, vec3(0.299, 0.587, 0.114));

        // 1. Midtone cosmetic blend (preserves skin micro-texture, pores & shadows)
        vec3 mulCol = bg * mix(vec3(1.0), col * 1.18, 0.72);
        vec3 slCol  = softLight(bg, col);
        vec3 midBlend = mix(mix(mulCol, slCol, 0.45), col, 0.34);

        // 2. Dark crisp strokes (false lashes, eyeliner, cat nose, whiskers, brows)
        float darkW = 1.0 - smoothstep(0.14, 0.34, fgLuma);
        vec3 darkBlend = mix(bg * mix(vec3(0.25), col * 1.6, 0.5), col, 0.72);

        // 3. Luminous shimmer / pearl / glitter highlights (aegyo-sal, nose highlight, stars)
        float hiW = smoothstep(0.74, 0.92, fgLuma);
        vec3 screenCol = 1.0 - (1.0 - bg) * (1.0 - col * 0.88);
        vec3 hiBlend = mix(screenCol, col, 0.35);

        vec3 blended = mix(midBlend, darkBlend, darkW);
        blended = mix(blended, hiBlend, hiW);

        vec3 outRgb = mix(bg, clamp(blended, 0.0, 1.0), a);
        gl_FragColor = vec4(outRgb, base.a);
    }
)";

}  // namespace

std::vector<ArEffectEntry> ScanArEffectsDir(const std::string& dirUtf8) {
    std::vector<ArEffectEntry> out;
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
        const std::wstring stemW = (dot != std::wstring::npos) ? fn.substr(0, dot) : fn;
        const std::string stem = WideToUtf8(stemW);
        // Skip any UV reference template accidentally dropped in the folder
        if (stem.find("UV_Template") != std::string::npos ||
            stem.find("参考模板") != std::string::npos) {
            continue;
        }
        ArEffectEntry e;
        e.sortKey = stem;
        e.name = CleanDisplayName(stem);
        e.fullPath = WideToUtf8(wdir + L"\\" + fn);
        out.push_back(std::move(e));
    } while (FindNextFileW(h, &fd));
    FindClose(h);

    std::sort(out.begin(), out.end(),
              [](const ArEffectEntry& a, const ArEffectEntry& b) { return a.sortKey < b.sortKey; });
    return out;
}

bool ArFaceMeshFilter::LoadGlFunctions() {
    if (glLoaded_) return true;
    HMODULE glMod = GetModuleHandleA("opengl32.dll");
    if (!glMod) glMod = LoadLibraryA("opengl32.dll");
    if (!glMod) return false;
    auto getGl = [&](const char* name) -> void* {
        void* p = (void*)wglGetProcAddress(name);
        if (!p || p == (void*)0x1 || p == (void*)0x2 || p == (void*)0x3 || p == (void*)-1) {
            p = (void*)GetProcAddress(glMod, name);
        }
        return p;
    };
    pGlClearColor = (PFN_bw_glClearColor)getGl("glClearColor");
    pGlClear = (PFN_bw_glClear)getGl("glClear");
    pGlDisable = (PFN_bw_glDisable)getGl("glDisable");
    pGlBindTexture = (PFN_bw_glBindTexture)getGl("glBindTexture");
    pGlDrawElements = (PFN_bw_glDrawElements)getGl("glDrawElements");
    pGlActiveTexture = (PFN_bw_glActiveTexture)getGl("glActiveTexture");
    pGlEnableVertexAttribArray =
        (PFN_bw_glEnableVertexAttribArray)getGl("glEnableVertexAttribArray");
    pGlDisableVertexAttribArray =
        (PFN_bw_glDisableVertexAttribArray)getGl("glDisableVertexAttribArray");
    pGlVertexAttribPointer = (PFN_bw_glVertexAttribPointer)getGl("glVertexAttribPointer");
    pGlBindBuffer = (PFN_bw_glBindBuffer)getGl("glBindBuffer");
    glLoaded_ = (pGlClearColor && pGlClear && pGlDisable && pGlBindTexture && pGlDrawElements &&
                 pGlActiveTexture && pGlEnableVertexAttribArray && pGlDisableVertexAttribArray &&
                 pGlVertexAttribPointer && pGlBindBuffer);
    return glLoaded_;
}

static gpupixel::TextureAttributes MakeMeshTexAttrs() {
    gpupixel::TextureAttributes a = {};
    a.minFilter = GL_LINEAR;
    a.magFilter = GL_LINEAR;
    a.wrapS = GL_CLAMP_TO_EDGE;
    a.wrapT = GL_CLAMP_TO_EDGE;
    a.internalFormat = GL_RGBA;
    a.format = GL_RGBA;
    a.type = GL_UNSIGNED_BYTE;
    return a;
}

bool ArFaceMeshFilter::EnsureMeshFramebuffer(int w, int h) {
    if (w <= 0 || h <= 0) return false;
    if (meshFb_ && meshFbW_ == w && meshFbH_ == h) return true;
    meshFb_.reset();
    meshFb_ = std::make_shared<gpupixel::GPUPixelFramebuffer>(w, h, false, MakeMeshTexAttrs());
    if (!meshFb_ || !meshFb_->HasFramebuffer()) {
        meshFb_.reset();
        meshFbW_ = meshFbH_ = 0;
        return false;
    }
    meshFbW_ = w;
    meshFbH_ = h;
    return true;
}

bool ArFaceMeshFilter::Init(const std::string& name) {
    bool ok = false;
    ndcVerts_.resize((size_t)kMpFaceVertexCount * 2, 0.0f);
    gpupixel::GPUPixelContext::GetInstance()->SyncRunWithContext([&] {
        if (!LoadGlFunctions()) {
            Logf("[ARMESH] wglGetProcAddress failed to load GL 2.0 entry points");
            return;
        }
        meshProgram_ =
            gpupixel::GPUPixelGLProgram::CreateWithShaderString(kMeshVertShader, kMeshFragShader);
        if (!meshProgram_) {
            Logf("[ARMESH] failed to compile 468-vertex mesh shader");
            return;
        }
        posAttr_ = meshProgram_->GetAttribLocation("position");
        uvAttr_ = meshProgram_->GetAttribLocation("inputTextureCoordinate");

        compositeFilter_ = gpupixel::Filter::CreateWithFragmentShaderString(kPassthroughFrag);
        if (!compositeFilter_ ||
            !compositeFilter_->InitWithFragmentShaderString(kCompositeFragShader, 2)) {
            compositeFilter_.reset();
            return;
        }
        compositeFilter_->SetFilterClassName(name);

        // 1x1 transparent dummy FBO bound to slot 1 whenever AR mesh is inactive
        dummyFb_ = std::make_shared<gpupixel::GPUPixelFramebuffer>(1, 1, false, MakeMeshTexAttrs());
        if (dummyFb_ && dummyFb_->HasFramebuffer()) {
            dummyFb_->Activate();
            pGlClearColor(0.0f, 0.0f, 0.0f, 0.0f);
            pGlClear(GL_COLOR_BUFFER_BIT);
            dummyFb_->Deactivate();
            ok = true;
        }
    });
    if (!ok) {
        Shutdown();
        return false;
    }
    Logf("[ARMESH] OpenGL 468-vertex 852-triangle AR UV mesh engine ready");
    return true;
}

void ArFaceMeshFilter::Shutdown() {
    auto cf = compositeFilter_;
    auto mf = meshFb_;
    auto df = dummyFb_;
    auto uv = uvImage_;
    compositeFilter_.reset();
    meshFb_.reset();
    dummyFb_.reset();
    uvImage_.reset();
    uvLoaded_ = false;
    loadedPath_.clear();
    meshFbW_ = meshFbH_ = 0;
    meshProgram_ = nullptr;  // managed/cached by GPUPixelGLProgram registry
    if (cf || mf || df || uv) {
        gpupixel::GPUPixelContext::GetInstance()->SyncRunWithContext([&] {
            cf.reset();
            mf.reset();
            df.reset();
            uv.reset();
        });
    }
}

void ArFaceMeshFilter::SetImageSize(int width, int height) {
    if (width > 0 && height > 0) {
        width_ = width;
        height_ = height;
    }
}

bool ArFaceMeshFilter::SetEffectFile(const std::string& utf8Path) {
    if (utf8Path == loadedPath_) return uvLoaded_;
    loadedPath_ = utf8Path;
    uvLoaded_ = false;
    if (utf8Path.empty()) {
        if (uvImage_) {
            auto old = uvImage_;
            uvImage_.reset();
            gpupixel::GPUPixelContext::GetInstance()->SyncRunWithContext([&] { old.reset(); });
        }
        return false;
    }

    std::vector<uint8_t> rgba;
    int w = 0, h = 0;
    if (!LoadRgbaWic(utf8Path, rgba, w, h)) {
        Logf("[ARMESH] failed to decode AR UV PNG: %s", utf8Path.c_str());
        return false;
    }
    auto img = gpupixel::SourceImage::CreateFromBuffer(w, h, 4, rgba.data());
    if (!img) return false;
    uvImage_ = img;
    uvLoaded_ = true;
    Logf("[ARMESH] loaded AR UV texture '%s' (%dx%d)", utf8Path.c_str(), w, h);
    return true;
}

void ArFaceMeshFilter::RenderMeshInput(const FaceLandmarks& lm, const TransformParams& xf,
                                       bool enabled) {
    if (!compositeFilter_ || !dummyFb_) return;

    const bool active = enabled && uvLoaded_ && uvImage_ && lm.valid && lm.weight > 0.01f &&
                        meshProgram_ != nullptr;

    if (active) {
        // Transform all 468 landmarks through active framing (mirror / zoom / pan / rot / 9:16)
        // into OpenGL NDC [-1, +1] matching GPUPixel's framebuffer orientation.
        const float aspect = (height_ > 0) ? ((float)width_ / (float)height_) : (16.0f / 9.0f);
        for (int i = 0; i < kMpFaceVertexCount; ++i) {
            float dx = lm.pts[(size_t)i * 2 + 0];
            float dy = lm.pts[(size_t)i * 2 + 1];
            TransformFilter::MapPointForward(xf, aspect, dx, dy);
            ndcVerts_[(size_t)i * 2 + 0] = dx * 2.0f - 1.0f;
            ndcVerts_[(size_t)i * 2 + 1] = dy * 2.0f - 1.0f;
        }
    }

    gpupixel::GPUPixelContext::GetInstance()->SyncRunWithContext([&] {
        auto* prog = compositeFilter_->GetGlProgram();
        if (!active) {
            compositeFilter_->SetInputFramebuffer(dummyFb_, gpupixel::NoRotation, 1);
            if (prog) {
                gpupixel::GPUPixelContext::GetInstance()->SetActiveGlProgram(prog);
                prog->SetUniformValue("arActive", 0.0f);
                prog->SetUniformValue("arWeight", 0.0f);
            }
            return;
        }

        // Rasterize at full output resolution (or 960x540 if huge — 852 tris at 1080p is <0.15ms!)
        const int rw = (width_ > 0) ? width_ : 1280;
        const int rh = (height_ > 0) ? height_ : 720;
        if (!EnsureMeshFramebuffer(rw, rh)) {
            compositeFilter_->SetInputFramebuffer(dummyFb_, gpupixel::NoRotation, 1);
            if (prog) {
                gpupixel::GPUPixelContext::GetInstance()->SetActiveGlProgram(prog);
                prog->SetUniformValue("arActive", 0.0f);
            }
            return;
        }

        auto uvFb = uvImage_->GetFramebuffer();
        if (!uvFb) {
            compositeFilter_->SetInputFramebuffer(dummyFb_, gpupixel::NoRotation, 1);
            return;
        }

        pGlBindBuffer(GL_ARRAY_BUFFER, 0);
        pGlBindBuffer(GL_ELEMENT_ARRAY_BUFFER, 0);

        meshFb_->Activate();
        pGlDisable(GL_DEPTH_TEST);
        pGlDisable(GL_CULL_FACE);
        pGlDisable(GL_BLEND);
        pGlClearColor(0.0f, 0.0f, 0.0f, 0.0f);
        pGlClear(GL_COLOR_BUFFER_BIT);

        gpupixel::GPUPixelContext::GetInstance()->SetActiveGlProgram(meshProgram_);
        pGlActiveTexture(GL_TEXTURE4);
        pGlBindTexture(GL_TEXTURE_2D, uvFb->GetTexture());
        meshProgram_->SetUniformValue("inputImageTexture", 4);

        pGlEnableVertexAttribArray(posAttr_);
        pGlVertexAttribPointer(posAttr_, 2, GL_FLOAT, GL_FALSE, 0, ndcVerts_.data());
        pGlEnableVertexAttribArray(uvAttr_);
        pGlVertexAttribPointer(uvAttr_, 2, GL_FLOAT, GL_FALSE, 0, &kMpFaceUV[0][0]);

        pGlDrawElements(GL_TRIANGLES, kMpFaceIndexCount, GL_UNSIGNED_SHORT, kMpFaceIndices);

        // Keep vertex attrib arrays enabled: GPUPixel's Filter::DoRender assumes
        // filter_position_attribute_ (enabled once in Init) stays enabled!
        pGlBindTexture(GL_TEXTURE_2D, 0);
        pGlActiveTexture(GL_TEXTURE0);
        meshFb_->Deactivate();

        compositeFilter_->SetInputFramebuffer(meshFb_, gpupixel::NoRotation, 1);
        if (prog) {
            gpupixel::GPUPixelContext::GetInstance()->SetActiveGlProgram(prog);
            prog->SetUniformValue("arActive", 1.0f);
            prog->SetUniformValue("arWeight", std::clamp(lm.weight, 0.0f, 1.0f));
        }
    });
}
