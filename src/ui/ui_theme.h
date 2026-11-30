// ------------------------------------------------------------------
// ui_theme.h - "jelly" light theme tokens + shared drawing helpers.
//
// All colours are specified as ImVec4 and converted at draw time. Sizes are
// multiplied by `s` (dpi/96) so 125% / 150% / 200% displays keep the same
// physical proportions.
// ------------------------------------------------------------------
#pragma once

#include "imgui.h"

struct JellyTheme {
    float s = 1.0f;  // dpi scale

    ImVec4 canvasTop{0.957f, 0.973f, 0.988f, 1.0f};     // #F4F8FC
    ImVec4 canvasBottom{0.906f, 0.937f, 0.973f, 1.0f};  // #E7EFF8
    ImVec4 card{1.0f, 1.0f, 1.0f, 0.90f};               // milky white
    ImVec4 cardBorder{0.863f, 0.902f, 0.949f, 1.0f};    // #DCE6F2
    ImVec4 text{0.118f, 0.161f, 0.231f, 1.0f};          // #1E293B
    ImVec4 textDim{0.392f, 0.455f, 0.545f, 1.0f};       // #64748B

    ImVec4 blueA{0.400f, 0.722f, 1.0f, 1.0f};  // #66B8FF
    ImVec4 blueB{0.184f, 0.545f, 1.0f, 1.0f};  // #2F8BFF
    ImVec4 yellowA{1.0f, 0.882f, 0.353f, 1.0f};  // #FFE15A
    ImVec4 yellowB{1.0f, 0.769f, 0.122f, 1.0f};  // #FFC41F
    ImVec4 mintA{0.290f, 0.871f, 0.502f, 1.0f};  // #4ADE80
    ImVec4 mintB{0.063f, 0.725f, 0.506f, 1.0f};  // #10B981
    ImVec4 amber{0.961f, 0.620f, 0.043f, 1.0f};
    ImVec4 danger{0.937f, 0.267f, 0.267f, 1.0f};

    // ---- minimal light palette (清颜相机 layout) ----
    ImVec4 white{1.0f, 1.0f, 1.0f, 1.0f};                 // #FFFFFF panels
    ImVec4 canvas{0.898f, 0.906f, 0.922f, 1.0f};          // #E5E7EB preview backdrop
    ImVec4 line{0.898f, 0.906f, 0.922f, 1.0f};            // #E5E7EB 1px separators
    ImVec4 ink{0.094f, 0.094f, 0.106f, 1.0f};             // #18181B primary text
    ImVec4 inkDim{0.420f, 0.447f, 0.502f, 1.0f};          // #6B7280 secondary text
    ImVec4 accent{1.0f, 0.831f, 0.149f, 1.0f};            // #FFD426 main button
    ImVec4 accentHover{0.961f, 0.769f, 0.0f, 1.0f};       // #F5C400 hover
    ImVec4 selBg{1.0f, 0.973f, 0.863f, 1.0f};             // #FFF8DC selected preset
    ImVec4 selBorder{0.961f, 0.839f, 0.420f, 1.0f};       // #F5D66B selected border
    ImVec4 tagBg{0.945f, 0.949f, 0.961f, 1.0f};           // #F1F2F5 tag / hover wash
    ImVec4 pillBg{0.961f, 0.965f, 0.973f, 1.0f};          // #F5F6F8 status pill
};

// Applies ImGuiStyle (rounding/padding/spacing) for the jelly look.
// NOTE: do not name a parameter "small" - rpcndr.h defines it as a char macro.
void ApplyJellyStyle(const JellyTheme& t, ImFont* bodyFont, ImFont* smallFont, ImFont* titleFont);

ImU32 JellyU32(const ImVec4& c, float alphaScale = 1.0f);

// Soft same-hue drop shadow: 3 rounded rects with decreasing alpha, offset down.
void JellyShadow(ImDrawList* dl, ImVec2 mn, ImVec2 mx, float rounding, const ImVec4& hue,
                 float spread, float dy, float alpha);

// Glass gloss: top half white gradient fading to transparent.
void JellyGloss(ImDrawList* dl, ImVec2 mn, ImVec2 mx, float rounding);

// Vertical gradient fill inside a rounded rect (imitated with a clip + multicolour).
void JellyGradient(ImDrawList* dl, ImVec2 mn, ImVec2 mx, float rounding, const ImVec4& top,
                   const ImVec4& bottom);
