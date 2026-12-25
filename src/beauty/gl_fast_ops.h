// ------------------------------------------------------------------
// gl_fast_ops.h - Lightweight OpenGL 1.1 texture upload & FBO readback
//
// Loaded dynamically from Windows system opengl32.dll so beauty_vcam.exe
// can update persistent GPUPixel SourceImage textures in-place via
// glTexSubImage2D (avoiding SourceImage::CreateFromBuffer's per-frame
// 8.3 MB CPU image_bytes_ copy & glTexImage2D reallocation) and read
// directly from the last active filter's FBO (skipping SinkRawData's
// redundant fullscreen 1080p copy pass + extra thread dispatch).
//
// IMPORTANT: All helpers here MUST ONLY be invoked inside
// gpupixel::GPUPixelContext::GetInstance()->SyncRunWithContext(...)!
// ------------------------------------------------------------------
#pragma once

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <cstdint>
#include <memory>
#include "core/gpupixel_context.h"
#include "core/gpupixel_framebuffer.h"
#include "gpupixel/source/source.h"

namespace glfast {

struct Procs {
    using PfnBindTexture = void(APIENTRY*)(unsigned int target, unsigned int texture);
    using PfnTexImage2D = void(APIENTRY*)(unsigned int target, int level, int internalformat,
                                          int width, int height, int border,
                                          unsigned int format, unsigned int type,
                                          const void* pixels);
    using PfnTexSubImage2D = void(APIENTRY*)(unsigned int target, int level, int xoffset,
                                             int yoffset, int width, int height,
                                             unsigned int format, unsigned int type,
                                             const void* pixels);
    using PfnReadPixels = void(APIENTRY*)(int x, int y, int width, int height,
                                          unsigned int format, unsigned int type, void* pixels);
    using PfnPixelStorei = void(APIENTRY*)(unsigned int pname, int param);

    PfnBindTexture bindTexture = nullptr;
    PfnTexImage2D texImage2D = nullptr;
    PfnTexSubImage2D texSubImage2D = nullptr;
    PfnReadPixels readPixels = nullptr;
    PfnPixelStorei pixelStorei = nullptr;
    bool ready = false;
};

inline const Procs& GetProcs() {
    static const Procs p = []() {
        Procs out;
        HMODULE mod = GetModuleHandleA("opengl32.dll");
        if (!mod) mod = LoadLibraryA("opengl32.dll");
        if (!mod) return out;
        out.bindTexture =
            reinterpret_cast<Procs::PfnBindTexture>(GetProcAddress(mod, "glBindTexture"));
        out.texImage2D =
            reinterpret_cast<Procs::PfnTexImage2D>(GetProcAddress(mod, "glTexImage2D"));
        out.texSubImage2D =
            reinterpret_cast<Procs::PfnTexSubImage2D>(GetProcAddress(mod, "glTexSubImage2D"));
        out.readPixels =
            reinterpret_cast<Procs::PfnReadPixels>(GetProcAddress(mod, "glReadPixels"));
        out.pixelStorei =
            reinterpret_cast<Procs::PfnPixelStorei>(GetProcAddress(mod, "glPixelStorei"));
        out.ready = (out.bindTexture && out.texImage2D && out.texSubImage2D && out.readPixels &&
                     out.pixelStorei);
        return out;
    }();
    return p;
}

inline bool Ready() { return GetProcs().ready; }

// GL errors are sticky and there can be more than one. Drain a bounded batch
// on the context thread and keep the original code for stage diagnostics.
inline unsigned TakeError() {
    using Proc = unsigned(APIENTRY*)();
    static const auto get = reinterpret_cast<Proc>(
        GetProcAddress(GetModuleHandleW(L"opengl32.dll"), "glGetError"));
    if (!get) return 0xffffffffu;
    const unsigned first = get();
    if (first) for (int i = 0; i < 15 && get(); ++i) {}
    return first;
}

inline const char* DriverString(unsigned what) {
    using Proc = const unsigned char*(APIENTRY*)(unsigned);
    static const auto get = reinterpret_cast<Proc>(
        GetProcAddress(GetModuleHandleW(L"opengl32.dll"), "glGetString"));
    const auto* text = get ? get(what) : nullptr;
    return text ? reinterpret_cast<const char*>(text) : "unavailable";
}

// GL 1.1 standard constants (never conflict with glad / gl.h).
constexpr unsigned int kGlTexture2D = 0x0DE1u;
constexpr unsigned int kGlRgba = 0x1908u;
constexpr unsigned int kGlUnsignedByte = 0x1401u;
constexpr unsigned int kGlUnpackAlignment = 0x0CF5u;
constexpr unsigned int kGlPackAlignment = 0x0D05u;

// Creates a GPUPixel Source backed by a texture-only framebuffer with ZERO
// redundant CPU image_bytes_ copy (unlike SourceImage::CreateFromBuffer, which
// permanently keeps an extra 8.3 MB CPU copy per 1080p texture).
// MUST be called on the GPUPixel GL thread.
inline std::shared_ptr<gpupixel::Source> CreateTextureSourceOnGlThread(int w, int h,
                                                                       const uint8_t* rgba) {
    const Procs& p = GetProcs();
    if (!p.ready || w <= 0 || h <= 0 || !rgba) return nullptr;
    // Pass explicit TextureAttributes so we never import GPUPixelFramebuffer's
    // static data symbol (which breaks /DELAYLOAD:gpupixel.dll).
    const gpupixel::TextureAttributes attrs = {
        0x2601u, 0x2601u, 0x812Fu, 0x812Fu, 0x1908u, 0x1908u, 0x1401u};
    auto fb = gpupixel::GPUPixelContext::GetInstance()
                  ->GetFramebufferFactory()
                  ->CreateFramebuffer(w, h, true /* only_texture */, attrs);
    if (!fb || fb->GetTexture() == 0) return nullptr;
    p.pixelStorei(kGlUnpackAlignment, 4);
    p.bindTexture(kGlTexture2D, fb->GetTexture());
    p.texImage2D(kGlTexture2D, 0, kGlRgba, w, h, 0, kGlRgba, kGlUnsignedByte, rgba);
    p.bindTexture(kGlTexture2D, 0);
    auto src = std::make_shared<gpupixel::Source>();
    src->SetFramebuffer(fb);
    return src;
}

inline std::shared_ptr<gpupixel::Source> CreateTextureSource(int w, int h, const uint8_t* rgba) {
    std::shared_ptr<gpupixel::Source> src;
    gpupixel::GPUPixelContext::GetInstance()->SyncRunWithContext(
        [&] { src = CreateTextureSourceOnGlThread(w, h, rgba); });
    return src;
}

// Updates an existing RGBA8 2D texture in-place on the active GL context.
inline bool UploadRgbaSubImage(uint32_t texId, int w, int h, const uint8_t* rgba) {
    const Procs& p = GetProcs();
    if (!p.ready || texId == 0 || w <= 0 || h <= 0 || !rgba) return false;
    p.pixelStorei(kGlUnpackAlignment, 4);
    p.bindTexture(kGlTexture2D, texId);
    p.texSubImage2D(kGlTexture2D, 0, 0, 0, w, h, kGlRgba, kGlUnsignedByte, rgba);
    p.bindTexture(kGlTexture2D, 0);
    return true;
}

// Reads tightly packed RGBA8 pixels directly from a GPUPixelFramebuffer on the active GL context.
inline bool ReadFramebufferRgba(gpupixel::GPUPixelFramebuffer* fb, int w, int h, uint8_t* dst) {
    const Procs& p = GetProcs();
    if (!p.ready || !fb || !fb->HasFramebuffer() || !dst) return false;
    if (fb->GetWidth() != w || fb->GetHeight() != h) return false;
    fb->Activate();
    p.pixelStorei(kGlPackAlignment, 4);
    p.readPixels(0, 0, w, h, kGlRgba, kGlUnsignedByte, dst);
    fb->Deactivate();
    return true;
}

}  // namespace glfast
