#include "gpu.hpp"
#if REGML_WII
#include "error.hpp"
#include "lookup.hpp"
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <gccore.h>
#include <malloc.h>
#include <memory>
#include <unordered_map>
#include <vector>

namespace regml {
namespace {

constexpr double kPi = 3.14159265358979323846;
constexpr std::size_t kMaxTextureBudgetBytes = 20 * 1024 * 1024;
constexpr std::size_t kLowMemTextureBudgetBytes = 12 * 1024 * 1024;
constexpr std::size_t kMinHeadroomBytes = 3 * 1024 * 1024;
constexpr std::size_t kTransientBudgetBytes = 2 * 1024 * 1024;
constexpr std::size_t kLowMemTransientBudgetBytes = 512 * 1024;
constexpr std::size_t kImageBatchQuads = 128;
constexpr std::size_t kUntexturedQuadBatchQuads = 128;
constexpr std::size_t kBoxBatchQuads = 256;
constexpr int kMaxTextureDim = 1024;

struct Free {
    void operator()(void *p) const noexcept { std::free(p); }
};

struct Texture {
    std::unique_ptr<void, Free> data;
    GXTexObj object{};
    std::uint32_t id = 0;
    std::size_t bytes = 0;
    std::size_t used = 0;
    std::size_t last_frame = 0;
    int source_width = 0;
    int source_height = 0;
    int width = 0;
    int height = 0;
    float inverse_width = 0.0f;
    float inverse_height = 0.0f;
};

struct TiledImage {
    int width = 0;
    int height = 0;
};

struct WiiSurface {
    std::unique_ptr<void, Free> data;
    GXTexObj object{};
    std::uint32_t id = 0;
    std::size_t bytes = 0;
    int width = 0;
    int height = 0;
    int tex_width = 0;
    int tex_height = 0;
    int copy_width = 0;
    int copy_height = 0;
    bool has_content = false;
};

struct ImageVertex {
    float x = 0.0f;
    float y = 0.0f;
    GXColor color{};
    float u = 0.0f;
    float v = 0.0f;
};

struct UntexturedVertex {
    float x = 0.0f;
    float y = 0.0f;
    GXColor color{};
};

struct Box {
    float x = 0.0f;
    float y = 0.0f;
    float width = 0.0f;
    float height = 0.0f;
    GXColor color{};
};

struct BlendState {
    bool enabled = true;
    int src_rgb = 5;
    int dst_rgb = 6;
    int src_a = 5;
    int dst_a = 6;
    int eq_rgb = 0;
    int eq_a = 0;

    bool operator==(const BlendState &) const = default;
};

struct ColorMask {
    bool r = true;
    bool g = true;
    bool b = true;
    bool a = true;

    bool operator==(const ColorMask &) const = default;
};

std::array<ImageVertex, kImageBatchQuads * 4> s_image_batch{};
std::size_t s_image_batch_size = 0;
const void *s_image_batch_texture_ptr = nullptr;

std::array<UntexturedVertex, kUntexturedQuadBatchQuads * 4> s_quad_batch{};
std::size_t s_quad_batch_size = 0;

std::array<Box, kBoxBatchQuads> s_box_batch{};
std::size_t s_box_batch_size = 0;
bool s_box_batch_active = false;

std::unordered_map<std::uint64_t, Texture> s_textures;
std::unordered_map<std::uint64_t, TiledImage> s_tiled_images;
std::vector<Texture> s_transient_textures;
std::size_t s_transient_bytes = 0;
std::size_t s_cache_bytes = 0;
std::size_t s_clock = 0;
std::size_t s_current_frame = 0;
std::uint32_t s_next_texture_id = 1;

std::unordered_map<std::uint32_t, std::unique_ptr<WiiSurface>> s_surfaces;
WiiSurface s_main_efb_backup{};
std::uint32_t s_next_surface_id = 1;
std::uint32_t s_bound_surface_id = 0;

int s_main_width = render_width;
int s_main_height = render_height;
int s_viewport_width = render_width;
int s_viewport_height = render_height;

BlendState s_blend_state{};
bool s_alpha_test_enabled = false;
float s_alpha_test_ref = 0.0f;
ColorMask s_color_mask{};

bool s_in_render = false;
bool s_gx_state_valid = false;
bool s_dirty = false;
bool s_presented = false;
int s_current_pipeline = -1;
const void *s_bound_texture = nullptr;

std::size_t s_flush_draw_calls = 0;
std::size_t s_frame_draw_calls = 0;
std::uint32_t s_last_texture_id = 0;
std::vector<std::uint32_t> s_textures_used;

std::unique_ptr<void, Free> s_readback_texture;
std::size_t s_readback_texture_bytes = 0;
int s_readback_texture_width = 0;
int s_readback_texture_height = 0;

[[nodiscard]] std::uint64_t child_key(std::uint64_t key, int x, int y) noexcept {
    return key ? ((key ^ static_cast<unsigned>(x)) * 1099511628211ULL ^ static_cast<unsigned>(y)) : 0;
}

[[nodiscard]] bool is_quad_offscreen(double x, double y, double dw, double dh, double angle) noexcept {
    if (s_viewport_width <= 0 || s_viewport_height <= 0)
        return false;
    if (angle == 0.0) {
        const double min_x = dw >= 0.0 ? x : x + dw;
        const double max_x = dw >= 0.0 ? x + dw : x;
        const double min_y = dh >= 0.0 ? y : y + dh;
        const double max_y = dh >= 0.0 ? y + dh : y;
        return max_x <= 0.0 || min_x >= s_viewport_width || max_y <= 0.0 || min_y >= s_viewport_height;
    }
    const double rad = angle * kPi / 180.0;
    const double cs = std::cos(rad);
    const double sn = std::sin(rad);
    const double x0 = x, y0 = y;
    const double x1 = x + dw * cs, y1 = y - dw * sn;
    const double x2 = x + dh * sn, y2 = y + dh * cs;
    const double x3 = x + dw * cs + dh * sn, y3 = y - dw * sn + dh * cs;
    const double min_x = std::min({x0, x1, x2, x3});
    const double max_x = std::max({x0, x1, x2, x3});
    const double min_y = std::min({y0, y1, y2, y3});
    const double max_y = std::max({y0, y1, y2, y3});
    return max_x <= 0.0 || min_x >= s_viewport_width || max_y <= 0.0 || min_y >= s_viewport_height;
}

[[nodiscard]] std::uint32_t decode_rgba8_tile_pixel(const u8 *texture,
                                                    int tex_width,
                                                    int x,
                                                    int y,
                                                    bool keep_alpha) noexcept {
    const int tile_x = x & ~3;
    const int tile_y = y & ~3;
    const std::size_t tile =
        (static_cast<std::size_t>(tile_y / 4) * static_cast<std::size_t>(tex_width / 4) +
         static_cast<std::size_t>(tile_x / 4)) *
        64;
    const std::size_t within_tile =
        static_cast<std::size_t>(y & 3) * 8 + static_cast<std::size_t>(x & 3) * 2;
    const unsigned alpha = keep_alpha ? texture[tile + within_tile] : 0xffU;
    const unsigned red = texture[tile + within_tile + 1];
    const unsigned green = texture[tile + 32 + within_tile];
    const unsigned blue = texture[tile + 32 + within_tile + 1];
    return (alpha << 24) | (red << 16) | (green << 8) | blue;
}

[[nodiscard]] GXColor unpack_argb_color(std::uint32_t argb) noexcept {
    return {static_cast<u8>(argb >> 16), static_cast<u8>(argb >> 8), static_cast<u8>(argb),
            static_cast<u8>(argb >> 24)};
}

[[nodiscard]] GXColor tint_opacity_color(unsigned tint, double opacity) noexcept {
    const auto a = static_cast<unsigned>(std::clamp(opacity, 0.0, 1.0) * 255.0 + 0.5);
    return unpack_argb_color((a << 24) | (tint & 0x00ffffffU));
}

[[nodiscard]] bool is_default_alpha_blend() noexcept {
    return s_blend_state.enabled &&
           s_blend_state.src_rgb == 5 && s_blend_state.dst_rgb == 6 &&
           s_blend_state.src_a == 5 && s_blend_state.dst_a == 6 &&
           s_blend_state.eq_rgb == 0 && s_blend_state.eq_a == 0;
}

[[nodiscard]] u8 map_blend_factor(int gm_factor, u8 fallback) noexcept {
    switch (gm_factor) {
    case 1: return GX_BL_ZERO;
    case 2: return GX_BL_ONE;
    case 3: return GX_BL_SRCCLR;
    case 4: return GX_BL_INVSRCCLR;
    case 5: return GX_BL_SRCALPHA;
    case 6: return GX_BL_INVSRCALPHA;
    case 7: return GX_BL_DSTALPHA;
    case 8: return GX_BL_INVDSTALPHA;
    case 9: return GX_BL_DSTCLR;
    case 10: return GX_BL_INVDSTCLR;
    case 11: return GX_BL_SRCALPHA;
    default: return fallback;
    }
}

void apply_blend_state() noexcept {
    if (!s_blend_state.enabled) {
        GX_SetBlendMode(GX_BM_NONE, GX_BL_ONE, GX_BL_ZERO, GX_LO_COPY);
        return;
    }
    const u8 src = map_blend_factor(s_blend_state.src_rgb, GX_BL_SRCALPHA);
    const u8 dst = map_blend_factor(s_blend_state.dst_rgb, GX_BL_INVSRCALPHA);
    if (s_blend_state.eq_rgb == 1 || s_blend_state.eq_rgb == 2) {
        GX_SetBlendMode(GX_BM_SUBTRACT, src, dst, GX_LO_COPY);
    } else {
        GX_SetBlendMode(GX_BM_BLEND, src, dst, GX_LO_COPY);
    }
}

void apply_alpha_test_state() noexcept {
    if (!s_alpha_test_enabled) {
        GX_SetAlphaCompare(GX_ALWAYS, 0, GX_AOP_AND, GX_ALWAYS, 0);
        return;
    }
    const u8 ref_u8 = static_cast<u8>(std::clamp(s_alpha_test_ref, 0.0f, 1.0f) * 255.0f + 0.5f);
    GX_SetAlphaCompare(GX_GREATER, ref_u8, GX_AOP_AND, GX_ALWAYS, 0);
}

void apply_color_mask_state() noexcept {
    const u8 color_enable = (s_color_mask.r || s_color_mask.g || s_color_mask.b) ? GX_TRUE : GX_FALSE;
    const u8 alpha_enable = s_color_mask.a ? GX_TRUE : GX_FALSE;
    GX_SetColorUpdate(color_enable);
    GX_SetAlphaUpdate(alpha_enable);
}

void apply_viewport_and_projection(int width, int height) noexcept {
    const int w = std::max(1, width);
    const int h = std::max(1, height);
    GX_SetViewport(0.0f, 0.0f, static_cast<f32>(w), static_cast<f32>(h), 0.0f, 1.0f);
    GX_SetScissor(0, 0, static_cast<u32>(w), static_cast<u32>(h));
    Mtx44 projection{};
    guOrtho(projection, 0.0f, static_cast<f32>(h), 0.0f, static_cast<f32>(w), 0.0f, 300.0f);
    GX_LoadProjectionMtx(projection, GX_ORTHOGRAPHIC);
}

void apply_base_gx_state() noexcept {
    GX_SetCullMode(GX_CULL_NONE);
    GX_SetZMode(GX_FALSE, GX_ALWAYS, GX_FALSE);
    GX_SetZCompLoc(GX_FALSE);
    GX_SetNumTevStages(1);
    GX_SetTexCoordGen(GX_TEXCOORD0, GX_TG_MTX2x4, GX_TG_TEX0, GX_IDENTITY);
    GX_SetPixelFmt(s_bound_surface_id != 0 ? GX_PF_RGBA6_Z24 : GX_PF_RGB8_Z24, GX_ZC_LINEAR);

    Mtx model_view{};
    guMtxIdentity(model_view);
    guMtxTransApply(model_view, model_view, 0.0f, 0.0f, -5.0f);
    GX_LoadPosMtxImm(model_view, GX_PNMTX0);
    GX_SetCurrentMtx(GX_PNMTX0);

    apply_viewport_and_projection(s_viewport_width, s_viewport_height);
    apply_blend_state();
    apply_alpha_test_state();
    apply_color_mask_state();

    s_current_pipeline = -1;
    s_bound_texture = nullptr;
    s_gx_state_valid = true;
}

void ensure_gx_state() noexcept {
    if (!s_gx_state_valid) {
        apply_base_gx_state();
    }
}

void flush_image_batch() {
    if (!s_image_batch_size)
        return;
    GX_Begin(GX_QUADS, GX_VTXFMT0, static_cast<u16>(s_image_batch_size));
    for (std::size_t i = 0; i < s_image_batch_size; ++i) {
        const auto &vertex = s_image_batch[i];
        GX_Position2f32(vertex.x, vertex.y);
        GX_Color4u8(vertex.color.r, vertex.color.g, vertex.color.b, vertex.color.a);
        GX_TexCoord2f32(vertex.u, vertex.v);
    }
    GX_End();
    s_image_batch_size = 0;
    s_image_batch_texture_ptr = nullptr;
    ++s_frame_draw_calls;
}

void flush_quad_batch() {
    if (!s_quad_batch_size)
        return;
    GX_Begin(GX_QUADS, GX_VTXFMT0, static_cast<u16>(s_quad_batch_size));
    for (std::size_t i = 0; i < s_quad_batch_size; ++i) {
        const auto &vertex = s_quad_batch[i];
        GX_Position2f32(vertex.x, vertex.y);
        GX_Color4u8(vertex.color.r, vertex.color.g, vertex.color.b, vertex.color.a);
    }
    GX_End();
    s_quad_batch_size = 0;
    ++s_frame_draw_calls;
}

void flush_all_batches() {
    flush_image_batch();
    flush_quad_batch();
}

void pipeline(bool textured) {
    ensure_gx_state();
    const int mode = textured ? 1 : 0;
    if (s_current_pipeline == mode)
        return;
    flush_all_batches();
    s_current_pipeline = mode;
    GX_ClearVtxDesc();
    GX_SetVtxDesc(GX_VA_POS, GX_DIRECT);
    GX_SetVtxDesc(GX_VA_CLR0, GX_DIRECT);
    GX_SetVtxAttrFmt(GX_VTXFMT0, GX_VA_POS, GX_POS_XY, GX_F32, 0);
    GX_SetVtxAttrFmt(GX_VTXFMT0, GX_VA_CLR0, GX_CLR_RGBA, GX_RGBA8, 0);
    GX_SetNumChans(1);
    GX_SetChanCtrl(GX_COLOR0A0, GX_DISABLE, GX_SRC_REG, GX_SRC_VTX, GX_LIGHTNULL, GX_DF_NONE, GX_AF_NONE);
    GX_SetNumTexGens(textured ? 1 : 0);
    GX_SetNumTevStages(1);
    GX_SetTevOrder(GX_TEVSTAGE0, textured ? GX_TEXCOORD0 : GX_TEXCOORDNULL,
                   textured ? GX_TEXMAP0 : GX_TEXMAP_NULL, GX_COLOR0A0);
    GX_SetTevOp(GX_TEVSTAGE0, textured ? GX_MODULATE : GX_PASSCLR);
    if (textured) {
        GX_SetVtxDesc(GX_VA_TEX0, GX_DIRECT);
        GX_SetVtxAttrFmt(GX_VTXFMT0, GX_VA_TEX0, GX_TEX_ST, GX_F32, 0);
    }
    apply_blend_state();
    apply_alpha_test_state();
    apply_color_mask_state();
}

void record_texture_used(std::uint32_t tex_id) {
    if (tex_id == 0)
        return;
    if (s_last_texture_id != tex_id || s_textures_used.empty()) {
        s_last_texture_id = tex_id;
        if (std::find(s_textures_used.begin(), s_textures_used.end(), tex_id) == s_textures_used.end()) {
            s_textures_used.push_back(tex_id);
        }
    }
}

void emit_textured_quad(GXTexObj &tex_obj,
                        const void *tex_data,
                        std::uint32_t tex_id,
                        double x,
                        double y,
                        double dw,
                        double dh,
                        float tu0,
                        float tv0,
                        float tu1,
                        float tv1,
                        double angle,
                        unsigned tint,
                        double opacity) {
    pipeline(true);
    if (s_image_batch_size && s_image_batch_texture_ptr != tex_data)
        flush_image_batch();
    if (s_bound_texture != tex_data) {
        flush_image_batch();
        GX_LoadTexObj(&tex_obj, GX_TEXMAP0);
        s_bound_texture = tex_data;
    }
    record_texture_used(tex_id);
    const auto c = tint_opacity_color(tint, opacity);
    if (s_image_batch_size + 4 > s_image_batch.size())
        flush_image_batch();
    s_image_batch_texture_ptr = tex_data;
    const auto push_vertex = [&](double px, double py, float u, float v) {
        s_image_batch[s_image_batch_size++] = {static_cast<float>(px), static_cast<float>(py), c, u, v};
    };
    if (angle == 0.0) {
        push_vertex(x, y, tu0, tv0);
        push_vertex(x + dw, y, tu1, tv0);
        push_vertex(x + dw, y + dh, tu1, tv1);
        push_vertex(x, y + dh, tu0, tv1);
    } else {
        const double rad = angle * kPi / 180.0;
        const double cs = std::cos(rad);
        const double sn = std::sin(rad);
        const double wx = dw * cs;
        const double wy = -dw * sn;
        const double hx = dh * sn;
        const double hy = dh * cs;
        push_vertex(x, y, tu0, tv0);
        push_vertex(x + wx, y + wy, tu1, tv0);
        push_vertex(x + wx + hx, y + wy + hy, tu1, tv1);
        push_vertex(x + hx, y + hy, tu0, tv1);
    }
    s_dirty = true;
    if (s_image_batch_size == s_image_batch.size())
        flush_image_batch();
}

void draw_image_texture(Texture &texture,
                        double x,
                        double y,
                        double dw,
                        double dh,
                        double angle,
                        unsigned tint,
                        double opacity) {
    texture.used = ++s_clock;
    texture.last_frame = s_current_frame;
    const float tu = static_cast<float>(texture.source_width) * texture.inverse_width;
    const float tv = static_cast<float>(texture.source_height) * texture.inverse_height;
    emit_textured_quad(texture.object, texture.data.get(), texture.id, x, y, dw, dh, 0.0f, 0.0f, tu, tv,
                       angle, tint, opacity);
}

void push_untextured_quad(float x0,
                          float y0,
                          float x1,
                          float y1,
                          float x2,
                          float y2,
                          float x3,
                          float y3,
                          GXColor c) {
    pipeline(false);
    if (s_quad_batch_size + 4 > s_quad_batch.size())
        flush_quad_batch();
    s_quad_batch[s_quad_batch_size++] = {x0, y0, c};
    s_quad_batch[s_quad_batch_size++] = {x1, y1, c};
    s_quad_batch[s_quad_batch_size++] = {x2, y2, c};
    s_quad_batch[s_quad_batch_size++] = {x3, y3, c};
    s_dirty = true;
    if (s_quad_batch_size == s_quad_batch.size())
        flush_quad_batch();
}

void release_transient_textures() {
    if (s_transient_textures.empty())
        return;
    flush_all_batches();
    GX_DrawDone();
    s_bound_texture = nullptr;
    s_transient_textures.clear();
    s_transient_bytes = 0;
}

bool evict_oldest_texture(bool &waited) {
    if (s_textures.empty())
        return false;
    auto oldest = std::min_element(s_textures.begin(), s_textures.end(), [](const auto &a, const auto &b) {
        return a.second.used < b.second.used;
    });
    if (oldest == s_textures.end())
        return false;
    if (!waited) {
        flush_all_batches();
        GX_DrawDone();
        waited = true;
    }
    s_cache_bytes -= oldest->second.bytes;
    s_bound_texture = nullptr;
    s_textures.erase(oldest);
    return true;
}

std::size_t available_memory_bytes() noexcept {
    const auto heap = mallinfo();
    const std::size_t heap_free = heap.fordblks > 0 ? static_cast<std::size_t>(heap.fordblks) : 0;
    const std::size_t mem2_free = static_cast<std::size_t>(SYS_GetArena2Size());
    return heap_free + mem2_free;
}

std::size_t current_texture_budget_bytes() noexcept {
    const std::size_t avail = available_memory_bytes();
    const std::size_t total = s_cache_bytes + avail;
    if (total <= kMinHeadroomBytes)
        return 0;
    const std::size_t after_headroom = total - kMinHeadroomBytes;
    const std::size_t half_total = total / 2;
    std::size_t cap = std::min(after_headroom, half_total);
#if REGML_LOW_MEMORY
    cap = std::min(cap, kLowMemTextureBudgetBytes);
#else
    cap = std::min(cap, kMaxTextureBudgetBytes);
#endif
    return cap;
}

std::size_t current_transient_budget_bytes() noexcept {
#if REGML_LOW_MEMORY
    return kLowMemTransientBudgetBytes;
#else
    return (available_memory_bytes() < 16u * 1024u * 1024u) ? kLowMemTransientBudgetBytes
                                                            : kTransientBudgetBytes;
#endif
}

bool use_compact_texture_format() noexcept {
#if REGML_LOW_MEMORY
    return true;
#else
    return available_memory_bytes() < 16u * 1024u * 1024u;
#endif
}

[[nodiscard]] u16 argb32_to_rgb5a3(u32 argb) noexcept {
    const u32 a = (argb >> 24) & 0xffu;
    const u32 r = (argb >> 16) & 0xffu;
    const u32 g = (argb >> 8) & 0xffu;
    const u32 b = argb & 0xffu;
    if (a >= 0xe0u) {
        return static_cast<u16>(0x8000u | ((r & 0xf8u) << 7) | ((g & 0xf8u) << 2) | (b >> 3));
    }
    return static_cast<u16>(((a & 0xe0u) << 7) | ((r & 0xf0u) << 4) | (g & 0xf0u) | (b >> 4));
}

void evict_to_budget(std::size_t requested_bytes) {
    bool waited = false;
    const std::size_t budget = current_texture_budget_bytes();
    while ((s_cache_bytes + requested_bytes > budget ||
            available_memory_bytes() < requested_bytes + kMinHeadroomBytes) &&
           evict_oldest_texture(waited)) {
    }
}

bool upload_gx_texture(std::span<const std::uint32_t> pixels,
                       int stride,
                       int left,
                       int top,
                       int width,
                       int height,
                       bool compact,
                       Texture &t) {
    t = Texture{};
    t.source_width = width;
    t.source_height = height;
    t.width = (width + 3) & ~3;
    t.height = (height + 3) & ~3;
    if (t.width <= 0 || t.height <= 0 || t.width > kMaxTextureDim || t.height > kMaxTextureDim)
        return false;

    const std::size_t pixel_count = static_cast<std::size_t>(t.width) * static_cast<std::size_t>(t.height);
    t.bytes = pixel_count * (compact ? 2u : 4u);

    void *mem = memalign(32, t.bytes);
    if (!mem && !s_transient_textures.empty()) {
        release_transient_textures();
        mem = memalign(32, t.bytes);
    }
    if (!mem) {
        bool waited = false;
        while (!mem && evict_oldest_texture(waited)) {
            mem = memalign(32, t.bytes);
        }
    }
    if (!mem && !compact) {
        compact = true;
        t.bytes = pixel_count * 2u;
        mem = memalign(32, t.bytes);
    }
    if (!mem)
        return false;
    t.data.reset(mem);

    auto *out = static_cast<u32 *>(t.data.get());
    if (compact) {
        for (int ty = 0; ty < t.height; ty += 4) {
            for (int tx = 0; tx < t.width; tx += 4) {
                const bool full = tx + 4 <= width;
                for (int yy = 0; yy < 4; ++yy) {
                    const auto *row = pixels.data() +
                                      static_cast<std::size_t>(top + std::min(ty + yy, height - 1)) * stride +
                                      left;
                    for (int pair = 0; pair < 2; ++pair) {
                        const int sx = tx + pair * 2;
                        const u32 a = row[full ? sx : std::min(sx, width - 1)];
                        const u32 b = row[full ? sx + 1 : std::min(sx + 1, width - 1)];
                        out[yy * 2 + pair] = (static_cast<u32>(argb32_to_rgb5a3(a)) << 16) |
                                             static_cast<u32>(argb32_to_rgb5a3(b));
                    }
                }
                out += 8;
            }
        }
    } else {
        for (int ty = 0; ty < t.height; ty += 4) {
            for (int tx = 0; tx < t.width; tx += 4) {
                const bool full = tx + 4 <= width;
                for (int yy = 0; yy < 4; ++yy) {
                    const auto *row = pixels.data() +
                                      static_cast<std::size_t>(top + std::min(ty + yy, height - 1)) * stride +
                                      left;
                    for (int pair = 0; pair < 2; ++pair) {
                        const int sx = tx + pair * 2;
                        const u32 a = row[full ? sx : std::min(sx, width - 1)];
                        const u32 b = row[full ? sx + 1 : std::min(sx + 1, width - 1)];
                        // the Wii is big endian; each word packs two AR or GB pairs
                        out[yy * 2 + pair] = (a & 0xffff0000U) | (b >> 16);
                        out[8 + yy * 2 + pair] = (a << 16) | (b & 0xffffU);
                    }
                }
                out += 16;
            }
        }
    }

    t.id = s_next_texture_id++;
    t.inverse_width = 1.0f / static_cast<float>(t.width);
    t.inverse_height = 1.0f / static_cast<float>(t.height);
    DCFlushRange(t.data.get(), t.bytes);
    GX_InvalidateTexAll();
    s_bound_texture = nullptr;
    GX_InitTexObj(&t.object, t.data.get(), static_cast<u16>(t.width), static_cast<u16>(t.height),
                  compact ? GX_TF_RGB5A3 : GX_TF_RGBA8, GX_CLAMP, GX_CLAMP, GX_FALSE);
#if REGML_240P
    GX_InitTexObjLOD(&t.object, GX_LINEAR, GX_LINEAR, 0.0f, 0.0f, 0.0f, GX_FALSE, GX_FALSE, GX_ANISO_1);
#else
    GX_InitTexObjLOD(&t.object, GX_NEAR, GX_NEAR, 0.0f, 0.0f, 0.0f, GX_FALSE, GX_FALSE, GX_ANISO_1);
#endif
    return true;
}

Texture *cache_single_texture(std::uint64_t key,
                              std::span<const std::uint32_t> pixels,
                              int stride,
                              int left,
                              int top,
                              int width,
                              int height) {
    if (key == 0 || width <= 0 || height <= 0 || width > kMaxTextureDim || height > kMaxTextureDim)
        return nullptr;

    auto it = s_textures.find(key);
    if (it != s_textures.end()) {
        if (it->second.source_width == width && it->second.source_height == height) {
            it->second.used = ++s_clock;
            it->second.last_frame = s_current_frame;
            return &it->second;
        }
        flush_all_batches();
        GX_DrawDone();
        s_cache_bytes -= it->second.bytes;
        s_bound_texture = nullptr;
        s_textures.erase(it);
    }

    if (pixels.empty())
        return nullptr;

    const bool compact = use_compact_texture_format();
    const auto texture_width = static_cast<std::size_t>((width + 3) & ~3);
    const auto texture_height = static_cast<std::size_t>((height + 3) & ~3);
    const auto requested_bytes = texture_width * texture_height * (compact ? 2u : 4u);
    evict_to_budget(requested_bytes);

    Texture t;
    if (!upload_gx_texture(pixels, stride, left, top, width, height, compact, t))
        return nullptr;
    t.used = ++s_clock;
    t.last_frame = s_current_frame;
    s_cache_bytes += t.bytes;
    return &s_textures.emplace(key, std::move(t)).first->second;
}

bool tiled_image_tiles_present(std::uint64_t key, int width, int height) {
    for (int y = 0; y < height; y += kMaxTextureDim) {
        for (int x = 0; x < width; x += kMaxTextureDim) {
            if (!s_textures.contains(child_key(key, x, y)))
                return false;
        }
    }
    return true;
}

bool cached_recursive(int width, int height, std::uint64_t key) {
    if (width <= kMaxTextureDim && height <= kMaxTextureDim)
        return s_textures.contains(key);
    return tiled_image_tiles_present(key, width, height);
}

bool init_surface_storage(WiiSurface &surf, int width, int height) {
    if (width <= 0 || height <= 0)
        return false;
    auto *mode = VIDEO_GetPreferredMode(nullptr);
    const int efb_max_w = (mode && mode->fbWidth > 0) ? static_cast<int>(mode->fbWidth) : render_width;
    const int efb_max_h = (mode && mode->efbHeight > 0) ? static_cast<int>(mode->efbHeight) : render_height;

    const int tex_w = (width + 3) & ~3;
    const int tex_h = (height + 3) & ~3;
    if (tex_w > kMaxTextureDim || tex_h > kMaxTextureDim)
        return false;

    const std::size_t bytes = static_cast<std::size_t>(tex_w) * static_cast<std::size_t>(tex_h) * 4;
    void *mem = memalign(32, bytes);
    if (!mem && !s_transient_textures.empty()) {
        release_transient_textures();
        mem = memalign(32, bytes);
    }
    if (!mem) {
        bool waited = false;
        while (!mem && evict_oldest_texture(waited)) {
            mem = memalign(32, bytes);
        }
    }
    if (!mem)
        return false;

    std::memset(mem, 0, bytes);
    DCFlushRange(mem, bytes);

    if (s_bound_texture == surf.data.get())
        s_bound_texture = nullptr;
    surf.data.reset(mem);
    surf.bytes = bytes;
    surf.width = width;
    surf.height = height;
    surf.tex_width = tex_w;
    surf.tex_height = tex_h;
    surf.copy_width = std::min(tex_w, efb_max_w & ~3);
    surf.copy_height = std::min(tex_h, efb_max_h & ~3);
    if (surf.copy_width <= 0)
        surf.copy_width = std::min(tex_w, efb_max_w);
    if (surf.copy_height <= 0)
        surf.copy_height = std::min(tex_h, efb_max_h);
    surf.has_content = false;

    GX_InitTexObj(&surf.object, surf.data.get(), static_cast<u16>(tex_w), static_cast<u16>(tex_h),
                  GX_TF_RGBA8, GX_CLAMP, GX_CLAMP, GX_FALSE);
    GX_InitTexObjLOD(&surf.object, GX_NEAR, GX_NEAR, 0.0f, 0.0f, 0.0f, GX_FALSE, GX_FALSE, GX_ANISO_1);
    return true;
}

bool ensure_main_efb_backup() {
    auto *mode = VIDEO_GetPreferredMode(nullptr);
    const int efb_max_w = (mode && mode->fbWidth > 0) ? static_cast<int>(mode->fbWidth) : render_width;
    const int efb_max_h = (mode && mode->efbHeight > 0) ? static_cast<int>(mode->efbHeight) : render_height;
    const int target_w = std::clamp(s_main_width, 1, efb_max_w);
    const int target_h = std::clamp(s_main_height, 1, efb_max_h);
    if (s_main_efb_backup.data && s_main_efb_backup.width == target_w && s_main_efb_backup.height == target_h)
        return true;
    return init_surface_storage(s_main_efb_backup, target_w, target_h);
}

void capture_efb_to_surface(WiiSurface &surf) {
    if (!surf.data || surf.copy_width <= 0 || surf.copy_height <= 0)
        return;
    GX_DrawDone();
    auto *mode = VIDEO_GetPreferredMode(nullptr);
    GX_SetTexCopySrc(0, 0, static_cast<u16>(surf.copy_width), static_cast<u16>(surf.copy_height));
    GX_SetTexCopyDst(static_cast<u16>(surf.tex_width), static_cast<u16>(surf.tex_height), GX_TF_RGBA8,
                     GX_FALSE);
    if (mode) {
        GX_SetCopyFilter(GX_FALSE, mode->sample_pattern, GX_FALSE, mode->vfilter);
    }
    GX_CopyTex(surf.data.get(), GX_FALSE);
    GX_PixModeSync();
    DCInvalidateRange(surf.data.get(), surf.bytes);
    if (mode) {
        GX_SetCopyFilter(mode->aa, mode->sample_pattern, GX_TRUE, mode->vfilter);
    }
    GX_InvalidateTexAll();
    s_bound_texture = nullptr;
    surf.has_content = true;
}

void draw_raw_quad_clear(int width, int height, std::uint32_t argb, bool respect_color_mask) {
    if (width <= 0 || height <= 0)
        return;
    GX_ClearVtxDesc();
    GX_SetVtxDesc(GX_VA_POS, GX_DIRECT);
    GX_SetVtxDesc(GX_VA_CLR0, GX_DIRECT);
    GX_SetVtxAttrFmt(GX_VTXFMT0, GX_VA_POS, GX_POS_XY, GX_F32, 0);
    GX_SetVtxAttrFmt(GX_VTXFMT0, GX_VA_CLR0, GX_CLR_RGBA, GX_RGBA8, 0);
    GX_SetNumChans(1);
    GX_SetChanCtrl(GX_COLOR0A0, GX_DISABLE, GX_SRC_REG, GX_SRC_VTX, GX_LIGHTNULL, GX_DF_NONE, GX_AF_NONE);
    GX_SetNumTexGens(0);
    GX_SetNumTevStages(1);
    GX_SetTevOrder(GX_TEVSTAGE0, GX_TEXCOORDNULL, GX_TEXMAP_NULL, GX_COLOR0A0);
    GX_SetTevOp(GX_TEVSTAGE0, GX_PASSCLR);
    GX_SetBlendMode(GX_BM_NONE, GX_BL_ONE, GX_BL_ZERO, GX_LO_COPY);
    GX_SetAlphaCompare(GX_ALWAYS, 0, GX_AOP_AND, GX_ALWAYS, 0);
    if (respect_color_mask) {
        apply_color_mask_state();
    } else {
        GX_SetColorUpdate(GX_TRUE);
        GX_SetAlphaUpdate(GX_TRUE);
    }

    const GXColor c = unpack_argb_color(argb);
    const float fw = static_cast<float>(width);
    const float fh = static_cast<float>(height);
    GX_Begin(GX_QUADS, GX_VTXFMT0, 4);
    GX_Position2f32(0.0f, 0.0f);
    GX_Color4u8(c.r, c.g, c.b, c.a);
    GX_Position2f32(fw, 0.0f);
    GX_Color4u8(c.r, c.g, c.b, c.a);
    GX_Position2f32(fw, fh);
    GX_Color4u8(c.r, c.g, c.b, c.a);
    GX_Position2f32(0.0f, fh);
    GX_Color4u8(c.r, c.g, c.b, c.a);
    GX_End();
    ++s_frame_draw_calls;
    s_current_pipeline = -1;
}

void restore_surface_to_efb(WiiSurface &surf) {
    if (!surf.data || !surf.has_content) {
        draw_raw_quad_clear(surf.width, surf.height, 0x00000000U, false);
        return;
    }
    GX_ClearVtxDesc();
    GX_SetVtxDesc(GX_VA_POS, GX_DIRECT);
    GX_SetVtxDesc(GX_VA_CLR0, GX_DIRECT);
    GX_SetVtxDesc(GX_VA_TEX0, GX_DIRECT);
    GX_SetVtxAttrFmt(GX_VTXFMT0, GX_VA_POS, GX_POS_XY, GX_F32, 0);
    GX_SetVtxAttrFmt(GX_VTXFMT0, GX_VA_CLR0, GX_CLR_RGBA, GX_RGBA8, 0);
    GX_SetVtxAttrFmt(GX_VTXFMT0, GX_VA_TEX0, GX_TEX_ST, GX_F32, 0);
    GX_SetNumChans(1);
    GX_SetChanCtrl(GX_COLOR0A0, GX_DISABLE, GX_SRC_REG, GX_SRC_VTX, GX_LIGHTNULL, GX_DF_NONE, GX_AF_NONE);
    GX_SetNumTexGens(1);
    GX_SetTexCoordGen(GX_TEXCOORD0, GX_TG_MTX2x4, GX_TG_TEX0, GX_IDENTITY);
    GX_SetNumTevStages(1);
    GX_SetTevOrder(GX_TEVSTAGE0, GX_TEXCOORD0, GX_TEXMAP0, GX_COLOR0A0);
    GX_SetTevOp(GX_TEVSTAGE0, GX_REPLACE);
    GX_SetBlendMode(GX_BM_NONE, GX_BL_ONE, GX_BL_ZERO, GX_LO_COPY);
    GX_SetAlphaCompare(GX_ALWAYS, 0, GX_AOP_AND, GX_ALWAYS, 0);
    GX_SetColorUpdate(GX_TRUE);
    GX_SetAlphaUpdate(GX_TRUE);

    GX_LoadTexObj(&surf.object, GX_TEXMAP0);
    s_bound_texture = surf.data.get();

    const float fw = static_cast<float>(surf.copy_width);
    const float fh = static_cast<float>(surf.copy_height);
    const float tu = fw / static_cast<float>(surf.tex_width);
    const float tv = fh / static_cast<float>(surf.tex_height);

    GX_Begin(GX_QUADS, GX_VTXFMT0, 4);
    GX_Position2f32(0.0f, 0.0f);
    GX_Color4u8(255, 255, 255, 255);
    GX_TexCoord2f32(0.0f, 0.0f);
    GX_Position2f32(fw, 0.0f);
    GX_Color4u8(255, 255, 255, 255);
    GX_TexCoord2f32(tu, 0.0f);
    GX_Position2f32(fw, fh);
    GX_Color4u8(255, 255, 255, 255);
    GX_TexCoord2f32(tu, tv);
    GX_Position2f32(0.0f, fh);
    GX_Color4u8(255, 255, 255, 255);
    GX_TexCoord2f32(0.0f, tv);
    GX_End();
    ++s_frame_draw_calls;
    s_current_pipeline = -1;
}

} // namespace

void wii_gpu_set_viewport(int width, int height) {
    if (width <= 0 || height <= 0)
        return;
    if (s_bound_surface_id == 0) {
        s_main_width = width;
        s_main_height = height;
    }
    if (s_viewport_width == width && s_viewport_height == height && s_gx_state_valid)
        return;
    flush_all_batches();
    s_viewport_width = width;
    s_viewport_height = height;
    if (s_gx_state_valid) {
        apply_viewport_and_projection(width, height);
    }
}

void wii_gpu_set_blend_enable(bool enabled) {
    if (s_blend_state.enabled == enabled)
        return;
    flush_all_batches();
    s_blend_state.enabled = enabled;
    if (s_gx_state_valid) {
        apply_blend_state();
    }
}

void wii_gpu_set_blend_mode(int src_rgb, int dst_rgb, int src_a, int dst_a, int eq_rgb, int eq_a) {
    BlendState next{s_blend_state.enabled, src_rgb, dst_rgb, src_a, dst_a, eq_rgb, eq_a};
    if (next == s_blend_state)
        return;
    flush_all_batches();
    s_blend_state = next;
    if (s_gx_state_valid) {
        apply_blend_state();
    }
}

void wii_gpu_set_alpha_test(bool enabled, float ref) {
    if (s_alpha_test_enabled == enabled && s_alpha_test_ref == ref)
        return;
    flush_all_batches();
    s_alpha_test_enabled = enabled;
    s_alpha_test_ref = ref;
    if (s_gx_state_valid) {
        apply_alpha_test_state();
    }
}

void wii_gpu_set_color_mask(bool r, bool g, bool b, bool a) {
    ColorMask next{r, g, b, a};
    if (next == s_color_mask)
        return;
    flush_all_batches();
    s_color_mask = next;
    if (s_gx_state_valid) {
        apply_color_mask_state();
    }
}

void wii_gpu_set_frame_number(std::size_t frame) {
    s_current_frame = frame;
}

std::size_t wii_gpu_flush_draw_calls() {
    return s_flush_draw_calls;
}

std::size_t wii_gpu_frame_draw_calls() {
    return s_frame_draw_calls;
}

std::uint32_t wii_gpu_last_texture_id() {
    return s_last_texture_id;
}

std::vector<std::uint32_t> wii_gpu_textures_used() {
    return s_textures_used;
}

void wii_gpu_begin() {
    flush_all_batches();
    if (!s_in_render) {
        if (!s_transient_textures.empty()) {
            GX_DrawDone();
            s_transient_textures.clear();
            s_transient_bytes = 0;
        }
        s_frame_draw_calls = 0;
        s_flush_draw_calls = 0;
        s_textures_used.clear();
        s_in_render = true;
    }
    s_presented = false;
    s_dirty = false;
    apply_base_gx_state();
}

void wii_gpu_flush() {
    const std::size_t before = s_frame_draw_calls;
    flush_all_batches();
    s_flush_draw_calls = s_frame_draw_calls - before;
    s_dirty = false;
}

void wii_gpu_presented() {
    wii_gpu_flush();
    s_in_render = false;
    s_gx_state_valid = false;
    s_current_pipeline = -1;
    s_bound_texture = nullptr;
    s_main_efb_backup.has_content = false;
    s_presented = true;
    s_dirty = false;
}

void flush_box_batch() {
    if (!s_box_batch_size)
        return;
    for (std::size_t i = 0; i < s_box_batch_size; ++i) {
        const auto &box = s_box_batch[i];
        push_untextured_quad(box.x, box.y, box.x + box.width, box.y, box.x + box.width, box.y + box.height,
                             box.x, box.y + box.height, box.color);
    }
    s_box_batch_size = 0;
}

void wii_gpu_box(double x, double y, double width, double height, std::uint32_t rgba) {
    if (width <= 0.0 || height <= 0.0)
        return;
    if ((rgba >> 24) == 0 && is_default_alpha_blend())
        return;
    if (s_box_batch_active) {
        if (s_box_batch_size >= s_box_batch.size()) {
            flush_box_batch();
        }
        s_box_batch[s_box_batch_size++] = {static_cast<float>(x), static_cast<float>(y),
                                           static_cast<float>(width), static_cast<float>(height),
                                           unpack_argb_color(rgba)};
        return;
    }
    const float fx = static_cast<float>(x);
    const float fy = static_cast<float>(y);
    const float fw = static_cast<float>(width);
    const float fh = static_cast<float>(height);
    push_untextured_quad(fx, fy, fx + fw, fy, fx + fw, fy + fh, fx, fy + fh, unpack_argb_color(rgba));
}

void wii_gpu_box_batch_begin() {
    s_box_batch_size = 0;
    s_box_batch_active = true;
}

void wii_gpu_box_batch_end() {
    s_box_batch_active = false;
    flush_box_batch();
}

void wii_gpu_triangle(double x1, double y1, double x2, double y2, double x3, double y3, std::uint32_t rgba) {
    if ((rgba >> 24) == 0 && is_default_alpha_blend())
        return;
    pipeline(false);
    flush_quad_batch();
    const auto c = unpack_argb_color(rgba);
    GX_Begin(GX_TRIANGLES, GX_VTXFMT0, 3);
    GX_Position2f32(static_cast<float>(x1), static_cast<float>(y1));
    GX_Color4u8(c.r, c.g, c.b, c.a);
    GX_Position2f32(static_cast<float>(x2), static_cast<float>(y2));
    GX_Color4u8(c.r, c.g, c.b, c.a);
    GX_Position2f32(static_cast<float>(x3), static_cast<float>(y3));
    GX_Color4u8(c.r, c.g, c.b, c.a);
    GX_End();
    ++s_frame_draw_calls;
    s_dirty = true;
}

void wii_gpu_circle(double x, double y, double radius, bool outline, std::uint32_t rgba) {
    if (radius <= 0.0)
        return;
    if ((rgba >> 24) == 0 && is_default_alpha_blend())
        return;
    constexpr int segments = 96;
    static const auto unit = [] {
        std::array<std::array<float, 2>, segments + 1> points{};
        for (int i = 0; i < segments; ++i) {
            const double a = i * (2.0 * kPi) / segments;
            points[i] = {static_cast<float>(std::cos(a)), static_cast<float>(std::sin(a))};
        }
        points[segments] = points[0];
        return points;
    }();
    pipeline(false);
    flush_quad_batch();
    const auto c = unpack_argb_color(rgba);
    const auto vertex = [&](double px, double py) {
        GX_Position2f32(static_cast<float>(px), static_cast<float>(py));
        GX_Color4u8(c.r, c.g, c.b, c.a);
    };
    if (outline) {
        const double inner = std::max(0.0, radius - 1.0);
        GX_Begin(GX_TRIANGLESTRIP, GX_VTXFMT0, 2 * (segments + 1));
        for (const auto &p : unit) {
            vertex(x + radius * p[0], y + radius * p[1]);
            vertex(x + inner * p[0], y + inner * p[1]);
        }
    } else {
        GX_Begin(GX_TRIANGLEFAN, GX_VTXFMT0, segments + 2);
        vertex(x, y);
        for (const auto &p : unit)
            vertex(x + radius * p[0], y + radius * p[1]);
    }
    GX_End();
    ++s_frame_draw_calls;
    s_dirty = true;
}

bool wii_gpu_has_cached_image(std::uint64_t key) {
    if (key == 0)
        return false;
    if (s_textures.contains(key))
        return true;
    const auto tiled = s_tiled_images.find(key);
    if (tiled == s_tiled_images.end())
        return false;
    if (tiled_image_tiles_present(key, tiled->second.width, tiled->second.height))
        return true;
    s_tiled_images.erase(tiled);
    return false;
}

void wii_gpu_preload_image(std::span<const std::uint32_t> pixels,
                           int stride,
                           int left,
                           int top,
                           int width,
                           int height,
                           std::uint64_t key) {
    if (key == 0 || width <= 0 || height <= 0 || pixels.empty())
        return;
    if (width <= kMaxTextureDim && height <= kMaxTextureDim) {
        (void)cache_single_texture(key, pixels, stride, left, top, width, height);
        return;
    }
    const bool compact = use_compact_texture_format();
    const std::size_t total_bytes =
        static_cast<std::size_t>((width + 3) & ~3) * static_cast<std::size_t>((height + 3) & ~3) *
        (compact ? 2u : 4u);
    if (total_bytes > current_texture_budget_bytes())
        return;
    if (const auto tiled = s_tiled_images.find(key);
        tiled != s_tiled_images.end() && tiled->second.width == width && tiled->second.height == height &&
        tiled_image_tiles_present(key, width, height)) {
        return;
    }
    for (int yy = 0; yy < height; yy += kMaxTextureDim) {
        for (int xx = 0; xx < width; xx += kMaxTextureDim) {
            const int tw = std::min(kMaxTextureDim, width - xx);
            const int th = std::min(kMaxTextureDim, height - yy);
            (void)cache_single_texture(child_key(key, xx, yy), pixels, stride, left + xx, top + yy, tw, th);
        }
    }
    s_tiled_images[key] = {width, height};
}

bool wii_gpu_cached_image(int width,
                          int height,
                          double x,
                          double y,
                          double dw,
                          double dh,
                          double angle,
                          unsigned tint,
                          double opacity,
                          std::uint64_t key) {
    if (!key)
        return false;
    if (width <= kMaxTextureDim && height <= kMaxTextureDim) {
        const auto found = s_textures.find(key);
        if (found == s_textures.end())
            return false;
        if (found->second.source_width != width || found->second.source_height != height)
            return false;
        if (opacity <= 0.0 && is_default_alpha_blend())
            return true;
        draw_image_texture(found->second, x, y, dw, dh, angle, tint, opacity);
        return true;
    }
    if (!cached_recursive(width, height, key))
        return false;
    if (opacity <= 0.0 && is_default_alpha_blend())
        return true;
    wii_gpu_image({}, 0, 0, 0, width, height, x, y, dw, dh, angle, tint, opacity, key);
    return true;
}

bool wii_gpu_cached_sub_image(double x,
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
                              double angle) {
    if (!key || dw == 0.0 || dh == 0.0)
        return false;
    if (opacity <= 0.0 && is_default_alpha_blend())
        return true;

    if (const auto found = s_textures.find(key); found != s_textures.end()) {
        if (is_quad_offscreen(x, y, dw, dh, angle))
            return true;
        Texture &tex = found->second;
        tex.used = ++s_clock;
        tex.last_frame = s_current_frame;
        const float scale_u = static_cast<float>(tex.source_width) * tex.inverse_width;
        const float scale_v = static_cast<float>(tex.source_height) * tex.inverse_height;
        emit_textured_quad(tex.object, tex.data.get(), tex.id, x, y, dw, dh, u0 * scale_u, v0 * scale_v,
                           u1 * scale_u, v1 * scale_v, angle, tint, opacity);
        return true;
    }

    const auto tiled = s_tiled_images.find(key);
    if (tiled == s_tiled_images.end())
        return false;
    if (is_quad_offscreen(x, y, dw, dh, angle))
        return true;

    const int full_w = tiled->second.width;
    const int full_h = tiled->second.height;
    if (full_w <= 0 || full_h <= 0 || !tiled_image_tiles_present(key, full_w, full_h)) {
        s_tiled_images.erase(tiled);
        return false;
    }

    const float du = u1 - u0;
    const float dv = v1 - v0;
    if (du == 0.0f || dv == 0.0f)
        return true;

    const float min_u = std::min(u0, u1);
    const float max_u = std::max(u0, u1);
    const float min_v = std::min(v0, v1);
    const float max_v = std::max(v0, v1);

    const double rad = angle * kPi / 180.0;
    const double cs = (angle == 0.0) ? 1.0 : std::cos(rad);
    const double sn = (angle == 0.0) ? 0.0 : std::sin(rad);

    for (int yy = 0; yy < full_h; yy += kMaxTextureDim) {
        const int th = std::min(kMaxTextureDim, full_h - yy);
        const float ty0 = static_cast<float>(yy) / static_cast<float>(full_h);
        const float ty1 = static_cast<float>(yy + th) / static_cast<float>(full_h);
        const float cv0 = std::max(min_v, ty0);
        const float cv1 = std::min(max_v, ty1);
        if (cv1 <= cv0)
            continue;

        for (int xx = 0; xx < full_w; xx += kMaxTextureDim) {
            const int tw = std::min(kMaxTextureDim, full_w - xx);
            const float tx0 = static_cast<float>(xx) / static_cast<float>(full_w);
            const float tx1 = static_cast<float>(xx + tw) / static_cast<float>(full_w);
            const float cu0 = std::max(min_u, tx0);
            const float cu1 = std::min(max_u, tx1);
            if (cu1 <= cu0)
                continue;

            auto tile_it = s_textures.find(child_key(key, xx, yy));
            if (tile_it == s_textures.end())
                return false;
            Texture &tile = tile_it->second;
            tile.used = ++s_clock;
            tile.last_frame = s_current_frame;

            const float sub_u0 = (du >= 0.0f) ? cu0 : cu1;
            const float sub_u1 = (du >= 0.0f) ? cu1 : cu0;
            const float sub_v0 = (dv >= 0.0f) ? cv0 : cv1;
            const float sub_v1 = (dv >= 0.0f) ? cv1 : cv0;

            const double fx0 = static_cast<double>((sub_u0 - u0) / du);
            const double fx1 = static_cast<double>((sub_u1 - u0) / du);
            const double fy0 = static_cast<double>((sub_v0 - v0) / dv);
            const double fy1 = static_cast<double>((sub_v1 - v0) / dv);

            const double ox = dw * fx0;
            const double oy = dh * fy0;
            const double sub_dw = dw * (fx1 - fx0);
            const double sub_dh = dh * (fy1 - fy0);

            const float tile_u0 = (sub_u0 - tx0) * static_cast<float>(full_w) * tile.inverse_width;
            const float tile_u1 = (sub_u1 - tx0) * static_cast<float>(full_w) * tile.inverse_width;
            const float tile_v0 = (sub_v0 - ty0) * static_cast<float>(full_h) * tile.inverse_height;
            const float tile_v1 = (sub_v1 - ty0) * static_cast<float>(full_h) * tile.inverse_height;

            emit_textured_quad(tile.object, tile.data.get(), tile.id,
                               x + ox * cs + oy * sn, y - ox * sn + oy * cs,
                               sub_dw, sub_dh, tile_u0, tile_v0, tile_u1, tile_v1,
                               angle, tint, opacity);
        }
    }
    return true;
}

void wii_gpu_image(std::span<const std::uint32_t> pixels,
                   int stride,
                   int left,
                   int top,
                   int width,
                   int height,
                   double x,
                   double y,
                   double dw,
                   double dh,
                   double angle,
                   unsigned tint,
                   double opacity,
                   std::uint64_t key) {
    if (width <= 0 || height <= 0)
        return;
    if (dw == 0.0 && dh == 0.0) {
        if (key != 0 && !pixels.empty()) {
            wii_gpu_preload_image(pixels, stride, left, top, width, height, key);
        }
        return;
    }
    if (opacity <= 0.0 && is_default_alpha_blend())
        return;
    if (is_quad_offscreen(x, y, dw, dh, angle))
        return;

    if (width > kMaxTextureDim || height > kMaxTextureDim) {
        const double rad = angle * kPi / 180.0;
        const double cs = (angle == 0.0) ? 1.0 : std::cos(rad);
        const double sn = (angle == 0.0) ? 0.0 : std::sin(rad);
        for (int yy = 0; yy < height; yy += kMaxTextureDim) {
            for (int xx = 0; xx < width; xx += kMaxTextureDim) {
                const int w = std::min(kMaxTextureDim, width - xx);
                const int h = std::min(kMaxTextureDim, height - yy);
                const double u = dw * xx / width;
                const double v = dh * yy / height;
                const auto child = child_key(key, xx, yy);
                wii_gpu_image(pixels, stride, left + xx, top + yy, w, h, x + u * cs + v * sn,
                              y - u * sn + v * cs, dw * w / width, dh * h / height, angle, tint, opacity,
                              child);
            }
        }
        if (key != 0) {
            s_tiled_images[key] = {width, height};
        }
        return;
    }

    if (key != 0) {
        if (Texture *tex = cache_single_texture(key, pixels, stride, left, top, width, height)) {
            draw_image_texture(*tex, x, y, dw, dh, angle, tint, opacity);
        }
        return;
    }

    if (pixels.empty())
        return;

    const bool compact = use_compact_texture_format();
    const std::size_t est_bytes =
        static_cast<std::size_t>((width + 3) & ~3) * static_cast<std::size_t>((height + 3) & ~3) *
        (compact ? 2u : 4u);
    if (s_transient_bytes + est_bytes > current_transient_budget_bytes()) {
        release_transient_textures();
    }
    Texture temp;
    if (!upload_gx_texture(pixels, stride, left, top, width, height, compact, temp))
        return;
    s_transient_bytes += temp.bytes;
    s_transient_textures.push_back(std::move(temp));
    draw_image_texture(s_transient_textures.back(), x, y, dw, dh, angle, tint, opacity);
}

std::uint32_t wii_gpu_pixel(int x, int y) {
    if (s_dirty || s_image_batch_size > 0 || s_quad_batch_size > 0) {
        flush_all_batches();
        GX_DrawDone();
        s_dirty = false;
    }
    GXColor rgba{};
#if REGML_240P
    if (s_bound_surface_id == 0 && s_presented) {
        x *= 2;
        y *= 2;
    }
#endif
    GX_PeekARGB(static_cast<u16>(x), static_cast<u16>(y), &rgba);
    const std::uint32_t alpha = (s_bound_surface_id != 0) ? static_cast<std::uint32_t>(rgba.a) : 0xffU;
    return (alpha << 24) | (static_cast<std::uint32_t>(rgba.r) << 16) |
           (static_cast<std::uint32_t>(rgba.g) << 8) | static_cast<std::uint32_t>(rgba.b);
}

std::uint32_t wii_gpu_surface_pixel(std::uint32_t surface_id, int x, int y) {
    if (surface_id == s_bound_surface_id) {
        return wii_gpu_pixel(x, y);
    }
    if (surface_id == 0) {
        if (!s_main_efb_backup.data || x < 0 || y < 0 || x >= s_main_efb_backup.width ||
            y >= s_main_efb_backup.height) {
            return 0;
        }
        return decode_rgba8_tile_pixel(static_cast<const u8 *>(s_main_efb_backup.data.get()),
                                       s_main_efb_backup.tex_width, x, y, false);
    }
    const auto it = s_surfaces.find(surface_id);
    if (it == s_surfaces.end() || !it->second->data)
        return 0;
    const auto &surf = *it->second;
    if (x < 0 || y < 0 || x >= surf.width || y >= surf.height)
        return 0;
    return decode_rgba8_tile_pixel(static_cast<const u8 *>(surf.data.get()), surf.tex_width, x, y, true);
}

bool wii_gpu_readback(int width, int height, std::span<std::uint32_t> pixels) noexcept {
    if (width <= 0 || height <= 0 ||
        pixels.size() < static_cast<std::size_t>(width) * static_cast<std::size_t>(height))
        return false;

    auto *mode = VIDEO_GetPreferredMode(nullptr);
    if (!mode || mode->fbWidth <= 0 || mode->efbHeight <= 0)
        return false;

    const bool doubled_coordinates = REGML_240P && s_presented && (s_bound_surface_id == 0);
    const int src_width = std::min<int>(mode->fbWidth, width * (doubled_coordinates ? 2 : 1));
    const int src_height = std::min<int>(mode->efbHeight, height * (doubled_coordinates ? 2 : 1));
    const int copy_width = (src_width + 3) & ~3;
    const int copy_height = (src_height + 3) & ~3;
    if (copy_width > mode->fbWidth || copy_height > mode->efbHeight)
        return false;

    const std::size_t required_bytes =
        static_cast<std::size_t>(copy_width) * static_cast<std::size_t>(copy_height) * 4;
    if (!s_readback_texture || s_readback_texture_width != copy_width ||
        s_readback_texture_height != copy_height) {
        void *replacement = memalign(32, required_bytes);
        if (!replacement)
            return false;
        s_readback_texture.reset(replacement);
        s_readback_texture_bytes = required_bytes;
        s_readback_texture_width = copy_width;
        s_readback_texture_height = copy_height;
    }

    flush_all_batches();
    if (s_dirty) {
        GX_DrawDone();
        s_dirty = false;
    }

    GX_SetTexCopySrc(0, 0, static_cast<u16>(copy_width), static_cast<u16>(copy_height));
    GX_SetTexCopyDst(static_cast<u16>(copy_width), static_cast<u16>(copy_height), GX_TF_RGBA8, GX_FALSE);
    GX_SetCopyFilter(GX_FALSE, mode->sample_pattern, GX_FALSE, mode->vfilter);
    GX_CopyTex(s_readback_texture.get(), GX_FALSE);
    GX_PixModeSync();
    DCInvalidateRange(s_readback_texture.get(), s_readback_texture_bytes);
    GX_SetCopyFilter(mode->aa, mode->sample_pattern, GX_TRUE, mode->vfilter);

    const auto *texture = static_cast<const u8 *>(s_readback_texture.get());
    const bool keep_alpha = (s_bound_surface_id != 0);
    for (int y = 0; y < height; ++y) {
        const int source_y = y * (doubled_coordinates ? 2 : 1);
        for (int x = 0; x < width; ++x) {
            const int source_x = x * (doubled_coordinates ? 2 : 1);
            if (source_x >= mode->fbWidth || source_y >= mode->efbHeight)
                return false;

            pixels[static_cast<std::size_t>(y) * width + x] =
                decode_rgba8_tile_pixel(texture, copy_width, source_x, source_y, keep_alpha);
        }
    }
    return true;
}

std::uint32_t wii_gpu_surface_create(int width, int height) {
    if (width <= 0 || height <= 0)
        return 0;
    auto surf = std::make_unique<WiiSurface>();
    if (!init_surface_storage(*surf, width, height))
        return 0;
    const std::uint32_t id = s_next_surface_id++;
    surf->id = s_next_texture_id++;
    s_surfaces.emplace(id, std::move(surf));
    return id;
}

void wii_gpu_surface_destroy(std::uint32_t surface_id) {
    if (surface_id == 0)
        return;
    auto it = s_surfaces.find(surface_id);
    if (it == s_surfaces.end())
        return;
    if (s_bound_surface_id == surface_id) {
        wii_gpu_surface_bind(0, s_main_width, s_main_height);
    } else {
        flush_all_batches();
    }
    GX_DrawDone();
    if (s_bound_texture == it->second->data.get())
        s_bound_texture = nullptr;
    s_surfaces.erase(it);
}

void wii_gpu_surface_bind(std::uint32_t surface_id, int width, int height) {
    if (surface_id != 0 && !s_surfaces.contains(surface_id))
        return;

    ensure_gx_state();

    if (surface_id == 0) {
        if (width > 0)
            s_main_width = width;
        if (height > 0)
            s_main_height = height;
    }

    int target_w = width > 0 ? width : s_main_width;
    int target_h = height > 0 ? height : s_main_height;
    if (surface_id != 0) {
        const auto &surf = *s_surfaces.at(surface_id);
        target_w = surf.width;
        target_h = surf.height;
    }

    if (s_bound_surface_id == surface_id) {
        if (s_viewport_width != target_w || s_viewport_height != target_h) {
            flush_all_batches();
            s_viewport_width = target_w;
            s_viewport_height = target_h;
            apply_viewport_and_projection(target_w, target_h);
        }
        return;
    }

    flush_all_batches();

    // Capture the active EFB surface before switching targets.
    if (s_bound_surface_id == 0) {
        if (ensure_main_efb_backup()) {
            capture_efb_to_surface(s_main_efb_backup);
        }
    } else if (auto prev = s_surfaces.find(s_bound_surface_id); prev != s_surfaces.end()) {
        capture_efb_to_surface(*prev->second);
    }

    s_bound_surface_id = surface_id;
    s_viewport_width = target_w;
    s_viewport_height = target_h;

    GX_SetPixelFmt(surface_id != 0 ? GX_PF_RGBA6_Z24 : GX_PF_RGB8_Z24, GX_ZC_LINEAR);
    apply_viewport_and_projection(target_w, target_h);

    if (surface_id == 0) {
        if (s_main_efb_backup.data && s_main_efb_backup.has_content) {
            restore_surface_to_efb(s_main_efb_backup);
        }
    } else {
        restore_surface_to_efb(*s_surfaces.at(surface_id));
    }

    apply_blend_state();
    apply_alpha_test_state();
    apply_color_mask_state();
    s_current_pipeline = -1;
    s_dirty = false;
}

void wii_gpu_surface_clear(std::uint32_t argb) {
    ensure_gx_state();
    flush_all_batches();
    const int clear_w = s_bound_surface_id != 0 ? s_surfaces.at(s_bound_surface_id)->width : s_viewport_width;
    const int clear_h = s_bound_surface_id != 0 ? s_surfaces.at(s_bound_surface_id)->height : s_viewport_height;
    draw_raw_quad_clear(clear_w, clear_h, argb, true);
    apply_blend_state();
    apply_alpha_test_state();
    if (s_bound_surface_id != 0) {
        s_surfaces.at(s_bound_surface_id)->has_content = true;
    }
    s_dirty = true;
}

bool wii_gpu_surface_draw(std::uint32_t surface_id,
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
                          double opacity) {
    if (surface_id == 0 || surface_id == s_bound_surface_id)
        return false;
    auto it = s_surfaces.find(surface_id);
    if (it == s_surfaces.end() || !it->second->data)
        return false;
    if ((opacity <= 0.0 && is_default_alpha_blend()) || width <= 0.0 || height <= 0.0 || dw == 0.0 || dh == 0.0)
        return true;

    WiiSurface &surf = *it->second;
    const float inv_tw = 1.0f / static_cast<float>(surf.tex_width);
    const float inv_th = 1.0f / static_cast<float>(surf.tex_height);
    const float u0 = static_cast<float>(left) * inv_tw;
    const float v0 = static_cast<float>(top) * inv_th;
    const float u1 = static_cast<float>(left + width) * inv_tw;
    const float v1 = static_cast<float>(top + height) * inv_th;

    emit_textured_quad(surf.object, surf.data.get(), surf.id, x, y, dw, dh, u0, v0, u1, v1, angle, tint,
                       opacity);
    return true;
}

} // namespace regml
#endif
