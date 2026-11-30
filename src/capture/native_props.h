// ------------------------------------------------------------------
// native_props.h - open the camera driver's own property sheet.
//
// This is the same dialog Device Manager / "Cameras" settings shows: the
// driver decides which controls exist, so anything the vendor page offers
// (zoom, pan, exposure priority, driver-specific pages) is available without
// us re-implementing it.
// ------------------------------------------------------------------
#pragma once

#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <windows.h>

#include <atomic>

// Request flag shared between the UI (which cannot pause capture) and the main
// loop (which owns the capture object).
std::atomic<bool>& NativePropsRequested();

// The sheet itself is opened by tools\show_cam_props.exe in its own process:
// creating it in-process returned immediately while Media Foundation held the
// device, whereas the helper reliably shows the vendor page.
