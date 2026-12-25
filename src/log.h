// ------------------------------------------------------------------
// log.h - bounded local file logger (also mirrors to stdout)
// ------------------------------------------------------------------
#pragma once

#include <string>

// UTF-8 path. LogClose drains pending output; normal exit does so as well.
void LogOpen(const std::string& directoryUtf8);
void LogClose();
void Logf(const char* fmt, ...);

// Call once per ~1 s reporting window, before its first performance line.
// Stable windows are sampled; an anomaly backfills up to ten windows and
// retains the next ten. Without this call all performance lines pass through.
void LogPerformanceWindow(bool abnormal);

// Call once after LogOpen to log the build/environment and seed the CPU baseline.
void LogRuntimeInfo();
// Call periodically (~15 s). CPU is this process's share of total machine capacity.
void LogResourceUsage();