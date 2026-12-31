#pragma once
#include "imgui.h"
#include <stdio.h>

// Shared by the launcher, in-game roster and floating labels.
static float peer_ping(ImDrawList *dl, ImFont *font, ImVec2 p, float size, int ms, int alpha = 255) {
    if (!font) font = ImGui::GetFont();
    char label[24] = "--";
    if (ms >= 0) snprintf(label, sizeof label, "%d ms", ms);
    float width = 1.65f*size + font->CalcTextSizeA(size, FLT_MAX, 0, label).x;
    if (!dl) return width;
    ImU32 color = ms < 0 ? IM_COL32(182,194,206,alpha) : ms <= 70 ? IM_COL32(99,235,167,alpha)
                  : ms <= 150 ? IM_COL32(255,211,86,alpha) : IM_COL32(255,107,105,alpha);
    ImVec2 center(p.x + size*.61f, p.y + size*.85f);
    dl->AddCircleFilled(center, size*.11f, color, 10);
    for (int i = 1; i <= 2; ++i) {
        dl->PathArcTo(center, size*.34f*i, -2.46f, -0.68f, 12);
        dl->PathStroke(color, 0, size*.13f);
    }
    dl->AddText(font, size, ImVec2(p.x + 1.45f*size, p.y), color, label);
    return width;
}
