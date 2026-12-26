#include "mics/feedback/hitsound_assets.hpp"
#include "mics/feedback/hitsound_assets_data.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <utility>

namespace so2::hitsound_assets {
namespace {

constexpr std::uint32_t kRate = 22050;
constexpr std::size_t kWavHeaderSize = 44;

struct Sample {
    const char* base64;
    std::size_t size;
};

constexpr Sample kSamples[kStyleCount] = {
    {detail::hit_pcm_base64, detail::hit_pcm_size},
    {detail::hitmarker_pcm_base64, detail::hitmarker_pcm_size},
    {detail::nyaa_pcm_base64, detail::nyaa_pcm_size},
    {detail::critical_pcm_base64, detail::critical_pcm_size},
    {detail::foto_pcm_base64, detail::foto_pcm_size},
};

std::vector<std::uint8_t> decode_pcm(const Sample& sample) {
    std::vector<std::uint8_t> pcm;
    pcm.reserve(sample.size);
    std::uint32_t bits = 0;
    int count = 0;
    for (const char* p = sample.base64; *p && *p != '='; ++p) {
        const char c = *p;
        const int value = (c >= 'A' && c <= 'Z') ? c - 'A' :
                          (c >= 'a' && c <= 'z') ? c - 'a' + 26 :
                          (c >= '0' && c <= '9') ? c - '0' + 52 :
                          c == '+' ? 62 : c == '/' ? 63 : -1;
        if (value < 0) return {};
        bits = (bits << 6) | static_cast<std::uint32_t>(value);
        count += 6;
        if (count >= 8) {
            count -= 8;
            pcm.push_back(static_cast<std::uint8_t>(bits >> count));
        }
    }
    return pcm.size() == sample.size ? std::move(pcm) : std::vector<std::uint8_t>{};
}

const std::array<std::vector<std::uint8_t>, kStyleCount>& decoded_samples() {
    static const auto decoded = [] {
        std::array<std::vector<std::uint8_t>, kStyleCount> result{};
        for (std::size_t i = 0; i < result.size(); ++i)
            result[i] = decode_pcm(kSamples[i]);
        return result;
    }();
    return decoded;
}

void put_u16(std::uint8_t* bytes, std::uint16_t value) noexcept {
    bytes[0] = static_cast<std::uint8_t>(value);
    bytes[1] = static_cast<std::uint8_t>(value >> 8);
}

void put_u32(std::uint8_t* bytes, std::uint32_t value) noexcept {
    for (int i = 0; i < 4; ++i)
        bytes[i] = static_cast<std::uint8_t>(value >> (8 * i));
}

} // namespace

const char* style_name(int style) noexcept {
    switch (style) {
        case 0: return "Hit";
        case 1: return "Hitmarker 2";
        case 2: return "Nyaa";
        case 3: return "Critical";
        case 4: return "Foto";
        default: return "Hit";
    }
}

std::vector<std::uint8_t> make_wav(int style, float volume) {
    if (style < 0 || style >= kStyleCount) style = 0;
    const auto& pcm = decoded_samples()[style];
    if (pcm.empty()) return {};
    const float gain = std::isfinite(volume) ? std::clamp(volume, 0.0f, 1.0f) : 0.0f;

    std::vector<std::uint8_t> wav(kWavHeaderSize + pcm.size());
    auto* bytes = wav.data();
    std::memcpy(bytes + 0, "RIFF", 4);
    put_u32(bytes + 4, static_cast<std::uint32_t>(wav.size() - 8));
    std::memcpy(bytes + 8, "WAVEfmt ", 8);
    put_u32(bytes + 16, 16); // PCM fmt size
    put_u16(bytes + 20, 1);  // uncompressed PCM
    put_u16(bytes + 22, 1);  // mono
    put_u32(bytes + 24, kRate);
    put_u32(bytes + 28, kRate * 2);
    put_u16(bytes + 32, 2);  // block align
    put_u16(bytes + 34, 16); // bits per sample
    std::memcpy(bytes + 36, "data", 4);
    put_u32(bytes + 40, static_cast<std::uint32_t>(pcm.size()));

    auto* output = bytes + kWavHeaderSize;
    if (gain == 1.0f) {
        std::memcpy(output, pcm.data(), pcm.size());
    } else {
        for (std::size_t i = 0; i < pcm.size(); i += 2) {
            const std::uint16_t unsigned_value = static_cast<std::uint16_t>(pcm[i]) |
                (static_cast<std::uint16_t>(pcm[i + 1]) << 8);
            const auto signed_value = static_cast<std::int16_t>(unsigned_value);
            const int scaled = std::clamp(static_cast<int>(std::lround(signed_value * gain)),
                                          -32768, 32767);
            put_u16(output + i, static_cast<std::uint16_t>(static_cast<std::int16_t>(scaled)));
        }
    }
    return wav;
}

} // namespace so2::hitsound_assets
