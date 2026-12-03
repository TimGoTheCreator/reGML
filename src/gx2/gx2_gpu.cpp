#include "gx2_gpu.hpp"
#include "gx2_batcher.hpp"

#include <coreinit/cache.h>
#include <gx2/clear.h>
#include <gx2/context.h>
#include <gx2/event.h>
#include <gx2/mem.h>
#include <gx2/registers.h>
#include <gx2/surface.h>
#include <gx2/texture.h>
#include <whb/gfx.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <malloc.h>
#include <memory>
#include <unordered_map>
#include <vector>

namespace regml::gx2 {
namespace {

constexpr std::size_t TEXTURE_CACHE_BUDGET_BYTES = 256u * 1024u * 1024u;
constexpr int CIRCLE_SEGMENTS = 96;
constexpr double PI = 3.14159265358979323846;

struct CachedTexture {
    GX2Texture tex{};
    std::uint8_t *pixels = nullptr;
    int width = 0;
    int height = 0;
    std::size_t byte_size = 0;
    std::size_t last_frame = 0;
    std::size_t last_used = 0;
    std::uint32_t id = 0;

    CachedTexture() = default;
    ~CachedTexture() {
        if (pixels) std::free(pixels);
    }
    CachedTexture(const CachedTexture &) = delete;
    CachedTexture &operator=(const CachedTexture &) = delete;
};

struct Gx2Surface {
    GX2ColorBuffer color_buffer{};
    GX2Texture texture{};
    std::uint8_t *image = nullptr;
    int width = 0;
    int height = 0;
    std::uint32_t texture_id = 0;
};

Gx2Batcher s_batcher;
std::unordered_map<std::uint64_t, std::unique_ptr<CachedTexture>> s_texture_cache;
std::vector<std::unique_ptr<CachedTexture>> s_transient_textures;
std::vector<std::unique_ptr<CachedTexture>> s_retired_transient_textures;
std::unordered_map<std::uint32_t, std::unique_ptr<Gx2Surface>> s_surfaces;

std::size_t s_cache_bytes = 0;
std::size_t s_cache_clock = 0;
std::size_t s_current_frame = 0;
std::size_t s_flush_draw_calls = 0;
std::size_t s_frame_draw_calls = 0;
std::uint32_t s_last_texture_id = 0;
std::uint32_t s_next_texture_id = 1;
std::uint32_t s_next_surface_id = 1;
std::uint32_t s_bound_surface_id = 0;
std::vector<std::uint32_t> s_textures_used;

bool s_whbgfx_initialized = false;
bool s_initialized = false;
bool s_in_render = false;
bool s_dirty = false;
bool s_surface_dirty = false;
bool s_presented = false;

int s_viewport_width = 1280;
int s_viewport_height = 720;
int s_main_width = 1280;
int s_main_height = 720;

bool s_blend_enabled = true;
int s_blend_src_rgb = 5;
int s_blend_dst_rgb = 6;
int s_blend_src_a = 5;
int s_blend_dst_a = 6;
int s_blend_eq_rgb = 0;
int s_blend_eq_a = 0;

bool s_alpha_test_enabled = false;
float s_alpha_test_ref = 0.0f;

bool s_color_mask_r = true;
bool s_color_mask_g = true;
bool s_color_mask_b = true;
bool s_color_mask_a = true;

bool s_box_batch_active = false;

std::uint8_t *s_readback_staging = nullptr;
std::size_t s_readback_staging_size = 0;

const auto &unit_circle() {
    static const auto unit = [] {
        std::array<std::array<float, 2>, CIRCLE_SEGMENTS + 1> pts{};
        for (int i = 0; i < CIRCLE_SEGMENTS; ++i) {
            const double a = i * (2.0 * PI) / CIRCLE_SEGMENTS;
            pts[i] = {static_cast<float>(std::cos(a)), static_cast<float>(std::sin(a))};
        }
        pts[CIRCLE_SEGMENTS] = pts[0];
        return pts;
    }();
    return unit;
}

[[nodiscard]] constexpr std::uint32_t unpack_rgba(std::uint32_t rgba) noexcept {
    const auto r = static_cast<std::uint8_t>((rgba >> 16) & 0xffU);
    const auto g = static_cast<std::uint8_t>((rgba >> 8) & 0xffU);
    const auto b = static_cast<std::uint8_t>(rgba & 0xffU);
    const auto a = static_cast<std::uint8_t>((rgba >> 24) & 0xffU);
    return (static_cast<std::uint32_t>(r) << 24) |
           (static_cast<std::uint32_t>(g) << 16) |
           (static_cast<std::uint32_t>(b) << 8) |
           static_cast<std::uint32_t>(a);
}

[[nodiscard]] constexpr std::uint32_t tint_opacity_to_rgba(unsigned tint, double opacity) noexcept {
    const auto a = static_cast<std::uint8_t>(std::clamp(opacity, 0.0, 1.0) * 255.0 + 0.5);
    const auto r = static_cast<std::uint8_t>((tint >> 16) & 0xffU);
    const auto g = static_cast<std::uint8_t>((tint >> 8) & 0xffU);
    const auto b = static_cast<std::uint8_t>(tint & 0xffU);
    return (static_cast<std::uint32_t>(r) << 24) |
           (static_cast<std::uint32_t>(g) << 16) |
           (static_cast<std::uint32_t>(b) << 8) |
           static_cast<std::uint32_t>(a);
}

[[nodiscard]] bool is_default_alpha_blend() noexcept {
    return s_blend_enabled &&
           s_blend_src_rgb == 5 && s_blend_dst_rgb == 6 &&
           s_blend_src_a == 5 && s_blend_dst_a == 6 &&
           s_blend_eq_rgb == 0 && s_blend_eq_a == 0;
}

void record_texture_used(std::uint32_t tex_id) {
    if (s_last_texture_id != tex_id || s_textures_used.empty()) {
        s_last_texture_id = tex_id;
        if (std::find(s_textures_used.begin(), s_textures_used.end(), tex_id) == s_textures_used.end()) {
            s_textures_used.push_back(tex_id);
        }
    }
}

void apply_mirrored_state_to_batcher() {
    s_batcher.set_blend_enable(s_blend_enabled);
    s_batcher.set_blend_mode(s_blend_src_rgb, s_blend_dst_rgb, s_blend_src_a, s_blend_dst_a, s_blend_eq_rgb,
                             s_blend_eq_a);
    s_batcher.set_alpha_test(s_alpha_test_enabled, s_alpha_test_ref);
    s_batcher.set_color_mask(s_color_mask_r, s_color_mask_g, s_color_mask_b, s_color_mask_a);
}

bool ensure_initialized() {
    if (s_initialized) return true;
    if (!s_whbgfx_initialized) {
        if (!WHBGfxInit()) {
            return false;
        }
        s_whbgfx_initialized = true;
    }
    s_initialized = s_batcher.init();
    if (s_initialized) {
        s_texture_cache.reserve(256);
    }
    return s_initialized;
}

struct TvViewportRect {
    float x = 0.0f;
    float y = 0.0f;
    float w = 1280.0f;
    float h = 720.0f;
    float tv_w = 1280.0f;
    float tv_h = 720.0f;
};

TvViewportRect compute_tv_viewport() noexcept {
    TvViewportRect rect{};
    if (GX2ColorBuffer *tv = WHBGfxGetTVColourBuffer()) {
        rect.tv_w = static_cast<float>(tv->surface.width);
        rect.tv_h = static_cast<float>(tv->surface.height);
    }
    const float logical_w = static_cast<float>(std::max(1, s_viewport_width));
    const float logical_h = static_cast<float>(std::max(1, s_viewport_height));
    const float scale = std::min(rect.tv_w / logical_w, rect.tv_h / logical_h);
    rect.w = logical_w * scale;
    rect.h = logical_h * scale;
    rect.x = (rect.tv_w - rect.w) * 0.5f;
    rect.y = (rect.tv_h - rect.h) * 0.5f;
    return rect;
}

void set_tv_viewport_and_scissor() {
    const TvViewportRect rect = compute_tv_viewport();
    GX2SetViewport(rect.x, rect.y, rect.w, rect.h, 0.0f, 1.0f);
    GX2SetScissor(static_cast<std::uint32_t>(rect.x),
                  static_cast<std::uint32_t>(rect.y),
                  static_cast<std::uint32_t>(rect.w),
                  static_cast<std::uint32_t>(rect.h));
}

void ensure_batch_started() {
    if (!ensure_initialized()) return;
    if (!s_batcher.is_active()) {
        const auto proj = Gx2Mat4::ortho(0.0f,
                                         static_cast<float>(std::max(1, s_viewport_width)),
                                         static_cast<float>(std::max(1, s_viewport_height)),
                                         0.0f);
        s_batcher.begin(proj);
        apply_mirrored_state_to_batcher();
    }
}

void mark_draw_dirty() noexcept {
    s_dirty = true;
    if (s_bound_surface_id != 0) {
        s_surface_dirty = true;
    }
}

void flush_for_texture_mutation() {
    if (s_batcher.is_active() && s_batcher.vertex_count() > 0) {
        gx2_gpu_flush();
    }
}

void invalidate_bound_surface_if_dirty() {
    if (s_bound_surface_id != 0 && s_surface_dirty) {
        if (auto prev = s_surfaces.find(s_bound_surface_id); prev != s_surfaces.end() && prev->second->image) {
            GX2Invalidate(static_cast<GX2InvalidateMode>(GX2_INVALIDATE_MODE_COLOR_BUFFER |
                                                         GX2_INVALIDATE_MODE_TEXTURE),
                          prev->second->image,
                          prev->second->color_buffer.surface.imageSize);
            s_batcher.forget_texture(&prev->second->texture);
        }
        s_surface_dirty = false;
    }
}

bool is_culled_to_viewport(double x, double y, double dw, double dh, double angle) noexcept {
    if (s_viewport_width <= 0 || s_viewport_height <= 0) return false;
    if (angle == 0.0) {
        const double min_x = dw >= 0.0 ? x : x + dw;
        const double max_x = dw >= 0.0 ? x + dw : x;
        const double min_y = dh >= 0.0 ? y : y + dh;
        const double max_y = dh >= 0.0 ? y + dh : y;
        return max_x <= 0.0 || min_x >= s_viewport_width || max_y <= 0.0 || min_y >= s_viewport_height;
    }
    const double rad = angle * PI / 180.0;
    const double cs = std::cos(rad);
    const double sn = std::sin(rad);
    const double x0 = x;
    const double y0 = y;
    const double x1 = x + dw * cs;
    const double y1 = y - dw * sn;
    const double x2 = x + dh * sn;
    const double y2 = y + dh * cs;
    const double x3 = x + dw * cs + dh * sn;
    const double y3 = y - dw * sn + dh * cs;
    const double min_x = std::min({x0, x1, x2, x3});
    const double max_x = std::max({x0, x1, x2, x3});
    const double min_y = std::min({y0, y1, y2, y3});
    const double max_y = std::max({y0, y1, y2, y3});
    return max_x <= 0.0 || min_x >= s_viewport_width || max_y <= 0.0 || min_y >= s_viewport_height;
}

void evict_texture_cache_to_fit(std::size_t incoming_bytes) {
    if (s_texture_cache.empty()) return;
    if (s_cache_bytes <= TEXTURE_CACHE_BUDGET_BYTES &&
        incoming_bytes <= TEXTURE_CACHE_BUDGET_BYTES - s_cache_bytes) {
        return;
    }
    flush_for_texture_mutation();
    GX2DrawDone();
    while (!s_texture_cache.empty() &&
           (s_cache_bytes > TEXTURE_CACHE_BUDGET_BYTES ||
            incoming_bytes > TEXTURE_CACHE_BUDGET_BYTES - s_cache_bytes)) {
        auto oldest = std::min_element(s_texture_cache.begin(), s_texture_cache.end(),
                                       [](const auto &a, const auto &b) {
                                           const bool a_cur = (a.second->last_frame == s_current_frame);
                                           const bool b_cur = (b.second->last_frame == s_current_frame);
                                           if (a_cur != b_cur) return !a_cur;
                                           return a.second->last_used < b.second->last_used;
                                       });
        if (oldest == s_texture_cache.end()) break;
        s_batcher.forget_texture(&oldest->second->tex);
        s_cache_bytes -= std::min(s_cache_bytes, oldest->second->byte_size);
        s_retired_transient_textures.push_back(std::move(oldest->second));
        s_texture_cache.erase(oldest);
    }
}

CachedTexture *upload_texture(std::uint64_t key,
                              std::span<const std::uint32_t> pixels,
                              int stride,
                              int left,
                              int top,
                              int width,
                              int height) {
    if (width <= 0 || height <= 0 || stride <= 0 || left < 0 || top < 0 || pixels.empty()) return nullptr;

    if (key != 0) {
        auto it = s_texture_cache.find(key);
        if (it != s_texture_cache.end()) {
            if (it->second->width == width && it->second->height == height) {
                it->second->last_frame = s_current_frame;
                it->second->last_used = ++s_cache_clock;
                return it->second.get();
            }
            flush_for_texture_mutation();
            GX2DrawDone();
            s_batcher.forget_texture(&it->second->tex);
            s_cache_bytes -= std::min(s_cache_bytes, it->second->byte_size);
            s_texture_cache.erase(it);
        }
    }

    auto entry = std::make_unique<CachedTexture>();
    entry->width = width;
    entry->height = height;
    entry->last_frame = s_current_frame;
    entry->last_used = ++s_cache_clock;
    entry->id = s_next_texture_id++;

    auto &tex = entry->tex;
    std::memset(&tex, 0, sizeof(tex));
    tex.surface.dim = GX2_SURFACE_DIM_TEXTURE_2D;
    tex.surface.width = static_cast<std::uint32_t>(width);
    tex.surface.height = static_cast<std::uint32_t>(height);
    tex.surface.depth = 1;
    tex.surface.mipLevels = 1;
    tex.surface.format = GX2_SURFACE_FORMAT_UNORM_R8_G8_B8_A8;
    tex.surface.use = GX2_SURFACE_USE_TEXTURE;
    tex.surface.tileMode = GX2_TILE_MODE_LINEAR_ALIGNED;
    tex.viewNumMips = 1;
    tex.viewNumSlices = 1;
    tex.compMap = 0x01020300u;
    GX2CalcSurfaceSizeAndAlignment(&tex.surface);
    GX2InitTextureRegs(&tex);
    if (tex.surface.imageSize == 0) return nullptr;

    const std::size_t align = tex.surface.alignment ? tex.surface.alignment : 64u;
    const std::size_t alloc_size = ((tex.surface.imageSize + align - 1u) / align) * align;

    flush_for_texture_mutation();
    if (key != 0) {
        evict_texture_cache_to_fit(alloc_size);
    }

    entry->pixels = static_cast<std::uint8_t *>(memalign(align, alloc_size));
    if (!entry->pixels) {
        s_batcher.flush();
        GX2DrawDone();
        s_retired_transient_textures.clear();
        for (auto it = s_texture_cache.begin(); it != s_texture_cache.end();) {
            s_batcher.forget_texture(&it->second->tex);
            s_cache_bytes -= std::min(s_cache_bytes, it->second->byte_size);
            it = s_texture_cache.erase(it);
        }
        entry->pixels = static_cast<std::uint8_t *>(memalign(align, alloc_size));
        if (!entry->pixels)
            return nullptr;
    }
    entry->byte_size = alloc_size;

    const std::uint32_t pitch = tex.surface.pitch;
    auto *dst_words = reinterpret_cast<std::uint32_t *>(entry->pixels);
    if (left == 0 && top == 0 && width == stride && static_cast<std::uint32_t>(width) == pitch &&
        static_cast<std::size_t>(width) * static_cast<std::size_t>(height) <= pixels.size()) {
        std::memcpy(dst_words, pixels.data(),
                    static_cast<std::size_t>(width) * static_cast<std::size_t>(height) * sizeof(std::uint32_t));
    } else {
        for (int row = 0; row < height; ++row) {
            const std::size_t src_off = static_cast<std::size_t>(top + row) * static_cast<std::size_t>(stride) +
                                        static_cast<std::size_t>(left);
            if (src_off + static_cast<std::size_t>(width) <= pixels.size()) {
                std::memcpy(dst_words + static_cast<std::size_t>(row) * pitch,
                            pixels.data() + src_off,
                            static_cast<std::size_t>(width) * sizeof(std::uint32_t));
            }
        }
    }

    tex.surface.image = entry->pixels;
    GX2Invalidate(GX2_INVALIDATE_MODE_CPU_TEXTURE, entry->pixels, tex.surface.imageSize);

    CachedTexture *ptr = entry.get();
    if (key != 0) {
        s_cache_bytes += entry->byte_size;
        s_texture_cache[key] = std::move(entry);
    } else {
        s_transient_textures.push_back(std::move(entry));
    }
    return ptr;
}

bool ensure_readback_staging(std::size_t align, std::size_t byte_size) noexcept {
    if (byte_size == 0) return false;
    const std::size_t eff_align = std::max<std::size_t>(align ? align : 64u, 64u);
    const std::size_t alloc_size = ((byte_size + eff_align - 1u) / eff_align) * eff_align;
    if (s_readback_staging && s_readback_staging_size >= alloc_size) {
        return true;
    }
    if (s_readback_staging) {
        std::free(s_readback_staging);
        s_readback_staging = nullptr;
        s_readback_staging_size = 0;
    }
    s_readback_staging = static_cast<std::uint8_t *>(memalign(eff_align, alloc_size));
    if (!s_readback_staging) return false;
    s_readback_staging_size = alloc_size;
    return true;
}

bool copy_gx2_surface_to_linear(const GX2Surface &src,
                                GX2Surface &out_dst,
                                const std::uint32_t *&out_words) noexcept {
    if (src.width == 0 || src.height == 0 || !src.image || src.imageSize == 0 || src.aa != GX2_AA_MODE1X) {
        return false;
    }

    gx2_gpu_flush();
    GX2Invalidate(GX2_INVALIDATE_MODE_COLOR_BUFFER, src.image, src.imageSize);

    std::memset(&out_dst, 0, sizeof(out_dst));
    out_dst.dim = GX2_SURFACE_DIM_TEXTURE_2D;
    out_dst.width = src.width;
    out_dst.height = src.height;
    out_dst.depth = 1;
    out_dst.mipLevels = 1;
    out_dst.format = src.format;
    out_dst.aa = GX2_AA_MODE1X;
    out_dst.use = GX2_SURFACE_USE_TEXTURE;
    out_dst.tileMode = GX2_TILE_MODE_LINEAR_ALIGNED;
    GX2CalcSurfaceSizeAndAlignment(&out_dst);
    if (out_dst.imageSize == 0) return false;

    if (!ensure_readback_staging(out_dst.alignment, out_dst.imageSize)) {
        return false;
    }
    out_dst.image = s_readback_staging;
    GX2Invalidate(GX2_INVALIDATE_MODE_TEXTURE, out_dst.image, out_dst.imageSize);
    GX2CopySurface(&src, 0, 0, &out_dst, 0, 0);
    GX2DrawDone();
    DCInvalidateRange(out_dst.image, out_dst.imageSize);

    out_words = reinterpret_cast<const std::uint32_t *>(out_dst.image);
    return true;
}

[[nodiscard]] constexpr std::uint32_t rgba8_be_to_argb(std::uint32_t rgba) noexcept {
    return ((rgba & 0x000000ffu) << 24) | ((rgba >> 8) & 0x00ffffffu);
}

const GX2Surface *resolve_target_surface(std::uint32_t surface_id, bool &out_is_main) noexcept {
    if (surface_id == 0) {
        out_is_main = true;
        GX2ColorBuffer *tv = WHBGfxGetTVColourBuffer();
        return tv ? &tv->surface : nullptr;
    }
    out_is_main = false;
    const auto it = s_surfaces.find(surface_id);
    if (it == s_surfaces.end()) return nullptr;
    return &it->second->color_buffer.surface;
}

} // namespace

void gx2_gpu_begin() {
    if (!ensure_initialized()) return;
    if (s_in_render) {
        return;
    }
    if (s_batcher.is_active()) {
        gx2_gpu_flush();
        s_batcher.end();
    }
    invalidate_bound_surface_if_dirty();
    if (s_bound_surface_id != 0) {
        s_bound_surface_id = 0;
        s_viewport_width = s_main_width;
        s_viewport_height = s_main_height;
    }

    s_retired_transient_textures.clear();
    s_retired_transient_textures.swap(s_transient_textures);
    WHBGfxBeginRender();
    WHBGfxBeginRenderTV();
    WHBGfxClearColor(0.0f, 0.0f, 0.0f, 1.0f);
    set_tv_viewport_and_scissor();
    s_in_render = true;

    s_dirty = false;
    s_surface_dirty = false;
    s_presented = false;
    s_flush_draw_calls = 0;
    s_frame_draw_calls = 0;
    s_textures_used.clear();
    s_batcher.reset_draw_call_count();

    const auto proj = Gx2Mat4::ortho(0.0f,
                                     static_cast<float>(std::max(1, s_viewport_width)),
                                     static_cast<float>(std::max(1, s_viewport_height)),
                                     0.0f);
    s_batcher.begin(proj);
    apply_mirrored_state_to_batcher();
}

void gx2_gpu_flush() {
    if (!s_initialized) return;
    if (s_batcher.is_active()) {
        s_batcher.flush();
    }
    s_dirty = false;
    s_flush_draw_calls = s_batcher.draw_call_count();
    s_frame_draw_calls += s_flush_draw_calls;
    s_batcher.reset_draw_call_count();
    if (s_batcher.current_texture() == nullptr) {
        s_last_texture_id = 0;
    }
}

void gx2_gpu_presented() {
    if (s_bound_surface_id != 0) {
        gx2_gpu_surface_bind(0, s_main_width, s_main_height);
    }
    gx2_gpu_flush();
    if (s_batcher.is_active()) {
        s_batcher.end();
    }
    if (s_in_render) {
        WHBGfxFinishRenderTV();
        static bool s_drc_cleared = false;
        if (!s_drc_cleared) {
            WHBGfxBeginRenderDRC();
            WHBGfxClearColor(0.0f, 0.0f, 0.0f, 1.0f);
            WHBGfxFinishRenderDRC();
            s_drc_cleared = true;
        }
        WHBGfxFinishRender();
        s_in_render = false;
    }
    s_presented = true;
    s_dirty = false;
    s_surface_dirty = false;
}

void gx2_gpu_box(double x, double y, double w, double h, std::uint32_t rgba) {
    if (w <= 0.0 || h <= 0.0) return;
    if ((rgba >> 24) == 0 && is_default_alpha_blend()) return;
    ensure_batch_started();
    s_batcher.draw_quad(nullptr,
                        static_cast<float>(x),
                        static_cast<float>(y),
                        static_cast<float>(w),
                        static_cast<float>(h),
                        0.0f, 0.0f, 0.0f, 0.0f,
                        unpack_rgba(rgba));
    mark_draw_dirty();
}

void gx2_gpu_circle(double x, double y, double r, bool outline, std::uint32_t rgba) {
    if (r <= 0.0) return;
    if ((rgba >> 24) == 0 && is_default_alpha_blend()) return;
    ensure_batch_started();
    const std::uint32_t col = unpack_rgba(rgba);
    const auto &pts = unit_circle();
    const float cx = static_cast<float>(x);
    const float cy = static_cast<float>(y);
    const float rf = static_cast<float>(r);

    if (!outline) {
        for (int i = 0; i < CIRCLE_SEGMENTS; ++i) {
            s_batcher.draw_triangle(cx, cy,
                                    cx + pts[i][0] * rf, cy + pts[i][1] * rf,
                                    cx + pts[i + 1][0] * rf, cy + pts[i + 1][1] * rf,
                                    col);
        }
    } else {
        const float inner = std::max(0.0f, rf - 1.0f);
        for (int i = 0; i < CIRCLE_SEGMENTS; ++i) {
            const Gx2Vertex p0{cx + pts[i][0] * rf, cy + pts[i][1] * rf, 0.0f, 0.0f, col};
            const Gx2Vertex p1{cx + pts[i + 1][0] * rf, cy + pts[i + 1][1] * rf, 0.0f, 0.0f, col};
            const Gx2Vertex p2{cx + pts[i + 1][0] * inner, cy + pts[i + 1][1] * inner, 0.0f, 0.0f, col};
            const Gx2Vertex p3{cx + pts[i][0] * inner, cy + pts[i][1] * inner, 0.0f, 0.0f, col};
            s_batcher.draw_quad_corners(nullptr, {p0, p1, p2, p3});
        }
    }
    mark_draw_dirty();
}

void gx2_gpu_triangle(double x1, double y1, double x2, double y2, double x3, double y3, std::uint32_t rgba) {
    if ((rgba >> 24) == 0 && is_default_alpha_blend()) return;
    ensure_batch_started();
    s_batcher.draw_triangle(static_cast<float>(x1), static_cast<float>(y1),
                            static_cast<float>(x2), static_cast<float>(y2),
                            static_cast<float>(x3), static_cast<float>(y3),
                            unpack_rgba(rgba));
    mark_draw_dirty();
}

void gx2_gpu_image(std::span<const std::uint32_t> pixels,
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
    if (width <= 0 || height <= 0) return;

    if (dw == 0.0 && dh == 0.0) {
        if (key != 0 && !pixels.empty()) {
            if (!ensure_initialized()) return;
            (void)upload_texture(key, pixels, stride, left, top, width, height);
        }
        return;
    }

    if (opacity <= 0.0 && is_default_alpha_blend()) return;
    if (is_culled_to_viewport(x, y, dw, dh, angle)) return;

    ensure_batch_started();
    CachedTexture *tex = upload_texture(key, pixels, stride, left, top, width, height);
    if (!tex) return;

    record_texture_used(tex->id);
    s_batcher.draw_quad(&tex->tex,
                        static_cast<float>(x),
                        static_cast<float>(y),
                        static_cast<float>(dw),
                        static_cast<float>(dh),
                        0.0f, 0.0f, 1.0f, 1.0f,
                        tint_opacity_to_rgba(tint, opacity),
                        static_cast<float>(angle));
    mark_draw_dirty();
}

bool gx2_gpu_cached_sub_image(double x,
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
    if (!key) return false;
    auto it = s_texture_cache.find(key);
    if (it == s_texture_cache.end()) return false;

    if ((opacity <= 0.0 && is_default_alpha_blend()) || dw == 0.0 || dh == 0.0) {
        return true;
    }
    if (is_culled_to_viewport(x, y, dw, dh, angle)) {
        return true;
    }

    ensure_batch_started();
    it->second->last_frame = s_current_frame;
    it->second->last_used = ++s_cache_clock;
    record_texture_used(it->second->id);
    s_batcher.draw_quad(&it->second->tex,
                        static_cast<float>(x),
                        static_cast<float>(y),
                        static_cast<float>(dw),
                        static_cast<float>(dh),
                        u0, v0, u1, v1,
                        tint_opacity_to_rgba(tint, opacity),
                        static_cast<float>(angle));
    mark_draw_dirty();
    return true;
}

bool gx2_gpu_has_cached_image(std::uint64_t key) {
    return key != 0 && s_texture_cache.contains(key);
}

void gx2_gpu_preload_image(std::span<const std::uint32_t> pixels,
                           int stride,
                           int left,
                           int top,
                           int width,
                           int height,
                           std::uint64_t key) {
    if (key == 0 || width <= 0 || height <= 0 || pixels.empty() || !ensure_initialized()) return;
    (void)upload_texture(key, pixels, stride, left, top, width, height);
}

bool gx2_gpu_cached_image(int width,
                          int height,
                          double x,
                          double y,
                          double dw,
                          double dh,
                          double angle,
                          unsigned tint,
                          double opacity,
                          std::uint64_t key) {
    if (!key) return false;
    auto it = s_texture_cache.find(key);
    if (it == s_texture_cache.end()) return false;
    if (it->second->width != width || it->second->height != height) return false;

    if ((opacity <= 0.0 && is_default_alpha_blend()) || dw == 0.0 || dh == 0.0) {
        return true;
    }
    if (is_culled_to_viewport(x, y, dw, dh, angle)) {
        return true;
    }

    ensure_batch_started();
    it->second->last_frame = s_current_frame;
    it->second->last_used = ++s_cache_clock;
    record_texture_used(it->second->id);
    s_batcher.draw_quad(&it->second->tex,
                        static_cast<float>(x),
                        static_cast<float>(y),
                        static_cast<float>(dw),
                        static_cast<float>(dh),
                        0.0f, 0.0f, 1.0f, 1.0f,
                        tint_opacity_to_rgba(tint, opacity),
                        static_cast<float>(angle));
    mark_draw_dirty();
    return true;
}

std::uint32_t gx2_gpu_surface_pixel(std::uint32_t surface_id, int x, int y) {
    if (!ensure_initialized() || x < 0 || y < 0) return 0;

    bool is_main = false;
    const GX2Surface *src = resolve_target_surface(surface_id, is_main);
    if (!src) return 0;

    int sx = x;
    int sy = y;
    if (is_main) {
        if (x >= s_viewport_width || y >= s_viewport_height) return 0;
        const TvViewportRect rect = compute_tv_viewport();
        if (rect.w <= 0.0f || rect.h <= 0.0f) return 0;
        sx = static_cast<int>(rect.x + (static_cast<float>(x) + 0.5f) * rect.w /
                                       static_cast<float>(std::max(1, s_viewport_width)));
        sy = static_cast<int>(rect.y + (static_cast<float>(y) + 0.5f) * rect.h /
                                       static_cast<float>(std::max(1, s_viewport_height)));
    }
    if (sx < 0 || sy < 0 || static_cast<std::uint32_t>(sx) >= src->width ||
        static_cast<std::uint32_t>(sy) >= src->height) {
        return 0;
    }

    GX2Surface dst{};
    const std::uint32_t *words = nullptr;
    if (!copy_gx2_surface_to_linear(*src, dst, words)) {
        return 0;
    }
    return rgba8_be_to_argb(words[static_cast<std::size_t>(sy) * dst.pitch + static_cast<std::size_t>(sx)]);
}

std::uint32_t gx2_gpu_pixel(int x, int y) {
    return gx2_gpu_surface_pixel(s_bound_surface_id, x, y);
}

bool gx2_gpu_readback(int width, int height, std::span<std::uint32_t> pixels) noexcept {
    if (!s_initialized || width <= 0 || height <= 0 ||
        pixels.size() < static_cast<std::size_t>(width) * static_cast<std::size_t>(height)) {
        return false;
    }

    bool is_main = false;
    const GX2Surface *src = resolve_target_surface(s_bound_surface_id, is_main);
    if (!src) return false;

    GX2Surface dst{};
    const std::uint32_t *words = nullptr;
    if (!copy_gx2_surface_to_linear(*src, dst, words)) {
        return false;
    }

    if (!is_main && static_cast<int>(dst.width) == width && static_cast<int>(dst.height) == height) {
        for (int row = 0; row < height; ++row) {
            const std::uint32_t *src_row = words + static_cast<std::size_t>(row) * dst.pitch;
            std::uint32_t *dst_row = pixels.data() + static_cast<std::size_t>(row) * static_cast<std::size_t>(width);
            for (int col = 0; col < width; ++col) {
                dst_row[col] = rgba8_be_to_argb(src_row[col]);
            }
        }
        return true;
    }

    const TvViewportRect rect = is_main ? compute_tv_viewport()
                                      : TvViewportRect{0.0f, 0.0f, static_cast<float>(dst.width),
                                                       static_cast<float>(dst.height),
                                                       static_cast<float>(dst.width),
                                                       static_cast<float>(dst.height)};
    for (int row = 0; row < height; ++row) {
        const int sy = std::clamp(
            static_cast<int>(rect.y + (static_cast<float>(row) + 0.5f) * rect.h / static_cast<float>(height)),
            0, static_cast<int>(dst.height) - 1);
        const std::uint32_t *src_row = words + static_cast<std::size_t>(sy) * dst.pitch;
        std::uint32_t *dst_row = pixels.data() + static_cast<std::size_t>(row) * static_cast<std::size_t>(width);
        for (int col = 0; col < width; ++col) {
            const int sx = std::clamp(
                static_cast<int>(rect.x + (static_cast<float>(col) + 0.5f) * rect.w / static_cast<float>(width)),
                0, static_cast<int>(dst.width) - 1);
            dst_row[col] = rgba8_be_to_argb(src_row[sx]);
        }
    }
    return true;
}

void gx2_gpu_box_batch_begin() {
    s_box_batch_active = true;
}

void gx2_gpu_box_batch_end() {
    s_box_batch_active = false;
}

void gx2_gpu_set_viewport(int width, int height) {
    if (width <= 0 || height <= 0) return;
    if (s_bound_surface_id == 0) {
        s_main_width = width;
        s_main_height = height;
    }
    if (s_viewport_width == width && s_viewport_height == height) return;
    if (s_initialized) {
        gx2_gpu_flush();
    }
    s_viewport_width = width;
    s_viewport_height = height;
    if (s_initialized) {
        if (s_bound_surface_id == 0) {
            if (s_in_render) {
                set_tv_viewport_and_scissor();
            }
        } else {
            GX2SetViewport(0.0f, 0.0f, static_cast<float>(width), static_cast<float>(height), 0.0f, 1.0f);
            GX2SetScissor(0, 0, static_cast<std::uint32_t>(width), static_cast<std::uint32_t>(height));
        }
        if (s_batcher.is_active()) {
            s_batcher.set_projection(Gx2Mat4::ortho(0.0f,
                                                    static_cast<float>(width),
                                                    static_cast<float>(height),
                                                    0.0f));
        }
    }
}

void gx2_gpu_set_blend_enable(bool enabled) {
    s_blend_enabled = enabled;
    s_batcher.set_blend_enable(enabled);
}

void gx2_gpu_set_blend_mode(int src_rgb, int dst_rgb, int src_a, int dst_a, int eq_rgb, int eq_a) {
    s_blend_src_rgb = src_rgb;
    s_blend_dst_rgb = dst_rgb;
    s_blend_src_a = src_a;
    s_blend_dst_a = dst_a;
    s_blend_eq_rgb = eq_rgb;
    s_blend_eq_a = eq_a;
    s_batcher.set_blend_mode(src_rgb, dst_rgb, src_a, dst_a, eq_rgb, eq_a);
}

void gx2_gpu_set_alpha_test(bool enabled, float ref) {
    s_alpha_test_enabled = enabled;
    s_alpha_test_ref = ref;
    s_batcher.set_alpha_test(enabled, ref);
}

void gx2_gpu_set_color_mask(bool r, bool g, bool b, bool a) {
    s_color_mask_r = r;
    s_color_mask_g = g;
    s_color_mask_b = b;
    s_color_mask_a = a;
    s_batcher.set_color_mask(r, g, b, a);
}

void gx2_gpu_set_frame_number(std::size_t frame) {
    s_current_frame = frame;
}

std::size_t gx2_gpu_flush_draw_calls() {
    return s_flush_draw_calls;
}

std::size_t gx2_gpu_frame_draw_calls() {
    return s_frame_draw_calls;
}

std::uint32_t gx2_gpu_last_texture_id() {
    return s_last_texture_id;
}

std::vector<std::uint32_t> gx2_gpu_textures_used() {
    return s_textures_used;
}

std::uint32_t gx2_gpu_surface_create(int width, int height) {
    if (!ensure_initialized() || width <= 0 || height <= 0) return 0;

    auto surf = std::make_unique<Gx2Surface>();
    surf->width = width;
    surf->height = height;
    surf->texture_id = s_next_texture_id++;

    auto &cb = surf->color_buffer;
    std::memset(&cb, 0, sizeof(cb));
    cb.surface.dim = GX2_SURFACE_DIM_TEXTURE_2D;
    cb.surface.width = static_cast<std::uint32_t>(width);
    cb.surface.height = static_cast<std::uint32_t>(height);
    cb.surface.depth = 1;
    cb.surface.mipLevels = 1;
    cb.surface.format = GX2_SURFACE_FORMAT_UNORM_R8_G8_B8_A8;
    cb.surface.aa = GX2_AA_MODE1X;
    cb.surface.use = GX2_SURFACE_USE_TEXTURE_COLOR_BUFFER_TV;
    cb.surface.tileMode = GX2_TILE_MODE_DEFAULT;
    cb.viewMip = 0;
    cb.viewFirstSlice = 0;
    cb.viewNumSlices = 1;
    GX2CalcSurfaceSizeAndAlignment(&cb.surface);
    GX2InitColorBufferRegs(&cb);
    if (cb.surface.imageSize == 0) return 0;

    const std::size_t align = cb.surface.alignment ? cb.surface.alignment : 64u;
    const std::size_t alloc_size = ((cb.surface.imageSize + align - 1u) / align) * align;
    surf->image = static_cast<std::uint8_t *>(memalign(align, alloc_size));
    if (!surf->image) return 0;
    std::memset(surf->image, 0, cb.surface.imageSize);
    DCFlushRange(surf->image, cb.surface.imageSize);
    GX2Invalidate(static_cast<GX2InvalidateMode>(GX2_INVALIDATE_MODE_COLOR_BUFFER |
                                                 GX2_INVALIDATE_MODE_TEXTURE),
                  surf->image, cb.surface.imageSize);
    cb.surface.image = surf->image;

    auto &tex = surf->texture;
    std::memset(&tex, 0, sizeof(tex));
    tex.surface = cb.surface;
    tex.surface.use = GX2_SURFACE_USE_TEXTURE;
    tex.viewFirstMip = 0;
    tex.viewNumMips = 1;
    tex.viewFirstSlice = 0;
    tex.viewNumSlices = 1;
    tex.compMap = 0x00010203u;
    GX2InitTextureRegs(&tex);

    const std::uint32_t id = s_next_surface_id++;
    s_surfaces[id] = std::move(surf);
    return id;
}

void gx2_gpu_surface_destroy(std::uint32_t surface_id) {
    if (surface_id == 0) return;
    auto it = s_surfaces.find(surface_id);
    if (it == s_surfaces.end()) return;
    if (s_bound_surface_id == surface_id) {
        gx2_gpu_surface_bind(0, s_main_width, s_main_height);
    } else {
        gx2_gpu_flush();
    }
    GX2DrawDone();
    s_batcher.forget_texture(&it->second->texture);
    if (it->second->image) {
        std::free(it->second->image);
    }
    s_surfaces.erase(it);
}

void gx2_gpu_surface_bind(std::uint32_t surface_id, int width, int height) {
    if (!ensure_initialized()) return;
    if (surface_id != 0 && s_surfaces.find(surface_id) == s_surfaces.end()) {
        return;
    }
    if (surface_id == 0) {
        if (width > 0) s_main_width = width;
        if (height > 0) s_main_height = height;
    }
    int target_w = width > 0 ? width : s_main_width;
    int target_h = height > 0 ? height : s_main_height;
    if (surface_id != 0) {
        const auto &surf = s_surfaces.at(surface_id);
        target_w = surf->width;
        target_h = surf->height;
    }
    if (s_bound_surface_id == surface_id && s_viewport_width == target_w && s_viewport_height == target_h) {
        return;
    }
    const bool was_batcher_active = s_batcher.is_active();
    gx2_gpu_flush();
    if (was_batcher_active) {
        s_batcher.end();
    }
    invalidate_bound_surface_if_dirty();

    if (surface_id == 0) {
        s_bound_surface_id = 0;
        if (GX2ColorBuffer *tv = WHBGfxGetTVColourBuffer()) {
            GX2SetColorBuffer(tv, GX2_RENDER_TARGET_0);
        }
        s_viewport_width = target_w;
        s_viewport_height = target_h;
        set_tv_viewport_and_scissor();
    } else {
        auto it = s_surfaces.find(surface_id);
        if (it == s_surfaces.end()) return;
        s_bound_surface_id = surface_id;
        GX2SetColorBuffer(&it->second->color_buffer, GX2_RENDER_TARGET_0);
        s_viewport_width = target_w;
        s_viewport_height = target_h;
        GX2SetViewport(0.0f, 0.0f, static_cast<float>(s_viewport_width), static_cast<float>(s_viewport_height),
                       0.0f, 1.0f);
        GX2SetScissor(0, 0, static_cast<std::uint32_t>(s_viewport_width),
                      static_cast<std::uint32_t>(s_viewport_height));
    }

    if (s_in_render || was_batcher_active) {
        s_batcher.begin(Gx2Mat4::ortho(0.0f,
                                       static_cast<float>(std::max(1, s_viewport_width)),
                                       static_cast<float>(std::max(1, s_viewport_height)),
                                       0.0f));
        apply_mirrored_state_to_batcher();
    }
    s_dirty = false;
    s_surface_dirty = false;
}

void gx2_gpu_surface_clear(std::uint32_t argb) {
    if (!ensure_initialized()) return;
    int clear_w = s_viewport_width;
    int clear_h = s_viewport_height;
    if (s_bound_surface_id != 0) {
        auto it = s_surfaces.find(s_bound_surface_id);
        if (it == s_surfaces.end()) return;
        clear_w = it->second->width;
        clear_h = it->second->height;
    } else if (!s_in_render) {
        return;
    }

    ensure_batch_started();
    const bool prev_blend = s_batcher.blend_enabled();
    const bool prev_alpha_test = s_batcher.alpha_test_enabled();
    const float prev_alpha_ref = s_batcher.alpha_test_ref();
    s_batcher.set_blend_enable(false);
    s_batcher.set_alpha_test(false, 0.0f);
    const std::uint32_t rgba = ((argb & 0x00ffffffu) << 8) | ((argb >> 24) & 0xffu);
    s_batcher.draw_quad(nullptr, 0.0f, 0.0f,
                        static_cast<float>(clear_w),
                        static_cast<float>(clear_h),
                        0.0f, 0.0f, 0.0f, 0.0f, rgba, 0.0f);
    s_batcher.set_alpha_test(prev_alpha_test, prev_alpha_ref);
    s_batcher.set_blend_enable(prev_blend);
    mark_draw_dirty();
}

bool gx2_gpu_surface_draw(std::uint32_t surface_id,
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
    if (surface_id == 0 || surface_id == s_bound_surface_id) {
        return false;
    }
    auto it = s_surfaces.find(surface_id);
    if (it == s_surfaces.end()) {
        return false;
    }
    if ((opacity <= 0.0 && is_default_alpha_blend()) ||
        width <= 0.0 || height <= 0.0 || dw == 0.0 || dh == 0.0) {
        return true;
    }

    if (!s_in_render && s_bound_surface_id == 0) {
        gx2_gpu_begin();
    }
    ensure_batch_started();
    const float sw = static_cast<float>(it->second->width);
    const float sh = static_cast<float>(it->second->height);
    const float u0 = static_cast<float>(left) / sw;
    const float v0 = static_cast<float>(top) / sh;
    const float u1 = static_cast<float>(left + width) / sw;
    const float v1 = static_cast<float>(top + height) / sh;

    record_texture_used(it->second->texture_id);
    s_batcher.draw_quad(&it->second->texture,
                        static_cast<float>(x),
                        static_cast<float>(y),
                        static_cast<float>(dw),
                        static_cast<float>(dh),
                        u0, v0, u1, v1,
                        tint_opacity_to_rgba(tint, opacity),
                        static_cast<float>(angle));
    mark_draw_dirty();
    return true;
}

bool gx2_gpu_shader_compile(int id,
                            std::string_view name,
                            std::string_view glsl_es_vertex,
                            std::string_view glsl_es_fragment,
                            std::string_view glsl_vertex,
                            std::string_view glsl_fragment) {
    // GX2 uses precompiled GFD binary shaders; runtime GLSL compilation is unsupported.
    (void)id;
    (void)name;
    (void)glsl_es_vertex;
    (void)glsl_es_fragment;
    (void)glsl_vertex;
    (void)glsl_fragment;
    return false;
}

bool gx2_gpu_shader_is_compiled(int id) {
    (void)id;
    return false;
}

void gx2_gpu_shader_set(int id) {
    (void)id;
    s_batcher.set_shader(-1);
}

void gx2_gpu_shader_set_uniform_f(int id, std::string_view name, std::span<const double> values) {
    (void)id;
    (void)name;
    (void)values;
}

void gx2_gpu_shader_set_uniform_i(int id, std::string_view name, std::span<const double> values) {
    (void)id;
    (void)name;
    (void)values;
}

void gx2_gpu_shader_bind_texture_stage(int id,
                                       std::string_view sampler_name,
                                       std::uint64_t image_key,
                                       std::span<const std::uint32_t> pixels,
                                       int width,
                                       int height,
                                       std::uint32_t surface_id) {
    (void)id;
    (void)sampler_name;
    (void)image_key;
    (void)pixels;
    (void)width;
    (void)height;
    (void)surface_id;
}

} // namespace regml::gx2
