#pragma once

#include <cstdint>
#include <vector>

namespace so2::hitsound_assets {

// Style IDs are stable so persisted settings continue to select the same sound.
inline constexpr int kStyleCount = 5;
const char* style_name(int style) noexcept;

// Returns a complete PCM WAV in memory for PlaySoundA(..., SND_MEMORY).
// Invalid styles fall back to the supplied hit.wav. Volume is clamped to 0..1.
std::vector<std::uint8_t> make_wav(int style, float volume);

} // namespace so2::hitsound_assets
