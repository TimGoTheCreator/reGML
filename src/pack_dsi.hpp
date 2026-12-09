#pragma once
#include <array>
#include <cstdint>
#include <filesystem>

namespace regml {

inline constexpr std::array<char, 8> dsi_texpack_magic{'R', 'D', 'S', 'I', '1', '\0', '\0', '\0'};
inline constexpr std::array<char, 8> dsi_texpack_v2_magic{'R', 'D', 'S', 'I', '2', '\0', '\0', '\0'};
inline constexpr std::size_t dsi_texpack_header_bytes = 12;
inline constexpr std::size_t dsi_texpack_v2_header_bytes = 16;
inline constexpr std::size_t dsi_texpack_entry_bytes = 28;
inline constexpr std::size_t dsi_texpack_rect_bytes = 20;

struct DsiTexpackEntry {
    std::uint32_t orig_w = 0;
    std::uint32_t orig_h = 0;
    std::uint32_t scaled_w = 0;
    std::uint32_t scaled_h = 0;
    std::uint64_t data_offset = 0;
    std::uint32_t data_bytes = 0;
};

struct DsiTexpackRect {
    std::uint32_t page = 0;
    std::uint16_t rx = 0;
    std::uint16_t ry = 0;
    std::uint16_t rw = 0;
    std::uint16_t rh = 0;
    std::uint64_t data_offset = 0;
};

struct DsiPackSummary {
    std::uint32_t page_count = 0;
    std::uint64_t orig_rgba_bytes = 0;
    std::uint64_t packed_rgb5a1_bytes = 0;
    std::filesystem::path output_path;
};

DsiPackSummary pack_dsi(const std::filesystem::path &package_path,
                        const std::filesystem::path &out_dir,
                        double scale = 0.5,
                        std::uint32_t max_dim = 1024);

} // namespace regml
