#pragma once
#include "imgui.h"

namespace so2::plutonium {
// Skeet-style menu shell from the user-provided asds.rar reference. Gameplay
// controls remain bound to this project's Config through the functions below.
void initialize(); // Call once for each ImGui context, before the first frame.
void apply_theme(const float* accent);
ImFont* esp_font();
ImFont* pixel_font();
bool begin(bool* open, int& page, const float* accent);
void end();
void next_column();
void next_group();
bool toggle(const char* label, bool* value);
bool slider_float(const char* label, float* value, float lo, float hi,
                  const char* format = "%.1f");
bool slider_int(const char* label, int* value, int lo, int hi,
                const char* format = "%d");
bool input_int(const char* label, int* value, int lo, int hi);
bool combo(const char* label, int* value, const char* const* names, int count);
bool combo(const char* label, int* value, const char* names);
bool begin_combo(const char* label, const char* preview);
void end_combo();
bool button(const char* label, ImVec2 size = ImVec2(0, 0));
bool color_edit(const char* label, float* color, bool alpha = true);
}
