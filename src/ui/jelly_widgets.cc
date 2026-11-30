// ------------------------------------------------------------------
// jelly_widgets.cc
// ------------------------------------------------------------------
#include "ui/jelly_widgets.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <unordered_map>

namespace {

// Hover / press animation, keyed by ImGuiID, eased towards the target each frame.
struct AnimState {
    float hover = 0.0f;
    float press = 0.0f;
};
std::unordered_map<ImGuiID, AnimState>& AnimTable() {
    static std::unordered_map<ImGuiID, AnimState> t;
    return t;
}

float Ease(float cur, float target, float dt, float speed = 14.0f) {
    const float k = 1.0f - std::exp(-speed * dt);
    return cur + (target - cur) * k;
}

void DrawPillBackdrop(ImDrawList* dl, ImVec2 mn, ImVec2 mx, float rounding, const ImVec4& top,
                      const ImVec4& bottom, const ImVec4& shadowHue, float alpha) {
    JellyShadow(dl, mn, mx, rounding, shadowHue, 2.0f, 3.0f, 0.10f * alpha);
    dl->AddRectFilledMultiColor(mn, mx, JellyU32(top), JellyU32(top), JellyU32(bottom),
                                JellyU32(bottom));
    // rounded corners: repaint the shape with a rounded path over the gradient
    dl->AddRectFilled(mn, mx, JellyU32(top, 0.0f), rounding);
    JellyGloss(dl, mn, ImVec2(mx.x, (mn.y + mx.y) * 0.5f), rounding);
}

void DrawRailIcon(ImDrawList* dl, ImVec2 c, float r, int icon, ImU32 col) {
    const float th = std::max(1.5f, r * 0.14f);
    switch (icon) {
        case 0: {  // sparkle
            dl->AddLine(ImVec2(c.x, c.y - r), ImVec2(c.x, c.y + r), col, th);
            dl->AddLine(ImVec2(c.x - r, c.y), ImVec2(c.x + r, c.y), col, th);
            dl->AddLine(ImVec2(c.x - r * 0.6f, c.y - r * 0.6f), ImVec2(c.x + r * 0.6f, c.y + r * 0.6f), col, th * 0.8f);
            dl->AddLine(ImVec2(c.x - r * 0.6f, c.y + r * 0.6f), ImVec2(c.x + r * 0.6f, c.y - r * 0.6f), col, th * 0.8f);
            break;
        }
        case 1: {  // camera
            dl->AddRect(ImVec2(c.x - r, c.y - r * 0.65f), ImVec2(c.x + r, c.y + r * 0.7f), col, r * 0.3f, 0, th);
            dl->AddCircle(c, r * 0.42f, col, 20, th);
            break;
        }
        case 2: {  // palette
            dl->AddCircle(c, r * 0.95f, col, 24, th);
            dl->AddCircleFilled(ImVec2(c.x - r * 0.35f, c.y - r * 0.25f), r * 0.14f, col);
            dl->AddCircleFilled(ImVec2(c.x + r * 0.1f, c.y - r * 0.45f), r * 0.14f, col);
            dl->AddCircleFilled(ImVec2(c.x + r * 0.42f, c.y + r * 0.05f), r * 0.14f, col);
            break;
        }
        case 3: {  // layers
            dl->AddTriangle(ImVec2(c.x, c.y - r), ImVec2(c.x + r, c.y), ImVec2(c.x - r, c.y), col, th);
            dl->AddTriangle(ImVec2(c.x, c.y - r * 0.15f), ImVec2(c.x + r, c.y + r * 0.85f),
                            ImVec2(c.x - r, c.y + r * 0.85f), col, th);
            break;
        }
        default: {  // knob / sliders
            dl->AddLine(ImVec2(c.x - r, c.y - r * 0.6f), ImVec2(c.x + r, c.y - r * 0.6f), col, th);
            dl->AddLine(ImVec2(c.x - r, c.y), ImVec2(c.x + r, c.y), col, th);
            dl->AddLine(ImVec2(c.x - r, c.y + r * 0.6f), ImVec2(c.x + r, c.y + r * 0.6f), col, th);
            dl->AddCircleFilled(ImVec2(c.x - r * 0.3f, c.y - r * 0.6f), r * 0.18f, col);
            dl->AddCircleFilled(ImVec2(c.x + r * 0.4f, c.y), r * 0.18f, col);
            dl->AddCircleFilled(ImVec2(c.x - r * 0.1f, c.y + r * 0.6f), r * 0.18f, col);
            break;
        }
    }
}

}  // namespace

bool JellySlider(const char* label, float* v, float vmin, float vmax, const char* fmt,
                 const JellyTheme& t) {
    const float labelW = 68.0f * t.s;
    const float valueW = 52.0f * t.s;
    const float h = 26.0f * t.s;
    const float avail = ImGui::GetContentRegionAvail().x;
    float trackW = std::max(60.0f * t.s, avail - labelW - valueW - 12.0f * t.s);
    // Cap the track so several sliders can share one row without the first
    // one eating the whole line width.
    if (trackW > 220.0f * t.s) trackW = 220.0f * t.s;
    const ImVec2 pos = ImGui::GetCursorScreenPos();
    ImGui::PushID(label);

    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted(label);
    // Place the hit area by absolute position. SameLine() offsets are measured
    // from the *window* start, so with several sliders on one row the second and
    // third track landed left of their own label and never received the mouse.
    ImGui::SetCursorScreenPos(ImVec2(pos.x + labelW, pos.y));
    ImGui::InvisibleButton("##track", ImVec2(trackW, h));
    const bool hovered = ImGui::IsItemHovered();
    const bool active = ImGui::IsItemActive();
    if (active) {
        const float mx = ImGui::GetIO().MousePos.x;
        float f = (mx - (pos.x + labelW)) / trackW;
        f = std::min(1.0f, std::max(0.0f, f));
        *v = vmin + (vmax - vmin) * f;
    }

    const ImGuiID id = ImGui::GetID("##anim");
    AnimState& a = AnimTable()[id];
    const float dt = ImGui::GetIO().DeltaTime;
    a.hover = Ease(a.hover, hovered ? 1.0f : 0.0f, dt);
    a.press = Ease(a.press, active ? 1.0f : 0.0f, dt);

    ImDrawList* dl = ImGui::GetWindowDrawList();
    const float cy = pos.y + h * 0.5f;
    const ImVec2 tmn(pos.x + labelW, cy - 4.0f * t.s);
    const ImVec2 tmx(pos.x + labelW + trackW, cy + 4.0f * t.s);
    const float rounding = 4.0f * t.s;

    // groove with a subtle inner shadow
    dl->AddRectFilled(tmn, tmx, JellyU32(ImVec4(0.85f, 0.88f, 0.93f, 1.0f)), rounding);
    dl->AddRectFilled(ImVec2(tmn.x, tmn.y), ImVec2(tmx.x, tmn.y + 1.0f * t.s),
                      JellyU32(ImVec4(0.78f, 0.82f, 0.88f, 1.0f)), rounding);

    const float frac = (vmax != vmin) ? (*v - vmin) / (vmax - vmin) : 0.0f;
    const float fillW = trackW * std::min(1.0f, std::max(0.0f, frac));
    if (fillW > 1.0f) {
        const ImVec2 fmn = tmn;
        const ImVec2 fmx(tmn.x + fillW, tmx.y);
        dl->AddRectFilledMultiColor(fmn, fmx, JellyU32(t.blueA), JellyU32(t.blueA),
                                    JellyU32(t.blueB), JellyU32(t.blueB));
        JellyGloss(dl, fmn, ImVec2(fmx.x, fmn.y + 4.0f * t.s), rounding);
    }

    // knob
    const float kr = (7.0f + 1.6f * a.hover + 1.0f * a.press) * t.s;
    const ImVec2 kc(tmn.x + fillW, cy);
    dl->AddCircleFilled(ImVec2(kc.x, kc.y + 1.5f * t.s), kr + 1.5f * t.s,
                        JellyU32(ImVec4(0.55f, 0.72f, 0.95f, 0.35f)), 28);
    dl->AddCircleFilled(kc, kr, JellyU32(ImVec4(1, 1, 1, 1)), 28);
    dl->AddCircle(kc, kr, JellyU32(ImVec4(0.80f, 0.86f, 0.94f, 1.0f)), 28, 1.0f * t.s);
    dl->AddCircleFilled(ImVec2(kc.x, kc.y - kr * 0.35f), kr * 0.45f,
                        JellyU32(ImVec4(1, 1, 1, 0.85f)), 20);

    char buf[64];
    snprintf(buf, sizeof(buf), fmt, *v);
    ImGui::SetCursorScreenPos(ImVec2(pos.x + labelW + trackW + 10.0f * t.s, pos.y));
    ImGui::AlignTextToFramePadding();
    ImGui::TextDisabled("%s", buf);

    ImGui::PopID();
    return active;
}

bool JellyButton(const char* label, JellyKind kind, const JellyTheme& t, const ImVec2& size) {
    const float h = (size.y > 0 ? size.y : 30.0f * t.s);
    const ImVec2 textSize = ImGui::CalcTextSize(label);
    const float w = size.x > 0 ? size.x : textSize.x + 26.0f * t.s;

    const ImVec2 pos = ImGui::GetCursorScreenPos();
    ImGui::PushID(label);
    const bool clicked = ImGui::InvisibleButton("##jb", ImVec2(w, h));
    const bool hovered = ImGui::IsItemHovered();
    const bool active = ImGui::IsItemActive();

    const ImGuiID id = ImGui::GetID("##anim");
    AnimState& a = AnimTable()[id];
    const float dt = ImGui::GetIO().DeltaTime;
    a.hover = Ease(a.hover, hovered ? 1.0f : 0.0f, dt);
    a.press = Ease(a.press, active ? 1.0f : 0.0f, dt);

    ImVec4 top(1, 1, 1, 0.92f), bottom(0.96f, 0.97f, 0.99f, 0.92f), hue(0.7f, 0.8f, 0.95f, 1);
    ImVec4 textCol = t.text;
    switch (kind) {
        case JellyKind::Blue: top = t.blueA; bottom = t.blueB; hue = t.blueA; textCol = ImVec4(1, 1, 1, 1); break;
        case JellyKind::Yellow: top = t.yellowA; bottom = t.yellowB; hue = t.yellowA; textCol = t.text; break;
        case JellyKind::Mint: top = t.mintA; bottom = t.mintB; hue = t.mintA; textCol = ImVec4(1, 1, 1, 1); break;
        default: break;
    }

    const float grow = 1.0f * a.hover - 1.5f * a.press;
    const ImVec2 mn(pos.x - grow, pos.y - grow);
    const ImVec2 mx(pos.x + w + grow, pos.y + h + grow);
    const float rounding = h * 0.5f;

    ImDrawList* dl = ImGui::GetWindowDrawList();
    DrawPillBackdrop(dl, mn, mx, rounding, top, bottom, hue, 1.0f);
    if (kind == JellyKind::Neutral) {
        dl->AddRect(mn, mx, JellyU32(t.cardBorder), rounding, 0, 1.0f * t.s);
    }
    dl->AddText(ImVec2(mn.x + (mx.x - mn.x - textSize.x) * 0.5f,
                       mn.y + (mx.y - mn.y - textSize.y) * 0.5f),
                JellyU32(textCol), label);

    ImGui::PopID();
    if (clicked) ImGui::SetCursorScreenPos(ImVec2(pos.x + w, pos.y));
    return clicked;
}

bool JellyPill(const char* label, bool active, const JellyTheme& t) {
    const ImVec2 textSize = ImGui::CalcTextSize(label);
    const float h = 28.0f * t.s;
    const float w = textSize.x + 24.0f * t.s;
    const ImVec2 pos = ImGui::GetCursorScreenPos();

    ImGui::PushID(label);
    const bool clicked = ImGui::InvisibleButton("##pill", ImVec2(w, h));
    const bool hovered = ImGui::IsItemHovered();
    const ImGuiID id = ImGui::GetID("##anim");
    AnimState& a = AnimTable()[id];
    const float dt = ImGui::GetIO().DeltaTime;
    a.hover = Ease(a.hover, hovered ? 1.0f : 0.0f, dt);

    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImVec2 mn(pos.x, pos.y);
    const ImVec2 mx(pos.x + w, pos.y + h);
    const float rounding = h * 0.5f;

    if (active) {
        // Solid fill: the gradient + gloss path made the selected pill read as
        // plain white at 100% zoom, so the active state draws flat.
        dl->AddRectFilled(mn, mx, JellyU32(ImVec4(t.blueB.x, t.blueB.y, t.blueB.z, 1.0f)), rounding);
        dl->AddRect(mn, mx, JellyU32(ImVec4(t.blueA.x, t.blueA.y, t.blueA.z, 1.0f)), rounding, 0, 1.0f * t.s);
        dl->AddText(ImVec2(mn.x + (w - textSize.x) * 0.5f, mn.y + (h - textSize.y) * 0.5f),
                    JellyU32(ImVec4(1, 1, 1, 1)), label);
    } else {
        const float lift = 1.0f * a.hover;
        const ImVec2 m2(mn.x - lift, mn.y - lift);
        const ImVec2 x2(mx.x + lift, mx.y + lift);
        dl->AddRectFilled(m2, x2, JellyU32(ImVec4(1, 1, 1, 0.80f + 0.15f * a.hover)), rounding);
        dl->AddRect(m2, x2, JellyU32(t.cardBorder), rounding, 0, 1.0f * t.s);
        dl->AddText(ImVec2(mn.x + (w - textSize.x) * 0.5f, mn.y + (h - textSize.y) * 0.5f),
                    JellyU32(t.text), label);
    }
    ImGui::PopID();
    if (clicked) ImGui::SetCursorScreenPos(ImVec2(pos.x + w, pos.y));
    return clicked;
}

bool JellyRailItem(const char* label, int icon, bool active, const JellyTheme& t) {
    const float w = 56.0f * t.s;
    const float h = 52.0f * t.s;
    const ImVec2 pos = ImGui::GetCursorScreenPos();
    ImGui::PushID(label);
    const bool clicked = ImGui::InvisibleButton("##rail", ImVec2(w, h));
    const bool hovered = ImGui::IsItemHovered();
    const ImGuiID id = ImGui::GetID("##anim");
    AnimState& a = AnimTable()[id];
    a.hover = Ease(a.hover, hovered ? 1.0f : 0.0f, ImGui::GetIO().DeltaTime);

    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImVec2 mn(pos.x, pos.y);
    const ImVec2 mx(pos.x + w, pos.y + h);
    const float rounding = 14.0f * t.s;

    if (active) {
        DrawPillBackdrop(dl, mn, mx, rounding, t.blueA, t.blueB, t.blueA, 1.0f);
    } else {
        dl->AddRectFilled(mn, mx, JellyU32(ImVec4(1, 1, 1, 0.55f + 0.3f * a.hover)), rounding);
        dl->AddRect(mn, mx, JellyU32(t.cardBorder), rounding, 0, 1.0f * t.s);
    }

    const ImU32 iconCol = active ? JellyU32(ImVec4(1, 1, 1, 1)) : JellyU32(t.text);
    DrawRailIcon(dl, ImVec2((mn.x + mx.x) * 0.5f, mn.y + 16.0f * t.s), 8.0f * t.s, icon, iconCol);

    const ImVec2 ts = ImGui::CalcTextSize(label);
    dl->AddText(ImVec2((mn.x + mx.x - ts.x) * 0.5f, mn.y + 28.0f * t.s),
                active ? JellyU32(ImVec4(1, 1, 1, 1)) : JellyU32(t.textDim), label);

    ImGui::PopID();
    if (clicked) ImGui::SetCursorScreenPos(ImVec2(pos.x + w, pos.y));
    return clicked;
}

void JellyCardBegin(const char* id, const JellyTheme& t, const ImVec2& size) {
    const ImVec2 pos = ImGui::GetCursorScreenPos();
    ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0, 0, 0, 0));
    ImGui::BeginChild(id, size, false, ImGuiWindowFlags_NoScrollbar);
    ImGui::SetCursorScreenPos(ImVec2(pos.x + 12.0f * t.s, pos.y + 10.0f * t.s));
}

void JellyCardEnd() {
    ImGui::EndChild();
    ImGui::PopStyleColor();
}

bool JellyHint(const char* text, const char* action, const JellyTheme& t) {
    const float h = 34.0f * t.s;
    const float w = ImGui::GetContentRegionAvail().x;
    const ImVec2 pos = ImGui::GetCursorScreenPos();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    dl->AddRectFilled(pos, ImVec2(pos.x + w, pos.y + h), JellyU32(ImVec4(t.amber.x, t.amber.y, t.amber.z, 0.16f)),
                      12.0f * t.s);
    dl->AddRect(pos, ImVec2(pos.x + w, pos.y + h), JellyU32(ImVec4(t.amber.x, t.amber.y, t.amber.z, 0.45f)),
                12.0f * t.s, 0, 1.0f * t.s);
    dl->AddText(ImVec2(pos.x + 12.0f * t.s, pos.y + (h - ImGui::GetTextLineHeight()) * 0.5f),
                JellyU32(t.text), text);

    bool clicked = false;
    if (action && *action) {
        const ImVec2 ts = ImGui::CalcTextSize(action);
        const float bw = ts.x + 20.0f * t.s;
        const float bh = 24.0f * t.s;
        const ImVec2 bp(pos.x + w - bw - 8.0f * t.s, pos.y + (h - bh) * 0.5f);
        ImGui::SetCursorScreenPos(bp);
        ImGui::PushID(action);
        clicked = ImGui::InvisibleButton("##hintbtn", ImVec2(bw, bh));
        const bool hov = ImGui::IsItemHovered();
        ImDrawList* d2 = ImGui::GetWindowDrawList();
        d2->AddRectFilled(bp, ImVec2(bp.x + bw, bp.y + bh),
                          JellyU32(hov ? t.mintA : t.mintB), bh * 0.5f);
        d2->AddText(ImVec2(bp.x + (bw - ts.x) * 0.5f, bp.y + (bh - ts.y) * 0.5f),
                    JellyU32(ImVec4(1, 1, 1, 1)), action);
        ImGui::PopID();
    }
    ImGui::SetCursorScreenPos(ImVec2(pos.x, pos.y + h + 6.0f * t.s));
    return clicked;
}
