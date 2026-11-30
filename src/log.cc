// ------------------------------------------------------------------
// log.cc
// ------------------------------------------------------------------
#include "log.h"

#include <windows.h>

#include <cstdarg>
#include <cstdio>
#include <share.h>
#include <mutex>

namespace {
FILE* g_file = nullptr;
std::mutex g_mutex;

std::string Timestamp() {
    SYSTEMTIME st;
    GetLocalTime(&st);
    char buf[64];
    sprintf_s(buf, "%04d-%02d-%02d %02d:%02d:%02d", st.wYear, st.wMonth, st.wDay, st.wHour,
              st.wMinute, st.wSecond);
    return buf;
}
}  // namespace

void LogOpen(const std::string& directory) {
    std::lock_guard<std::mutex> lock(g_mutex);
    if (g_file) return;

    CreateDirectoryA(directory.c_str(), nullptr);
    const std::string path = directory + "\\beauty_vcam.log";
    // share for read so support staff can tail the log while running
    g_file = _fsopen(path.c_str(), "ab", _SH_DENYNO);
    if (g_file) {
        fprintf(g_file, "\n===== session %s =====\n", Timestamp().c_str());
        fflush(g_file);
    }
}

void LogClose() {
    std::lock_guard<std::mutex> lock(g_mutex);
    if (g_file) {
        fclose(g_file);
        g_file = nullptr;
    }
}

void Logf(const char* fmt, ...) {
    char msg[2048];
    va_list args;
    va_start(args, fmt);
    vsnprintf_s(msg, sizeof(msg), _TRUNCATE, fmt, args);
    va_end(args);

    printf("%s\n", msg);
    fflush(stdout);

    std::lock_guard<std::mutex> lock(g_mutex);
    if (g_file) {
        fprintf(g_file, "[%s] %s\n", Timestamp().c_str(), msg);
        fflush(g_file);
    }
}