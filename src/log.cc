#include "log.h"

#include "beauty_build_revision.h"

#include <windows.h>
#include <processsnapshot.h>
#include <psapi.h>

#include <chrono>
#include <condition_variable>
#include <cstdarg>
#include <cstdio>
#include <mutex>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

namespace {
constexpr ULONGLONG kFileLimit = 10ull * 1024 * 1024;
constexpr size_t kQueueLimit = 64 * 1024;
constexpr size_t kBatchSize = 16 * 1024;

std::string Timestamp() {
    SYSTEMTIME st;
    GetLocalTime(&st);
    char buf[64];
    sprintf_s(buf, "%04d-%02d-%02d %02d:%02d:%02d", st.wYear, st.wMonth, st.wDay,
              st.wHour, st.wMinute, st.wSecond);
    return buf;
}

// The writer alone owns the handle and byte count. Exclude other writers so
// the count stays exact without seeking or querying the filesystem per line.
class LogFile {
public:
    explicit LogFile(const std::wstring& directory) : path_(directory + L"\\beauty_vcam.log") {
        CreateDirectoryW(directory.c_str(), nullptr);
    }
    ~LogFile() { Close(); }

    // Consume only bytes actually written; keep the remainder for a later retry.
    bool Write(std::string& batch) {
        if (!Open()) return false;
        if (size_ + batch.size() > kFileLimit) {
            Close();  // Windows cannot rename our own non-delete-shared handle.
            if (!Rotate() || !Open() || size_ + batch.size() > kFileLimit) return false;
        }
        DWORD written = 0;
        const BOOL ok = WriteFile(file_, batch.data(), static_cast<DWORD>(batch.size()),
                                  &written, nullptr);
        batch.erase(0, written);
        if (!ok || !batch.empty()) {
            Close();  // Re-measure on retry, including any partial write.
            return false;
        }
        size_ += written;
        return true;
    }

private:
    bool Open() {
        if (file_ != INVALID_HANDLE_VALUE) return true;
        file_ = CreateFileW(path_.c_str(), GENERIC_READ | FILE_APPEND_DATA, FILE_SHARE_READ,
                            nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (file_ == INVALID_HANDLE_VALUE) return false;
        LARGE_INTEGER size;
        if (!GetFileSizeEx(file_, &size)) {
            Close();
            return false;
        }
        size_ = size.QuadPart;
        return true;
    }

    void Close() {
        if (file_ != INVALID_HANDLE_VALUE) CloseHandle(file_);
        file_ = INVALID_HANDLE_VALUE;
    }

    bool Rotate() const {
        // Three fixed slots, not a chain of destructive renames. A reader may
        // deny deletion of either file: leave both intact and retry later.
        std::wstring oldest;
        FILETIME oldestTime{};
        for (int i = 1; i <= 3; ++i) {
            const auto slot = path_ + L"." + std::to_wstring(i);
            WIN32_FILE_ATTRIBUTE_DATA data;
            if (!GetFileAttributesExW(slot.c_str(), GetFileExInfoStandard, &data)) {
                if (GetLastError() != ERROR_FILE_NOT_FOUND) return false;
                return MoveFileExW(path_.c_str(), slot.c_str(), 0) != FALSE;
            }
            if (oldest.empty() || CompareFileTime(&data.ftLastWriteTime, &oldestTime) < 0) {
                oldestTime = data.ftLastWriteTime;
                oldest = slot;
            }
        }
        return MoveFileExW(path_.c_str(), oldest.c_str(), MOVEFILE_REPLACE_EXISTING) != FALSE;
    }

    std::wstring path_;
    HANDLE file_ = INVALID_HANDLE_VALUE;
    ULONGLONG size_ = 0;
};

// Never wait for disk on a capture, rendering or UI thread. At most one bounded
// batch is in flight and one queued; discard excess lines rather than blocking.
class Logger {
public:
    ~Logger() { Close(); }

    void Open(const std::string& directory) {
        std::lock_guard<std::mutex> lifecycle(lifecycle_);
        if (worker_.joinable() || directory.empty()) return;
        const int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, directory.c_str(), -1,
                                          nullptr, 0);
        if (n <= 1) return;
        std::wstring wide(n, L'\0');
        if (!MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, directory.c_str(), -1,
                                 wide.data(), n)) return;
        wide.pop_back();
        std::lock_guard<std::mutex> lock(mutex_);
        pending_ = "\n===== session " + Timestamp() + " =====\n";
        dropped_ = 0;
        try {
            worker_ = std::thread(&Logger::Run, this, std::move(wide));
            active_ = true;
        } catch (const std::system_error&) {
            pending_.clear();  // stdout remains usable if a thread can't be started.
        }
    }

    void Close() {
        std::lock_guard<std::mutex> lifecycle(lifecycle_);
        if (!worker_.joinable()) return;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            active_ = false;
        }
        ready_.notify_one();
        worker_.join();
    }

    void Append(const char* msg) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!active_) return;
        const auto line = "[" + Timestamp() + "] " + msg + "\n";
        if (pending_.size() + line.size() > kQueueLimit) {
            ++dropped_;
            return;
        }
        pending_ += line;
        if (pending_.size() >= kBatchSize) ready_.notify_one();
    }

private:
    void Run(const std::wstring& directory) {
        LogFile file(directory);
        std::string batch;
        std::unique_lock<std::mutex> lock(mutex_);
        for (;;) {
            if (batch.empty()) {
                pending_.swap(batch);
                if (dropped_) batch += "[LOG] dropped_lines=" + std::to_string(dropped_) + "\n";
                dropped_ = 0;
            }
            lock.unlock();
            const bool ok = batch.empty() || file.Write(batch);
            lock.lock();
            if (!active_) {
                // Drain both the retry batch and any final queued messages, but
                // never wait for an external reader to release a locked file.
                if (!ok || pending_.empty()) return;
                continue;
            }
            // Don't hammer a locked/full disk even under sustained logging.
            ready_.wait_for(lock, std::chrono::seconds(ok ? 1 : 5), [this, ok] {
                return !active_ || (ok && pending_.size() >= kBatchSize);
            });
        }
    }

    std::mutex lifecycle_, mutex_;
    std::condition_variable ready_;
    std::thread worker_;
    bool active_ = false;
    std::string pending_;
    unsigned long long dropped_ = 0;
};

Logger g_logger;

std::string ProductVersion() {
    std::wstring exe(32768, L'\0');
    const DWORD n = GetModuleFileNameW(nullptr, exe.data(), static_cast<DWORD>(exe.size()));
    if (!n || n >= exe.size()) return "unknown";
    const DWORD size = GetFileVersionInfoSizeW(exe.c_str(), nullptr);
    if (!size) return "unknown";
    std::vector<BYTE> data(size);
    void* value = nullptr;
    UINT length = 0;
    if (!GetFileVersionInfoW(exe.c_str(), 0, size, data.data()) ||
        !VerQueryValueW(data.data(), L"\\", &value, &length) || length < sizeof(VS_FIXEDFILEINFO))
        return "unknown";
    const auto* info = static_cast<const VS_FIXEDFILEINFO*>(value);
    const DWORD hi = info->dwProductVersionMS, lo = info->dwProductVersionLS;
    char text[32];
    sprintf_s(text, "%d.%d.%d.%d", HIWORD(hi), LOWORD(hi), HIWORD(lo), LOWORD(lo));
    return text;
}

std::string WindowsVersion() {
    using RtlGetVersionFn = LONG(WINAPI*)(OSVERSIONINFOW*);
    const auto getVersion = reinterpret_cast<RtlGetVersionFn>(
        GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "RtlGetVersion"));
    OSVERSIONINFOW os{};
    os.dwOSVersionInfoSize = sizeof(os);
    if (!getVersion || getVersion(&os) != 0) return "unknown";
    char text[48];
    sprintf_s(text, "%lu.%lu.%lu", os.dwMajorVersion, os.dwMinorVersion, os.dwBuildNumber);
    return text;
}

ULONGLONG Ticks(FILETIME t) {
    return (static_cast<ULONGLONG>(t.dwHighDateTime) << 32) | t.dwLowDateTime;
}

std::string CpuPercent() {
    static std::mutex mutex;
    static ULONGLONG lastMs = 0, lastTicks = 0;
    std::lock_guard<std::mutex> lock(mutex);
    FILETIME created, exited, kernel, user;
    if (!GetProcessTimes(GetCurrentProcess(), &created, &exited, &kernel, &user)) return "n/a";
    const auto ms = GetTickCount64();
    const auto ticks = Ticks(kernel) + Ticks(user);
    const DWORD cores = GetActiveProcessorCount(ALL_PROCESSOR_GROUPS);
    char text[32] = "n/a";
    if (lastMs && ms > lastMs && ticks >= lastTicks && cores) {
        // GetProcessTimes is in 100 ns units, summed over all process threads.
        const double pct = (ticks - lastTicks) / (100.0 * (ms - lastMs) * cores);
        sprintf_s(text, "%.2f", pct);
    }
    lastMs = ms;
    lastTicks = ticks;
    return text;
}

std::string ThreadCount() {
    // Only this process, without memory cloning, thread contexts or a system-wide census.
    HPSS snapshot = nullptr;
    if (PssCaptureSnapshot(GetCurrentProcess(), PSS_CAPTURE_THREADS, 0, &snapshot) != ERROR_SUCCESS)
        return "n/a";
    PSS_THREAD_INFORMATION threads{};
    const auto status = PssQuerySnapshot(snapshot, PSS_QUERY_THREAD_INFORMATION, &threads,
                                         sizeof(threads));
    PssFreeSnapshot(GetCurrentProcess(), snapshot);
    return status == ERROR_SUCCESS ? std::to_string(threads.ThreadsCaptured) : "n/a";
}

std::string MiB(ULONGLONG bytes) {
    char text[32];
    sprintf_s(text, "%.1f", bytes / (1024.0 * 1024.0));
    return text;
}
}  // namespace

void LogOpen(const std::string& directoryUtf8) { g_logger.Open(directoryUtf8); }
void LogClose() { g_logger.Close(); }

void Logf(const char* fmt, ...) {
    char msg[2048];
    va_list args;
    va_start(args, fmt);
    vsnprintf_s(msg, sizeof(msg), _TRUNCATE, fmt, args);
    va_end(args);
    printf("%s\n", msg);
    g_logger.Append(msg);
}

void LogRuntimeInfo() {
    CpuPercent();  // Establish the baseline before the first periodic sample.
    MEMORYSTATUSEX mem{};
    mem.dwLength = sizeof(mem);
    const std::string ram = GlobalMemoryStatusEx(&mem) ? MiB(mem.ullTotalPhys) : "n/a";
    Logf("[APP] beauty_vcam v%s start commit=%s windows=%s logical_cpus=%lu ram_mib=%s threads=%s",
         ProductVersion().c_str(), BEAUTY_BUILD_REVISION, WindowsVersion().c_str(),
         GetActiveProcessorCount(ALL_PROCESSOR_GROUPS), ram.c_str(), ThreadCount().c_str());
}

void LogResourceUsage() {
    const HANDLE process = GetCurrentProcess();
    std::string ws = "n/a", privateWs = "n/a", privateBytes = "n/a";
#if defined(NTDDI_WIN10_NI) && NTDDI_VERSION >= NTDDI_WIN10_NI
    PROCESS_MEMORY_COUNTERS_EX2 extended{};
    if (GetProcessMemoryInfo(process, reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&extended),
                             sizeof(extended)) && extended.cb == sizeof(extended)) {
        ws = MiB(extended.WorkingSetSize);
        privateWs = MiB(extended.PrivateWorkingSetSize);
        privateBytes = std::to_string(extended.PrivateUsage);
    } else
#endif
    {
        // Older Windows/SDKs: private commit is not a substitute for private resident pages.
        PROCESS_MEMORY_COUNTERS_EX mem{};
        if (GetProcessMemoryInfo(process, reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&mem),
                                 sizeof(mem))) {
            ws = MiB(mem.WorkingSetSize);
            privateBytes = std::to_string(mem.PrivateUsage);
        }
    }
    DWORD handles = 0;
    const std::string count = GetProcessHandleCount(process, &handles) ? std::to_string(handles) : "n/a";
    Logf("[RES] cpu_pct=%s ws_mib=%s private_ws_mib=%s private_bytes=%s handles=%s threads=%s",
         CpuPercent().c_str(), ws.c_str(), privateWs.c_str(), privateBytes.c_str(), count.c_str(),
         ThreadCount().c_str());
}
