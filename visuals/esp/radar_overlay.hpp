#pragma once

#include "imgui.h"
#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdio>

namespace so2::radar_overlay {

// World X/Z deltas after the caller's camera rotation and team filtering.
struct Point {
    float dx = 0.f;
    float dz = 0.f;
    ImU32 color = IM_COL32(255, 90, 90, 240);
};

struct Settings {
    float x = 40.f, y = 40.f; // top-left corner in host pixels
    float size = 180.f;
    float range = 80.f;
    int style = 0;            // round, square, directional arrows
    ImU32 self_color = IM_COL32(160, 255, 120, 255);
};

inline void draw(ImDrawList* list, const Settings& settings,
                 const Point* points, std::size_t count) {
    if (!list || (!points && count) || !std::isfinite(settings.x) ||
        !std::isfinite(settings.y) || !std::isfinite(settings.size) ||
        !std::isfinite(settings.range) || settings.range <= 0.f) return;
    const float size = std::clamp(settings.size, 80.f, 500.f);
    const float range = std::clamp(settings.range, 1.f, 1000.f);
    const float radius = size * .5f;
    const ImVec2 top{settings.x, settings.y};
    const ImVec2 bottom{top.x + size, top.y + size};
    const ImVec2 center{top.x + radius, top.y + radius};
    const int style = std::clamp(settings.style, 0, 2);

    if (style == 0) {
        list->AddCircleFilled(center, radius, IM_COL32(10, 12, 18, 210), 64);
        list->AddCircle(center, radius, IM_COL32(60, 65, 85, 220), 64, 1.4f);
        list->AddCircle(center, radius * .33f, IM_COL32(255, 255, 255, 14), 48);
        list->AddCircle(center, radius * .66f, IM_COL32(255, 255, 255, 14), 48);
        list->AddLine({center.x, top.y + 5.f}, {center.x, bottom.y - 5.f},
                      IM_COL32(255, 255, 255, 12));
        list->AddLine({top.x + 5.f, center.y}, {bottom.x - 5.f, center.y},
                      IM_COL32(255, 255, 255, 12));
    } else {
        const ImU32 edge = style == 1 ? IM_COL32(60, 65, 85, 220)
                                        : IM_COL32(40, 200, 120, 140);
        list->AddRectFilled(top, bottom, IM_COL32(10, 12, 18, 210), 6.f);
        list->AddRect(top, bottom, edge, 6.f, 0, 1.4f);
        for (int quarter = 1; quarter < 4; ++quarter) {
            const float x = top.x + size * quarter * .25f;
            const float y = top.y + size * quarter * .25f;
            list->AddLine({x, top.y}, {x, bottom.y}, IM_COL32(255, 255, 255, 9));
            list->AddLine({top.x, y}, {bottom.x, y}, IM_COL32(255, 255, 255, 9));
        }
        list->AddCircle(center, radius * .66f,
                        style == 1 ? IM_COL32(255, 255, 255, 12)
                                   : IM_COL32(40, 200, 120, 30), 48);
    }

    list->PushClipRect(top, bottom, true);
    for (std::size_t i = 0; i < std::min(count, std::size_t{64}); ++i) {
        const Point& point = points[i];
        if (!std::isfinite(point.dx) || !std::isfinite(point.dz)) continue;
        const float distance = std::hypot(point.dx, point.dz);
        if (distance < .1f || distance > range) continue;
        float x = center.x + point.dx / range * radius;
        float y = center.y - point.dz / range * radius;
        const float delta_x = x - center.x, delta_y = y - center.y;
        const float distance_px = std::hypot(delta_x, delta_y);
        const float rim = radius - 6.f;
        if (distance_px > rim) {
            const float scale = rim / distance_px;
            x = center.x + delta_x * scale;
            y = center.y + delta_y * scale;
        }
        ImVec4 rgb = ImGui::ColorConvertU32ToFloat4(point.color);
        const ImU32 glow = IM_COL32(int(rgb.x * 255.f), int(rgb.y * 255.f),
                                    int(rgb.z * 255.f), 50);
        if (style == 0) {
            list->AddCircleFilled({x, y}, 6.f, glow, 12);
            list->AddCircleFilled({x, y}, 4.5f, IM_COL32(0, 0, 0, 170), 12);
            list->AddCircleFilled({x, y}, 3.2f, point.color, 12);
        } else if (style == 1) {
            list->AddQuadFilled({x, y - 4.f}, {x + 4.f, y},
                                {x, y + 4.f}, {x - 4.f, y}, point.color);
            list->AddQuad({x, y - 4.5f}, {x + 4.5f, y},
                          {x, y + 4.5f}, {x - 4.5f, y},
                          IM_COL32(0, 0, 0, 130), 1.f);
        } else {
            const float angle = std::atan2(delta_y, delta_x);
            const float head = 5.5f;
            const ImVec2 tip{x + std::cos(angle) * head * 1.2f,
                             y + std::sin(angle) * head * 1.2f};
            const ImVec2 left{x + std::cos(angle + 2.4f) * head,
                              y + std::sin(angle + 2.4f) * head};
            const ImVec2 right{x + std::cos(angle - 2.4f) * head,
                               y + std::sin(angle - 2.4f) * head};
            list->AddTriangleFilled(tip, left, right, glow);
            list->AddTriangleFilled(tip, left, right, point.color);
            list->AddTriangle(tip, left, right, IM_COL32(0, 0, 0, 120));
        }
    }
    list->PopClipRect();

    if (style == 0) {
        list->AddTriangleFilled({center.x, center.y - 6.f},
                                {center.x - 4.f, center.y + 4.f},
                                {center.x + 4.f, center.y + 4.f},
                                settings.self_color);
        list->AddCircle(center, 8.f, IM_COL32(255, 255, 255, 45), 16);
    } else if (style == 1) {
        list->AddQuadFilled({center.x, center.y - 6.f},
                            {center.x + 6.f, center.y},
                            {center.x, center.y + 6.f},
                            {center.x - 6.f, center.y}, settings.self_color);
        char label[16]{};
        std::snprintf(label, sizeof(label), "%dm", int(range * .66f));
        const ImVec2 text_size = ImGui::CalcTextSize(label);
        list->AddText({center.x - text_size.x * .5f,
                       center.y - radius * .66f - text_size.y},
                      IM_COL32(255, 255, 255, 90), label);
    } else {
        list->AddCircleFilled(center, 4.f, settings.self_color, 16);
        list->AddCircle(center, 5.5f, IM_COL32(255, 255, 255, 75), 16);
        list->AddLine({center.x - 3.f, center.y},
                      {center.x + 3.f, center.y}, IM_COL32(0, 0, 0, 180));
        list->AddLine({center.x, center.y - 3.f},
                      {center.x, center.y + 3.f}, IM_COL32(0, 0, 0, 180));
    }
}

} // namespace so2::radar_overlay
