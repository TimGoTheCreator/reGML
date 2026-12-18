#pragma once
// regml-dsi.sndpack: the game's sounds converted on a PC (regml pack-dsi) for the DSi sound hardware.
//
//   header   "RDSS1\0\0\0", u32 entry count, u32 name bytes
//   entries  24 bytes each: u32 sound index (or kDsiSndpackNoSound), u32 name offset (or kDsiSndpackNoName),
//            u32 sample rate, u32 samples, u32 data offset, u32 data bytes
//   names    lowercase file names without folder or extension, NUL-terminated
//   data     mono IMA-ADPCM in the DS hardware layout: a 4-byte header (s16 first sample, u8 step index,
//            u8 0), then 4-bit codes, low nibble first; padded to a multiple of 4 bytes
//
// Sounds in the SOND chunk are found by their index, external files (music streams) by name.
#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

namespace regml {

inline constexpr std::array<char, 8> dsi_sndpack_magic{'R', 'D', 'S', 'S', '1', '\0', '\0', '\0'};
inline constexpr std::size_t dsi_sndpack_header_bytes = 16;
inline constexpr std::size_t dsi_sndpack_entry_bytes = 24;
inline constexpr std::uint32_t kDsiSndpackNoSound = 0xFFFFFFFFu;
inline constexpr std::uint32_t kDsiSndpackNoName = 0xFFFFFFFFu;

struct DsiSndpackEntry {
    std::uint32_t sound = kDsiSndpackNoSound;
    std::uint32_t name = kDsiSndpackNoName;
    std::uint32_t rate = 0;
    std::uint32_t samples = 0;
    std::uint32_t data_offset = 0;
    std::uint32_t data_bytes = 0;
};

// The key a file is stored and looked up under: its name without folders or extension, lowercase.
inline std::string dsi_sndpack_key(std::string_view path) {
    const auto slash = path.find_last_of("/\\:");
    if (slash != std::string_view::npos)
        path.remove_prefix(slash + 1);
    const auto dot = path.find_last_of('.');
    if (dot != std::string_view::npos && dot > 0)
        path = path.substr(0, dot);
    std::string key(path);
    for (auto &c : key)
        if (c >= 'A' && c <= 'Z')
            c = static_cast<char>(c - 'A' + 'a');
    return key;
}

inline constexpr std::array<std::int16_t, 89> dsi_ima_steps{
    7,     8,     9,     10,    11,    12,    13,    14,    16,    17,    19,    21,    23,    25,    28,
    31,    34,    37,    41,    45,    50,    55,    60,    66,    73,    80,    88,    97,    107,   118,
    130,   143,   157,   173,   190,   209,   230,   253,   279,   307,   337,   371,   408,   449,   494,
    544,   598,   658,   724,   796,   876,   963,   1060,  1166,  1282,  1411,  1552,  1707,  1878,  2066,
    2272,  2499,  2749,  3024,  3327,  3660,  4026,  4428,  4871,  5358,  5894,  6484,  7132,  7845,  8630,
    9493,  10442, 11487, 12635, 13899, 15289, 16818, 18500, 20350, 22385, 24623, 27086, 29794, 32767};
inline constexpr std::array<std::int8_t, 8> dsi_ima_index_steps{-1, -1, -1, -1, 2, 4, 6, 8};

// One IMA-ADPCM decoder step exactly as the DS sound hardware does it (GBATEK): the sum of shifted
// steps, and the sample clamped to +-0x7FFF.
struct DsiImaState {
    int sample = 0;
    int index = 0;
    int decode(unsigned code) noexcept {
        const int step = dsi_ima_steps[static_cast<std::size_t>(index)];
        int diff = step >> 3;
        if (code & 1)
            diff += step >> 2;
        if (code & 2)
            diff += step >> 1;
        if (code & 4)
            diff += step;
        sample = (code & 8) ? std::max(sample - diff, -0x7FFF) : std::min(sample + diff, 0x7FFF);
        index = std::clamp(index + dsi_ima_index_steps[code & 7], 0, 88);
        return sample;
    }
};

} // namespace regml
