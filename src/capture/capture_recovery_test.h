#pragma once

#include "capture/capture_recovery.h"

// Deterministic headless checks: only synthetic callback timing, counters and IDs.
inline bool CaptureRecoverySelfTest() {
    using Action = CaptureRecovery::Action;
    CaptureRecovery recovery;
    recovery.Reset(0);
    for (int i = 1; i <= 12; ++i) {
        // 1 fps with fresh callbacks is not a disconnect.
        if (recovery.Poll(i * 1000, i * 1000 - 900, i, true) != Action::None) return false;
    }
    if (recovery.Poll(14599, 11100, 12, true) != Action::None ||
        recovery.Poll(14600, 11100, 12, true) != Action::Standby ||
        recovery.Poll(74600, 11100, 12, true) != Action::None ||
        recovery.Poll(74601, 74600, 12, true) != Action::None ||
        recovery.Poll(74602, 70000, 13, true) != Action::None ||
        recovery.Poll(74603, 74603, 14, true) != Action::Resume ||
        recovery.Poll(74604, 74603, 14, true) != Action::None) return false;

    // Sleep with no callbacks, then an actual stop: one standby, delayed retry.
    if (recovery.Poll(140000, 74603, 14, true) != Action::Standby ||
        recovery.Poll(140010, 74603, 14, false) != Action::None ||
        recovery.Poll(140509, 74603, 14, false) != Action::None ||
        recovery.Poll(140510, 74603, 14, false) != Action::Retry) return false;
    double now = 140510;
    for (int ms : {2500, 5000, 10000, 20000, 20000}) {
        if (recovery.Failed(now) != ms) return false;
        for (int t = 500; t < ms; t += 500)
            if (recovery.Poll(now+t, 74603, 14, false) != Action::None) return false;
        now += ms;
        if (recovery.Poll(now, 74603, 14, false) != Action::Retry) return false;
    }
    recovery.Reset(now);
    if (recovery.Poll(now+60000, now+59950, 20, true) != Action::None ||
        recovery.Poll(now+60001, now+59950, 20, false) != Action::Standby) return false;

    const std::vector<std::string> names{"USB Camera Pro", "USB Camera", "usb camera "};
    const std::vector<std::string> ids{"dev-b", "dev-c", "dev-a"};
    return MatchCaptureDevice(names, "USB") == -1 &&
           MatchCaptureDevice(names, "usb camera") == -1 &&
           MatchCaptureDevice(names, "USB Camera", ids, "DEV-A") == 2 &&
           MatchCaptureDevice(names, "USB Camera", ids, "dev-b") == -1 &&
           MatchCaptureDevice({"USB Camera"}, "USB Camera", {"dev-d"}, "dev-a") == -1 &&
           !SameCaptureDevice({"USB Camera", "dev-a"}, {"USB Camera", "dev-d"}) &&
           !SameCaptureDevice({"USB Camera", ""}, {"USB Camera", ""});
}
