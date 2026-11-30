#include <windows.h>
#include <stdio.h>

static LONG WINAPI CrashHandler(EXCEPTION_POINTERS* ep) {
    HMODULE gp = GetModuleHandleA("gpupixel.dll");
    HMODULE ex = GetModuleHandleA(nullptr);
    void* frames[48];
    USHORT n = RtlCaptureStackBackTrace(0, 48, frames, nullptr);
    printf("\n[CRASH] code=0x%08lX addr=%p  gpupixel_base=%p exe_base=%p\n",
           (unsigned long)ep->ExceptionRecord->ExceptionCode,
           ep->ExceptionRecord->ExceptionAddress, (void*)gp, (void*)ex);
    for (USHORT i = 0; i < n; ++i) {
        uintptr_t a = (uintptr_t)frames[i];
        const char* mod = "other";
        uintptr_t off = a;
        if (gp && a >= (uintptr_t)gp && a < (uintptr_t)gp + 0x200000) { mod = "gpupixel"; off = a - (uintptr_t)gp; }
        else if (ex && a >= (uintptr_t)ex && a < (uintptr_t)ex + 0x200000) { mod = "exe"; off = a - (uintptr_t)ex; }
        printf("  #%02d %s+0x%llX\n", i, mod, (unsigned long long)off);
    }
    fflush(stdout);
    return EXCEPTION_EXECUTE_HANDLER;
}
// ------------------------------------------------------------------
// gpupixel_selftest.cc - minimal GPUPixel smoke test (no UI, no camera)
//
//   gpupixel_selftest.exe <resourceRoot> [image|raw]
//
// image : SourceImage (same path the official demo uses)
// raw   : SourceRawData (the path beauty_vcam uses)
// Prints the first pixel and a checksum so we can tell "black frame" from
// "correct frame" without looking at a window.
// ------------------------------------------------------------------
#include <gpupixel/gpupixel.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <vector>

int main(int argc, char** argv) {
    const char* root = (argc > 1) ? argv[1] : ".";
    const char* mode = (argc > 2) ? argv[2] : "image";

    SetUnhandledExceptionFilter(CrashHandler);
    gpupixel::GPUPixel::SetResourcePath(root);
    printf("[T] root=%s mode=%s\n", root, mode);
    fflush(stdout);

    auto sink = gpupixel::SinkRawData::Create();
    auto beauty = gpupixel::BeautyFaceFilter::Create();
    printf("[T] sinks created\n");
    fflush(stdout);

    if (_stricmp(mode, "raw") == 0) {
        auto src = gpupixel::SourceRawData::Create();
        printf("[T] explicit Init: %d\n", (int)src->Init());
        fflush(stdout);
        src->AddSink(beauty)->AddSink(sink);

        const int W = 640, H = 360;
        std::vector<uint8_t> bgra((size_t)W * H * 4);
        for (int y = 0; y < H; ++y) {
            for (int x = 0; x < W; ++x) {
                uint8_t* p = bgra.data() + ((size_t)y * W + x) * 4;
                p[0] = (uint8_t)(x * 255 / W);  // B
                p[1] = 128;                     // G
                p[2] = (uint8_t)(y * 255 / H);  // R
                p[3] = 255;
            }
        }
        printf("[T] raw source ready, feeding frame\n");
        fflush(stdout);
        src->ProcessData(bgra.data(), W, H, W * 4, gpupixel::GPUPIXEL_FRAME_TYPE_BGRA);
        printf("[T] ProcessData ok\n");
        fflush(stdout);
        src->Source::DoRender(true);
        printf("[T] DoRender ok\n");
        fflush(stdout);
    } else {
        char path[1024];
        sprintf_s(path, "%s\\bin\\demo.png", root);
        auto src = gpupixel::SourceImage::Create(path);
        if (!src) {
            printf("[T] cannot load %s\n", path);
            return 2;
        }
        src->AddSink(beauty)->AddSink(sink);
        printf("[T] image source ready\n");
        fflush(stdout);
        src->Render();
        printf("[T] Render ok\n");
        fflush(stdout);
    }

    const uint8_t* px = sink->GetRgbaBuffer();
    const int w = sink->GetWidth();
    const int h = sink->GetHeight();
    printf("[T] out=%dx%d buf=%p\n", w, h, (const void*)px);
    if (px && w > 0 && h > 0) {
        long long sum = 0;
        for (int i = 0; i < w * h * 4; i += 997) sum += px[i];
        printf("[T] first pixel RGBA = %u,%u,%u,%u  checksum=%lld\n", px[0], px[1], px[2], px[3], sum);
    }
    printf("[T] DONE\n");
    fflush(stdout);
    return 0;
}