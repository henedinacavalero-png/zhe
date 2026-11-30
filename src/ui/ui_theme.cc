// ------------------------------------------------------------------
// ui_theme.cc
// ------------------------------------------------------------------
#include "ui/ui_theme.h"


ImU32 JellyU32(const ImVec4& c, float alphaScale) {
    ImVec4 v = c;
    v.w *= alphaScale;
    return ImGui::GetColorU32(v);
}

void JellyShadow(ImDrawList* dl, ImVec2 mn, ImVec2 mx, float rounding, const ImVec4& hue,
                 float spread, float dy, float alpha) {
    // three layers, same hue, low alpha: reads as coloured light rather than dirt
    for (int i = 3; i >= 1; --i) {
        const float grow = spread * (float)i;
        const float a = alpha * (0.45f / (float)i);
        dl->AddRectFilled(ImVec2(mn.x - grow, mn.y - grow + dy), ImVec2(mx.x + grow, mx.y + grow + dy),
                          JellyU32(hue, a), rounding + grow);
    }
}

void JellyGradient(ImDrawList* dl, ImVec2 mn, ImVec2 mx, float rounding, const ImVec4& top,
                   const ImVec4& bottom) {
    dl->AddRectFilledMultiColor(mn, mx, JellyU32(top), JellyU32(top), JellyU32(bottom),
                                JellyU32(bottom));
    (void)rounding;  // corners are rounded by the caller's clip/path when needed
}

void JellyGloss(ImDrawList* dl, ImVec2 mn, ImVec2 mx, float rounding) {
    const float h = (mx.y - mn.y) * 0.5f;
    ImVec4 white(1.0f, 1.0f, 1.0f, 0.55f);
    ImVec4 clear(1.0f, 1.0f, 1.0f, 0.0f);
    dl->AddRectFilledMultiColor(mn, ImVec2(mx.x, mn.y + h), JellyU32(white), JellyU32(white),
                                JellyU32(clear), JellyU32(clear));
    (void)rounding;
}

void ApplyJellyStyle(const JellyTheme& t, ImFont* bodyFont, ImFont* smallFont, ImFont* titleFont) {
    ImGuiStyle& st = ImGui::GetStyle();
    st.WindowRounding = 0.0f;
    st.ChildRounding = 16.0f * t.s;
    st.FrameRounding = 18.0f * t.s;
    st.PopupRounding = 16.0f * t.s;
    st.GrabRounding = 8.0f * t.s;
    st.ScrollbarRounding = 10.0f * t.s;
    st.WindowBorderSize = 0.0f;
    st.FrameBorderSize = 0.0f;

    st.FramePadding = ImVec2(12.0f * t.s, 7.0f * t.s);
    st.ItemSpacing = ImVec2(10.0f * t.s, 9.0f * t.s);
    st.WindowPadding = ImVec2(16.0f * t.s, 14.0f * t.s);
    st.ScrollbarSize = 8.0f * t.s;
    st.GrabMinSize = 12.0f * t.s;

    ImVec4* c = st.Colors;
    c[ImGuiCol_Text] = t.text;
    c[ImGuiCol_TextDisabled] = t.textDim;
    c[ImGuiCol_WindowBg] = ImVec4(0, 0, 0, 0);
    c[ImGuiCol_ChildBg] = ImVec4(0, 0, 0, 0);
    c[ImGuiCol_PopupBg] = t.card;
    c[ImGuiCol_Border] = t.cardBorder;
    c[ImGuiCol_FrameBg] = ImVec4(1.0f, 1.0f, 1.0f, 0.75f);
    c[ImGuiCol_FrameBgHovered] = ImVec4(1.0f, 1.0f, 1.0f, 0.95f);
    c[ImGuiCol_FrameBgActive] = t.blueA;
    c[ImGuiCol_Button] = ImVec4(1.0f, 1.0f, 1.0f, 0.85f);
    c[ImGuiCol_ButtonHovered] = ImVec4(1.0f, 1.0f, 1.0f, 1.0f);
    c[ImGuiCol_ButtonActive] = t.blueA;
    c[ImGuiCol_SliderGrab] = t.blueB;
    c[ImGuiCol_SliderGrabActive] = t.blueA;
    c[ImGuiCol_CheckMark] = t.blueB;
    c[ImGuiCol_Separator] = t.cardBorder;
    c[ImGuiCol_Header] = ImVec4(t.blueA.x, t.blueA.y, t.blueA.z, 0.35f);
    c[ImGuiCol_HeaderHovered] = ImVec4(t.blueA.x, t.blueA.y, t.blueA.z, 0.55f);
    c[ImGuiCol_HeaderActive] = t.blueA;
    c[ImGuiCol_TextSelectedBg] = ImVec4(t.blueA.x, t.blueA.y, t.blueA.z, 0.35f);

    (void)bodyFont;
    (void)smallFont;
    (void)titleFont;
}
