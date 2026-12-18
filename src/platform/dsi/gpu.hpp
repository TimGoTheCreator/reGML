#pragma once
#if REGML_DSI
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace regml {

void dsi_gpu_begin();
void dsi_gpu_flush();
void dsi_gpu_presented();

void dsi_gpu_circle(double x, double y, double radius, bool outline, std::uint32_t rgba);
void dsi_gpu_box(double x, double y, double width, double height, std::uint32_t rgba);
void dsi_gpu_box_batch_begin();
void dsi_gpu_box_batch_end();
void dsi_gpu_triangle(double x1, double y1, double x2, double y2, double x3, double y3, std::uint32_t rgba);

struct DsiTexHandle {
    int gl_id = -1;
    int used_w = 0;
    int used_h = 0;
};

struct DsiSubQuad {
    std::int32_t x_q8 = 0;
    std::int32_t y_q8 = 0;
    std::int32_t w_q8 = 0;
    std::int32_t h_q8 = 0;
    std::int16_t s0_q4 = 0;
    std::int16_t t0_q4 = 0;
    std::int16_t s1_q4 = 0;
    std::int16_t t1_q4 = 0;
};

DsiTexHandle dsi_gpu_resolve_cached_image(std::uint64_t key);
void dsi_gpu_draw_sub_quad_fixed(int gl_id,
                                 std::int32_t x_q8,
                                 std::int32_t y_q8,
                                 std::int32_t w_q8,
                                 std::int32_t h_q8,
                                 std::int16_t s0_q4,
                                 std::int16_t t0_q4,
                                 std::int16_t s1_q4,
                                 std::int16_t t1_q4,
                                 unsigned tint,
                                 std::uint8_t alpha8) noexcept;
// Draws several sub-quads sharing one texture, tint and alpha. Full-alpha/opaque
// quads are submitted as a single primitive stream; translucent quads keep the
// per-polygon IDs of dsi_gpu_draw_sub_quad_fixed so blending order is unchanged.
void dsi_gpu_draw_sub_quads_fixed(int gl_id,
                                  const DsiSubQuad *quads,
                                  std::size_t count,
                                  unsigned tint,
                                  std::uint8_t alpha8) noexcept;
// Picks the largest aspect-preserving source dimensions <= (width, height)
// that fit one 4bpp palette texture in the DSi VRAM budget. Used to scale
// oversized font atlases.
bool dsi_gpu_font_atlas_size(int width, int height, int &upload_w, int &upload_h) noexcept;

bool dsi_gpu_cached_image(int width,
                          int height,
                          double x,
                          double y,
                          double draw_width,
                          double draw_height,
                          double angle,
                          unsigned tint,
                          double opacity,
                          std::uint64_t key);
bool dsi_gpu_cached_sub_image(double x,
                              double y,
                              double dw,
                              double dh,
                              float u0,
                              float v0,
                              float u1,
                              float v1,
                              unsigned tint,
                              double opacity,
                              std::uint64_t key,
                              double angle = 0.0);
bool dsi_gpu_has_cached_image(std::uint64_t key);
void dsi_gpu_preload_image(std::span<const std::uint32_t> pixels,
                           int stride,
                           int left,
                           int top,
                           int width,
                           int height,
                           std::uint64_t key);
void dsi_gpu_preload_rgb5a1(std::span<const std::uint16_t> pixels,
                              int width,
                              int height,
                              std::uint64_t key);
void dsi_gpu_preload_font_rgb5a1(std::span<const std::uint16_t> pixels,
                                   int width,
                                   int height,
                                   std::uint64_t key);
void dsi_gpu_invalidate_cached_image(std::uint64_t key);

std::uint32_t dsi_gpu_pixel(int x, int y);
std::uint32_t dsi_gpu_surface_pixel(std::uint32_t surface_id, int x, int y);
bool dsi_gpu_readback(int width, int height, std::span<std::uint32_t> pixels) noexcept;

void dsi_gpu_image(std::span<const std::uint32_t> pixels,
                   int stride,
                   int left,
                   int top,
                   int width,
                   int height,
                   double x,
                   double y,
                   double draw_width,
                   double draw_height,
                   double angle,
                   unsigned tint,
                   double opacity,
                   std::uint64_t key = 0);

void dsi_gpu_set_viewport(int width, int height);

void dsi_gpu_set_blend_enable(bool enabled);
void dsi_gpu_set_blend_mode(int src_rgb, int dst_rgb, int src_a, int dst_a, int eq_rgb = 0, int eq_a = 0);
void dsi_gpu_set_alpha_test(bool enabled, float ref = 0.0f);
void dsi_gpu_set_color_mask(bool r, bool g, bool b, bool a);

void dsi_gpu_set_frame_number(std::size_t frame);
std::size_t dsi_gpu_flush_draw_calls();
std::size_t dsi_gpu_frame_draw_calls();
std::uint32_t dsi_gpu_last_texture_id();
std::vector<std::uint32_t> dsi_gpu_textures_used();

std::uint32_t dsi_gpu_surface_create(int width, int height);
void dsi_gpu_surface_destroy(std::uint32_t surface_id);
void dsi_gpu_surface_bind(std::uint32_t surface_id, int width, int height);
void dsi_gpu_surface_clear(std::uint32_t argb);
bool dsi_gpu_surface_draw(std::uint32_t surface_id,
                          double left,
                          double top,
                          double width,
                          double height,
                          double x,
                          double y,
                          double dw,
                          double dh,
                          double angle,
                          unsigned tint,
                          double opacity);

} // namespace regml
#endif
