// ------------------------------------------------------------------
// precise_sleep.h - millisecond-accurate waiting for the render loop
//
// Sleep() is quantised to the system tick (15.6 ms by default), and even with
// timeBeginPeriod(1) Windows rounds plain Sleep() calls up under load. That is
// why the UI loop measured sleep=15 ms for a requested 8 ms, capping the
// preview at ~39 fps, and why the softcam sender occasionally spaced frames
// 46 ms apart - the consumer sees both as stutter.
//
// A waitable timer created with CREATE_WAITABLE_TIMER_HIGH_RESOLUTION (Win10
// 1803+) is not subject to that quantisation and needs no global state.
// ------------------------------------------------------------------
#pragma once

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <chrono>

namespace precise {

inline HANDLE HighResTimer() {
    thread_local HANDLE h = []() -> HANDLE {
        HANDLE t = CreateWaitableTimerExW(nullptr, nullptr,
                                          CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
                                          TIMER_ALL_ACCESS);
        if (!t) t = CreateWaitableTimerW(nullptr, FALSE, nullptr);  // fallback
        return t;
    }();
    return h;
}

// Sleeps roughly `ms` milliseconds (relative), falling back to Sleep().
inline void SleepMs(double ms) {
    if (ms <= 0.0) return;
    HANDLE t = HighResTimer();
    if (!t) {
        ::Sleep((DWORD)(ms + 0.5));
        return;
    }
    LARGE_INTEGER due;
    due.QuadPart = -(LONGLONG)(ms * 10000.0);  // 100 ns units, negative = relative
    if (!SetWaitableTimer(t, &due, 0, nullptr, nullptr, FALSE)) {
        ::Sleep((DWORD)(ms + 0.5));
        return;
    }
    WaitForSingleObject(t, (DWORD)(ms + 100.0));
}

// Sleeps until the given steady_clock deadline.
inline void SleepUntil(std::chrono::steady_clock::time_point deadline) {
    const auto now = std::chrono::steady_clock::now();
    if (now >= deadline) return;
    const double ms = std::chrono::duration<double, std::milli>(deadline - now).count();
    // Long waits in chunks so a Stop() can interrupt within ~50 ms.
    double left = ms;
    while (left > 50.0) {
        SleepMs(50.0);
        left -= 50.0;
    }
    SleepMs(left);
}

}  // namespace precise