// ------------------------------------------------------------------
// jelly_widgets.h - hand-drawn "jelly" controls (no image assets).
// ------------------------------------------------------------------
#pragma once

#include "imgui.h"
#include "ui/ui_theme.h"

enum class JellyKind { Neutral, Blue, Yellow, Mint };

// Label on the left, rounded track, glossy knob, value capsule on the right.
bool JellySlider(const char* label, float* v, float vmin, float vmax, const char* fmt,
                 const JellyTheme& t);

// Capsule button with gradient + gloss + coloured shadow.
bool JellyButton(const char* label, JellyKind kind, const JellyTheme& t,
                 const ImVec2& size = ImVec2(0, 0));

// Toggle pill used for presets / mirror / "hold to compare".
bool JellyPill(const char* label, bool active, const JellyTheme& t);

// Vertical rail entry: vector icon + Chinese label, highlighted when active.
bool JellyRailItem(const char* label, int icon, bool active, const JellyTheme& t);

// Rounded milky card. Call JellyCardBegin/JellyCardEnd around the content.
void JellyCardBegin(const char* id, const JellyTheme& t, const ImVec2& size = ImVec2(0, 0));
void JellyCardEnd();

// Amber hint bar with an optional action button on the right.
bool JellyHint(const char* text, const char* action, const JellyTheme& t);
