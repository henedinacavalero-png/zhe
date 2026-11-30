// ------------------------------------------------------------------
// log.h - tiny append-only file logger (also mirrors to stdout)
// ------------------------------------------------------------------
#pragma once

#include <string>

void LogOpen(const std::string& directory);
void LogClose();
void Logf(const char* fmt, ...);