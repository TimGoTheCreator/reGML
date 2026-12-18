#pragma once
// regml-dsi.fontpack: every font of the game at its original size, as 4-bit coverage, and the
// dialogue portraits (sprites named spr_face*) and menu cursor hearts, so the DSi can draw dialogue
// and menus sharp on its lower screen (the top screen shows the game shrunk to 80%).
//
//   header   8-byte magic, u32 font count, u32 offset of the face table (0: none)
//   table    u32 per font: offset of its block, 0 when the font has no usable glyphs
//   block    u16 glyph count, u16 0, then 12 bytes per glyph:
//            u8 character, u8 width, u8 height, u8 0, i16 shift, i16 offset, u32 data offset
//   data     per glyph, height rows of (width + 1) / 2 bytes; the low nibble is the left pixel
//   faces    u32 sprite count, then 16 bytes per sprite:
//            u32 sprite index, i16 origin x, i16 origin y, u16 frame count, u8 kind (0 portrait,
//            1 menu icon), u8 0, u32 frames offset
//   frames   12 bytes per frame: i16 x, i16 y (where the image sits in the sprite), u16 width,
//            u16 height, u32 data offset; data is width x height RGB555, bit 15 set where opaque
// All numbers are little-endian; offsets count from the start of the file.
#include <array>
#include <cstddef>
#include <cstdint>

namespace regml {

inline constexpr std::array<char, 8> dsi_fontpack_magic{'R', 'D', 'S', 'F', '2', '\0', '\0', '\0'};
inline constexpr std::size_t dsi_fontpack_header_bytes = 16;
inline constexpr std::size_t dsi_fontpack_face_bytes = 16;
inline constexpr std::size_t dsi_fontpack_frame_bytes = 12;
inline constexpr std::size_t dsi_fontpack_glyph_bytes = 12;

} // namespace regml
