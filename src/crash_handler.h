#pragma once
// Installs a dbghelp-based stack printer for unhandled exceptions; output goes
// to logs\crash.txt next to the exe and to stdout.
void InstallCrashHandler();
