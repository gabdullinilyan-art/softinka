#pragma once

#include <d3d11.h>
#include "imgui.h"

// Embedded menu background from the reference archive. Call the backend init
// after its graphics context/device exists, then draw texture() with ImGui.
namespace skeet_background {

bool init_gl();
bool init_dx11(ID3D11Device* device);
ImTextureID texture();
ImTextureID texture_gl();
ImTextureID texture_dx11();
ImVec2 size();
void shutdown_gl();
void shutdown_dx11();

} // namespace skeet_background
