// ------------------------------------------------------------------
// crash_handler.cc - print a symbolised call stack when we fault
//
// No debugger is installed on the build machine, so an unhandled exception
// gets walked with dbghelp and written to logs\crash.txt (and stdout). Frames
// inside modules without PDBs (gpupixel.dll) still show module+RVA, which is
// enough to tell which of our calls walks into the faulting code.
// ------------------------------------------------------------------
#include "crash_handler.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <dbghelp.h>

#include <cstdio>
#include <cstring>
#include <string>

namespace {

FILE* g_out = nullptr;

void Emit(const char* fmt, ...) {
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (g_out) {
        fputs(buf, g_out);
        fflush(g_out);
    }
    fputs(buf, stdout);
    fflush(stdout);
}

const char* BaseName(const char* path) {
    const char* s = strrchr(path, '\\');
    return s ? s + 1 : path;
}

LONG WINAPI Handler(EXCEPTION_POINTERS* ep) {
    static bool entered = false;
    if (entered) return EXCEPTION_EXECUTE_HANDLER;
    entered = true;

    char path[MAX_PATH] = {};
    GetModuleFileNameA(nullptr, path, MAX_PATH);
    std::string dir(path);
    const size_t slash = dir.find_last_of('\\');
    if (slash != std::string::npos) dir.resize(slash);
    const std::string logPath = dir + "\\logs\\crash.txt";
    g_out = nullptr;
    fopen_s(&g_out, logPath.c_str(), "a");

    Emit("\n==== crash %s ====\n", logPath.c_str());
    Emit("exception 0x%08lX at 0x%p\n", ep->ExceptionRecord->ExceptionCode,
         ep->ExceptionRecord->ExceptionAddress);

    HANDLE proc = GetCurrentProcess();
    SymSetOptions(SYMOPT_UNDNAME | SYMOPT_DEFERRED_LOADS | SYMOPT_LOAD_LINES);
    SymInitialize(proc, nullptr, TRUE);

    CONTEXT ctx = *ep->ContextRecord;
    STACKFRAME64 frame = {};
    frame.AddrPC.Offset = ctx.Rip;
    frame.AddrPC.Mode = AddrModeFlat;
    frame.AddrFrame.Offset = ctx.Rbp;
    frame.AddrFrame.Mode = AddrModeFlat;
    frame.AddrStack.Offset = ctx.Rsp;
    frame.AddrStack.Mode = AddrModeFlat;

    alignas(SYMBOL_INFO) char symBuf[sizeof(SYMBOL_INFO) + 512] = {};
    SYMBOL_INFO* sym = reinterpret_cast<SYMBOL_INFO*>(symBuf);
    sym->SizeOfStruct = sizeof(SYMBOL_INFO);
    sym->MaxNameLen = 511;

    for (int i = 0; i < 32; ++i) {
        if (!StackWalk64(IMAGE_FILE_MACHINE_AMD64, proc, GetCurrentThread(), &frame, &ctx, nullptr,
                         SymFunctionTableAccess64, SymGetModuleBase64, nullptr)) {
            break;
        }
        if (frame.AddrPC.Offset == 0) break;

        DWORD64 disp = 0;
        const DWORD64 addr = frame.AddrPC.Offset;
        if (SymFromAddr(proc, addr, &disp, sym)) {
            IMAGEHLP_LINE64 line = {};
            line.SizeOfStruct = sizeof(line);
            DWORD lineDisp = 0;
            if (SymGetLineFromAddr64(proc, addr, &lineDisp, &line)) {
                Emit("  #%02d %s+0x%llX (%s:%lu)\n", i, sym->Name,
                     (unsigned long long)disp, BaseName(line.FileName), line.LineNumber);
            } else {
                Emit("  #%02d %s+0x%llX\n", i, sym->Name, (unsigned long long)disp);
            }
        } else {
            IMAGEHLP_MODULE64 mod = {};
            mod.SizeOfStruct = sizeof(mod);
            if (SymGetModuleInfo64(proc, addr, &mod)) {
                Emit("  #%02d %s+0x%llX\n", i, mod.ModuleName,
                     (unsigned long long)(addr - mod.BaseOfImage));
            } else {
                Emit("  #%02d 0x%llX\n", i, (unsigned long long)addr);
            }
        }
    }

    SymCleanup(proc);
    Emit("==== end of crash ====\n");
    if (g_out) fclose(g_out);
    g_out = nullptr;
    return EXCEPTION_EXECUTE_HANDLER;
}

}  // namespace

void InstallCrashHandler() {
    SetUnhandledExceptionFilter(Handler);
}