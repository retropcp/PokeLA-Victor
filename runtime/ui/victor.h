#pragma once
#include "imgui.h"

// Two folded ridges framing the sun. All coordinates follow the UI scale.
static inline void victor_mark(ImDrawList *dl, ImVec2 origin, float size) {
    auto p = [&](float x, float y) { return ImVec2(origin.x + size * x / 32, origin.y + size * y / 32); };
    dl->AddCircleFilled(p(16, 8), size * 0.13f, IM_COL32(255, 205, 149, 255), 24);
    dl->AddQuadFilled(p(0, 5), p(9, 9), p(20, 24), p(16, 31), IM_COL32(255, 120, 107, 255));
    dl->AddQuadFilled(p(32, 5), p(23, 9), p(12, 24), p(16, 31), IM_COL32(255, 179, 129, 255));
}
