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
#include "core/gpupixel_framebuffer.h"

namespace glfast {

struct Procs {
    using PfnBindTexture = void(APIENTRY*)(unsigned int target, unsigned int texture);
    using PfnTexSubImage2D = void(APIENTRY*)(unsigned int target, int level, int xoffset,
                                             int yoffset, int width, int height,
                                             unsigned int format, unsigned int type,
                                             const void* pixels);
    using PfnReadPixels = void(APIENTRY*)(int x, int y, int width, int height,
                                          unsigned int format, unsigned int type, void* pixels);
    using PfnPixelStorei = void(APIENTRY*)(unsigned int pname, int param);

    PfnBindTexture bindTexture = nullptr;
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
        out.texSubImage2D =
            reinterpret_cast<Procs::PfnTexSubImage2D>(GetProcAddress(mod, "glTexSubImage2D"));
        out.readPixels =
            reinterpret_cast<Procs::PfnReadPixels>(GetProcAddress(mod, "glReadPixels"));
        out.pixelStorei =
            reinterpret_cast<Procs::PfnPixelStorei>(GetProcAddress(mod, "glPixelStorei"));
        out.ready = (out.bindTexture && out.texSubImage2D && out.readPixels && out.pixelStorei);
        return out;
    }();
    return p;
}

inline bool Ready() { return GetProcs().ready; }

// GL 1.1 standard constants (never conflict with glad / gl.h).
constexpr unsigned int kGlTexture2D = 0x0DE1u;
constexpr unsigned int kGlRgba = 0x1908u;
constexpr unsigned int kGlUnsignedByte = 0x1401u;
constexpr unsigned int kGlUnpackAlignment = 0x0CF5u;
constexpr unsigned int kGlPackAlignment = 0x0D05u;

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
