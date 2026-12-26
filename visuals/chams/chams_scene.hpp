#pragma once

namespace so2::unity_chams {
// Decide while the old depth attachment is still bound. Color clears erase
// replayed materials; depth-only clears preserve their color but destroy the
// occlusion data needed for the hidden/visible passes.
enum class ClearAction { none, discard, flush };
inline unsigned clear_buffer_mask(unsigned buffer) {
    // glClearBuffer* takes GL_COLOR / GL_DEPTH / GL_STENCIL / GL_DEPTH_STENCIL.
    switch (buffer) {
    case 0x1800: return 0x00004000; // GL_COLOR -> GL_COLOR_BUFFER_BIT
    case 0x1801: return 0x00000100; // GL_DEPTH -> GL_DEPTH_BUFFER_BIT
    case 0x84F9: return 0x00000100; // GL_DEPTH_STENCIL (also clears stencil)
    default: return 0;
    }
}
inline ClearAction clear_action(unsigned mask, unsigned current_fbo, unsigned pending_fbo) {
    constexpr unsigned color_bit = 0x00004000; // GL_COLOR_BUFFER_BIT
    constexpr unsigned depth_bit = 0x00000100; // GL_DEPTH_BUFFER_BIT
    if (current_fbo != pending_fbo) return ClearAction::none;
    if (mask & color_bit) return ClearAction::discard;
    return (mask & depth_bit) ? ClearAction::flush : ClearAction::none;
}
}
