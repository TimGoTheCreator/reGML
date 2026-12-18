#include "gpu.hpp"

#if REGML_DSI
#include "lookup.hpp"
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <list>
#include <nds.h>
#include <unordered_map>
#include <vector>

namespace regml {
namespace {

constexpr double kPi = 3.14159265358979323846;

constexpr std::array<std::uint8_t, 32> kLumToPal = []() {
    std::array<std::uint8_t, 32> arr{};
    for (int i = 0; i < 32; ++i) {
        arr[i] = static_cast<std::uint8_t>(1 + (i * 14 + 15) / 31);
    }
    return arr;
}();

// DS 3D vertices use 4.12 fixed-point (v16, range [-8.0, +7.99975]).
// Scaling modelview by 128 allows viewport coordinates up to ~1023 pixels.
constexpr int kCoordScale = 128;
constexpr double kV16PerPixel = 4096.0 / static_cast<double>(kCoordScale);
constexpr v16 kMinDepthV16 = -3686; // -0.90 in 4.12
constexpr v16 kMaxDepthV16 = 3686;  // +0.90 in 4.12

constexpr std::size_t kMaxTexVramBytes = 352 * 1024;
constexpr std::size_t kMaxSingleTexBytes = 128 * 1024;
constexpr std::size_t kMaxCachedTextures = 512;

struct CachedTexture {
    int gl_id = 0;
    int tex_w = 0;
    int tex_h = 0;
    int orig_w = 0;
    int orig_h = 0;
    int used_w = 0;
    int used_h = 0;
    std::size_t bytes = 0;
    std::size_t last_used_frame = 0;
    std::list<std::uint64_t>::iterator lru_it;
};

struct Color4 {
    std::uint8_t r = 255;
    std::uint8_t g = 255;
    std::uint8_t b = 255;
    std::uint8_t a = 255;
};

bool s_hw_initialized = false;
bool s_in_frame = false;
int s_viewport_w = render_width;
int s_viewport_h = render_height;
float s_viewport_wf = static_cast<float>(render_width);
float s_viewport_hf = static_cast<float>(render_height);
bool s_blend_enabled = true;
bool s_alpha_test_enabled = false;
float s_alpha_test_ref = 0.0f;
std::uint32_t s_poly_id = 1;
v16 s_current_depth = kMinDepthV16;

bool s_tint_cache_valid = false;
unsigned s_last_tint = 0;
double s_last_opacity = -1.0;
Color4 s_last_color4{};
std::uint32_t s_last_color_key = 0;
std::uint32_t s_last_alpha5 = 0;
std::uint32_t s_last_poly_fmt = 0;
bool s_last_visible = false;

std::size_t s_frame_seq = 1;
std::size_t s_current_frame = 0;
std::size_t s_frame_draw_calls = 0;
std::size_t s_flush_draw_calls = 0;
std::uint32_t s_last_texture_id = 0;
std::vector<std::uint32_t> s_textures_used;

std::unordered_map<std::uint64_t, CachedTexture> s_tex_cache;
std::list<std::uint64_t> s_tex_lru;
std::size_t s_tex_vram_bytes = 0;
std::uint64_t s_last_cache_key = 0;
CachedTexture *s_last_cache_tex = nullptr;
int s_bound_gl_id = -1;
std::uint32_t s_bound_poly_fmt = 0xFFFFFFFFu;
std::uint32_t s_bound_color = 0xFFFFFFFFu;
std::vector<int> s_pending_delete_textures;
std::vector<int> s_prev_delete_textures;

[[nodiscard]] inline v16 to_v16(float coord) noexcept {
    const float scaled = coord * static_cast<float>(kV16PerPixel);
    const long v = static_cast<long>(scaled >= 0.0f ? scaled + 0.5f : scaled - 0.5f);
    return static_cast<v16>(std::clamp(v, -32768L, 32767L));
}

[[nodiscard]] inline t16 to_t16_prescaled(float scaled) noexcept {
    const long v = static_cast<long>(scaled >= 0.0f ? scaled + 0.5f : scaled - 0.5f);
    return static_cast<t16>(std::clamp(v, -32768L, 32767L));
}

[[nodiscard]] inline t16 to_t16(float texel) noexcept {
    return to_t16_prescaled(texel * 16.0f);
}

[[nodiscard]] v16 next_depth() noexcept {
    const v16 d = s_current_depth;
    if (s_current_depth < kMaxDepthV16) {
        ++s_current_depth;
    }
    return d;
}

[[nodiscard]] Color4 unpack_argb(std::uint32_t argb) noexcept {
    return {
        static_cast<std::uint8_t>((argb >> 16) & 0xFFu),
        static_cast<std::uint8_t>((argb >> 8) & 0xFFu),
        static_cast<std::uint8_t>(argb & 0xFFu),
        static_cast<std::uint8_t>((argb >> 24) & 0xFFu),
    };
}

[[nodiscard]] Color4 unpack_tint_opacity(unsigned tint, double opacity) noexcept {
    const auto a = static_cast<std::uint8_t>(std::clamp(static_cast<float>(opacity), 0.0f, 1.0f) * 255.0f + 0.5f);
    return {
        static_cast<std::uint8_t>((tint >> 16) & 0xFFu),
        static_cast<std::uint8_t>((tint >> 8) & 0xFFu),
        static_cast<std::uint8_t>(tint & 0xFFu),
        a,
    };
}

[[nodiscard]] std::uint32_t make_poly_fmt(std::uint8_t alpha8, bool &visible) noexcept {
    if (!s_blend_enabled) {
        visible = true;
        return POLY_ALPHA(31) | POLY_CULL_NONE | POLY_ID(0);
    }
    const std::uint32_t alpha5 = (static_cast<std::uint32_t>(alpha8) * 31u + 127u) / 255u;
    if (alpha5 == 0u) {
        // POLY_ALPHA(0) renders wireframe on DS hardware; skip invisible geometry instead.
        visible = false;
        return 0u;
    }
    visible = true;
    if (alpha5 < 31u) {
        const std::uint32_t id = s_poly_id;
        s_poly_id = (s_poly_id >= 62u) ? 1u : (s_poly_id + 1u);
        return POLY_ALPHA(alpha5) | POLY_CULL_NONE | POLY_ID(id);
    }
    return POLY_ALPHA(31) | POLY_CULL_NONE | POLY_ID(0);
}

[[nodiscard]] int next_pow2_clamped(int val, int min_dim, int max_dim) noexcept {
    int p = min_dim;
    while (p < val && p < max_dim) {
        p <<= 1;
    }
    return std::clamp(p, min_dim, max_dim);
}

[[nodiscard]] int to_ds_tex_size_enum(int dim) noexcept {
    switch (dim) {
    case 8: return TEXTURE_SIZE_8;
    case 16: return TEXTURE_SIZE_16;
    case 32: return TEXTURE_SIZE_32;
    case 64: return TEXTURE_SIZE_64;
    case 128: return TEXTURE_SIZE_128;
    case 256: return TEXTURE_SIZE_256;
    case 512: return TEXTURE_SIZE_512;
    case 1024: return TEXTURE_SIZE_1024;
    default: return TEXTURE_SIZE_8;
    }
}

[[nodiscard]] std::uint16_t argb_to_rgb5a1(std::uint32_t px) noexcept {
    const std::uint32_t a = (px >> 24) & 0xFFu;
    if (a < 128u) {
        return 0u;
    }
    const std::uint32_t r = (px >> 19) & 0x1Fu;
    const std::uint32_t g = (px >> 11) & 0x1Fu;
    const std::uint32_t b = (px >> 3) & 0x1Fu;
    return static_cast<std::uint16_t>(RGB15(r, g, b) | BIT(15));
}

void apply_alpha_test_hw() noexcept {
    glEnable(GL_ALPHA_TEST);
    if (!s_alpha_test_enabled) {
        // Keep alpha test enabled with threshold 0 so A=0 texels in RGB5A1 textures
        // never write depth or draw black cutouts when blending is disabled.
        glAlphaFunc(0);
        return;
    }
    const int ref5 = static_cast<int>(std::clamp(s_alpha_test_ref, 0.0f, 1.0f) * 31.0f + 0.5f);
    glAlphaFunc(std::clamp(ref5, 0, 31));
}

void apply_matrices() noexcept {
    // Express the orthographic bounds in kCoordScale-divided units (1/128th of a pixel)
    // so glOrthof32's 20.12 fixed-point reciprocal keeps full precision for 640x480.
    const int ortho_w = std::max(1, (s_viewport_w << 12) / kCoordScale);
    const int ortho_h = std::max(1, (s_viewport_h << 12) / kCoordScale);
    glMatrixMode(GL_PROJECTION);
    glLoadIdentity();
    glOrthof32(0, ortho_w, ortho_h, 0, inttof32(-1), inttof32(1));
    glMatrixMode(GL_TEXTURE);
    glLoadIdentity();
    glMatrixMode(GL_MODELVIEW);
    glLoadIdentity();
}

void init_hw_slow() noexcept {
    lcdMainOnTop();
    videoSetMode(MODE_0_3D);

    vramSetBankA(VRAM_A_TEXTURE);
    vramSetBankB(VRAM_B_TEXTURE);
    vramSetBankD(VRAM_D_TEXTURE);
    vramSetBankE(VRAM_E_TEX_PALETTE);

    glInit();
    glLockVRAMBank(VRAM_C);
    glEnable(GL_TEXTURE_2D | (s_blend_enabled ? GL_BLEND : 0));
    apply_alpha_test_hw();
    glClearColor(2, 2, 6, 31);
    glClearPolyID(63);
    glClearDepth(0x7FFF);
    glViewport(0, 0, 255, 191);
    apply_matrices();
    glFlush(0);
    swiWaitForVBlank();

    s_hw_initialized = true;
}

inline void ensure_hw_initialized() noexcept {
    if (!s_hw_initialized) [[unlikely]] {
        init_hw_slow();
    }
}

void flush_pending_deletes() noexcept {
    // Wait one full rasterization frame before reusing VRAM of retired textures.
    if (!s_prev_delete_textures.empty()) {
        glDeleteTextures(static_cast<int>(s_prev_delete_textures.size()), s_prev_delete_textures.data());
        s_prev_delete_textures.clear();
    }
    s_prev_delete_textures.swap(s_pending_delete_textures);
}

bool evict_one_stale_lru() noexcept {
    for (auto it = s_tex_lru.rbegin(); it != s_tex_lru.rend(); ++it) {
        const auto found = s_tex_cache.find(*it);
        if (found == s_tex_cache.end()) {
            s_tex_lru.erase(std::next(it).base());
            return true;
        }
        if (found->second.last_used_frame + 2 <= s_frame_seq) {
            int gl_id = found->second.gl_id;
            if (s_last_cache_key == *it) {
                s_last_cache_key = 0;
                s_last_cache_tex = nullptr;
            }
            s_tex_vram_bytes = (s_tex_vram_bytes >= found->second.bytes) ? (s_tex_vram_bytes - found->second.bytes) : 0;
            s_tex_cache.erase(found);
            s_tex_lru.erase(std::next(it).base());
            if (gl_id > 0) {
                glDeleteTextures(1, &gl_id);
            }
            return true;
        }
    }
    return false;
}

void evict_one_lru(bool immediate = false) noexcept {
    if (evict_one_stale_lru() || s_tex_lru.empty()) {
        return;
    }
    const std::uint64_t oldest_key = s_tex_lru.back();
    s_tex_lru.pop_back();
    if (s_last_cache_key == oldest_key) {
        s_last_cache_key = 0;
        s_last_cache_tex = nullptr;
    }
    const auto it = s_tex_cache.find(oldest_key);
    if (it != s_tex_cache.end()) {
        if (it->second.gl_id > 0) {
            if (immediate) {
                int gl_id = it->second.gl_id;
                glDeleteTextures(1, &gl_id);
            } else {
                s_pending_delete_textures.push_back(it->second.gl_id);
            }
        }
        s_tex_vram_bytes = (s_tex_vram_bytes >= it->second.bytes) ? (s_tex_vram_bytes - it->second.bytes) : 0;
        s_tex_cache.erase(it);
    }
}

bool upload_rgb5a1_texture(std::span<const std::uint32_t> pixels,
                           int stride,
                           int left,
                           int top,
                           int width,
                           int height,
                           int &out_gl_id,
                           int &out_tex_w,
                           int &out_tex_h,
                           int &out_used_w,
                           int &out_used_h,
                           std::size_t &out_bytes) {
    if (width <= 0 || height <= 0 || stride <= 0 || pixels.empty()) {
        return false;
    }
    ensure_hw_initialized();

    int tex_w = next_pow2_clamped(width, 8, 512);
    int tex_h = next_pow2_clamped(height, 8, 512);
    while (static_cast<std::size_t>(tex_w) * static_cast<std::size_t>(tex_h) * sizeof(std::uint16_t) > kMaxSingleTexBytes &&
           (tex_w > 8 || tex_h > 8)) {
        if (static_cast<std::uint64_t>(tex_w) * static_cast<std::uint64_t>(height) >=
                static_cast<std::uint64_t>(tex_h) * static_cast<std::uint64_t>(width) &&
            tex_w > 8) {
            tex_w >>= 1;
        } else if (tex_h > 8) {
            tex_h >>= 1;
        } else {
            tex_w >>= 1;
        }
    }

    int gl_id = 0;
    glGenTextures(1, &gl_id);
    if (gl_id <= 0) {
        return false;
    }
    s_bound_gl_id = gl_id;
    glBindTexture(0, gl_id);

    const std::size_t total_src = pixels.size();
    static std::vector<std::uint16_t> buf;

    for (int attempt = 0; attempt < 2; ++attempt) {
        const int used_w = (width > tex_w) ? tex_w : width;
        const int used_h = (height > tex_h) ? tex_h : height;
        const std::size_t tex_bytes =
            static_cast<std::size_t>(tex_w) * static_cast<std::size_t>(tex_h) * sizeof(std::uint16_t);

        while (!s_tex_lru.empty() &&
               (s_tex_cache.size() >= kMaxCachedTextures || s_tex_vram_bytes + tex_bytes > kMaxTexVramBytes)) {
            if (!evict_one_stale_lru()) {
                evict_one_lru();
            }
        }

        const std::size_t tex_pixels = static_cast<std::size_t>(tex_w) * static_cast<std::size_t>(tex_h);
        if (used_w == tex_w && used_h == tex_h) {
            buf.resize(tex_pixels);
        } else {
            buf.assign(tex_pixels, 0u);
        }
        const bool resample_x = (used_w != width);
        const bool resample_y = (used_h != height);
        const bool fast_bounds = !resample_x && !resample_y && left >= 0 && top >= 0 && left + used_w <= stride;

        for (int dy = 0; dy < used_h; ++dy) {
            const int sy = resample_y ? (dy * height / used_h) : dy;
            const int row = top + sy;
            if (row < 0) {
                continue;
            }
            const std::size_t row_off = static_cast<std::size_t>(row) * static_cast<std::size_t>(stride);
            if (row_off >= total_src) {
                break;
            }
            std::uint16_t *dst_row = buf.data() + static_cast<std::size_t>(dy) * static_cast<std::size_t>(tex_w);
            if (fast_bounds && row_off + static_cast<std::size_t>(left + used_w) <= total_src) {
                const std::uint32_t *src_row = pixels.data() + row_off + static_cast<std::size_t>(left);
                for (int dx = 0; dx < used_w; ++dx) {
                    dst_row[dx] = argb_to_rgb5a1(src_row[dx]);
                }
            } else {
                for (int dx = 0; dx < used_w; ++dx) {
                    const int sx = resample_x ? (dx * width / used_w) : dx;
                    const int col = left + sx;
                    if (col < 0 || col >= stride) {
                        continue;
                    }
                    const std::size_t idx = row_off + static_cast<std::size_t>(col);
                    if (idx < total_src) {
                        dst_row[dx] = argb_to_rgb5a1(pixels[idx]);
                    }
                }
            }
        }

        const int size_x = to_ds_tex_size_enum(tex_w);
        const int size_y = to_ds_tex_size_enum(tex_h);
        DC_FlushRange(buf.data(), tex_bytes);
        int ok = glTexImage2D(0, 0, GL_RGBA, size_x, size_y, 0, TEXGEN_OFF, buf.data());
        if (ok == 0 && !s_pending_delete_textures.empty()) {
            glDeleteTextures(static_cast<int>(s_pending_delete_textures.size()), s_pending_delete_textures.data());
            s_pending_delete_textures.clear();
            ok = glTexImage2D(0, 0, GL_RGBA, size_x, size_y, 0, TEXGEN_OFF, buf.data());
        }
        while (ok == 0 && !s_tex_lru.empty()) {
            if (!evict_one_stale_lru()) {
                evict_one_lru(true);
            }
            ok = glTexImage2D(0, 0, GL_RGBA, size_x, size_y, 0, TEXGEN_OFF, buf.data());
        }
        if (ok != 0) {
            out_gl_id = gl_id;
            out_tex_w = tex_w;
            out_tex_h = tex_h;
            out_used_w = used_w;
            out_used_h = used_h;
            out_bytes = tex_bytes;
            return true;
        }
        if (tex_bytes <= 64 * 1024 || (tex_w <= 8 && tex_h <= 8)) {
            break;
        }
        if (tex_w >= tex_h && tex_w > 8) {
            tex_w >>= 1;
        } else if (tex_h > 8) {
            tex_h >>= 1;
        }
    }

    glDeleteTextures(1, &gl_id);
    return false;
}

void draw_textured_quad_internal(int gl_id,
                                 int used_w,
                                 int used_h,
                                 double x,
                                 double y,
                                 double dw,
                                 double dh,
                                 float u0,
                                 float v0,
                                 float u1,
                                 float v1,
                                 double angle,
                                 unsigned tint,
                                 double opacity) noexcept {
    if (gl_id <= 0 || dw == 0.0 || dh == 0.0) {
        return;
    }
    float fx = static_cast<float>(x);
    float fy = static_cast<float>(y);
    const float fdw = static_cast<float>(dw);
    const float fdh = static_cast<float>(dh);
    float fx2 = 0.0f;
    float fy2 = 0.0f;
    if (angle == 0.0) {
        fx2 = fx + fdw;
        fy2 = fy + fdh;
        const float fvw = s_viewport_wf;
        const float fvh = s_viewport_hf;
        const float min_x = (fdw >= 0.0f) ? fx : fx2;
        const float max_x = (fdw >= 0.0f) ? fx2 : fx;
        const float min_y = (fdh >= 0.0f) ? fy : fy2;
        const float max_y = (fdh >= 0.0f) ? fy2 : fy;
        if (max_x <= 0.0f || min_x >= fvw || max_y <= 0.0f || min_y >= fvh) {
            return;
        }
        if (min_x < -1023.0f || max_x > 1023.0f) {
            const float cx0 = std::clamp(fx, 0.0f, fvw);
            const float cx1 = std::clamp(fx2, 0.0f, fvw);
            if (cx0 == cx1) {
                return;
            }
            const float t0 = (cx0 - fx) / fdw;
            const float t1 = (cx1 - fx) / fdw;
            const float nu0 = u0 + (u1 - u0) * t0;
            const float nu1 = u0 + (u1 - u0) * t1;
            u0 = nu0;
            u1 = nu1;
            fx = cx0;
            fx2 = cx1;
        }
        if (min_y < -1023.0f || max_y > 1023.0f) {
            const float cy0 = std::clamp(fy, 0.0f, fvh);
            const float cy1 = std::clamp(fy2, 0.0f, fvh);
            if (cy0 == cy1) {
                return;
            }
            const float t0 = (cy0 - fy) / fdh;
            const float t1 = (cy1 - fy) / fdh;
            const float nv0 = v0 + (v1 - v0) * t0;
            const float nv1 = v0 + (v1 - v0) * t1;
            v0 = nv0;
            v1 = nv1;
            fy = cy0;
            fy2 = cy1;
        }
    }
    ensure_hw_initialized();
    Color4 c;
    std::uint32_t color_key = 0;
    std::uint32_t fmt = 0;
    bool visible = false;
    if (s_tint_cache_valid && s_last_tint == tint && s_last_opacity == opacity) {
        if (!s_last_visible) {
            return;
        }
        c = s_last_color4;
        color_key = s_last_color_key;
        if (s_blend_enabled && s_last_alpha5 < 31u) {
            const std::uint32_t id = s_poly_id;
            s_poly_id = (s_poly_id >= 62u) ? 1u : (s_poly_id + 1u);
            fmt = POLY_ALPHA(s_last_alpha5) | POLY_CULL_NONE | POLY_ID(id);
        } else {
            fmt = s_last_poly_fmt;
        }
    } else {
        c = unpack_tint_opacity(tint, opacity);
        color_key = (static_cast<std::uint32_t>(c.r) << 16) | (static_cast<std::uint32_t>(c.g) << 8) | c.b;
        fmt = make_poly_fmt(c.a, visible);
        s_tint_cache_valid = true;
        s_last_tint = tint;
        s_last_opacity = opacity;
        s_last_color4 = c;
        s_last_color_key = color_key;
        s_last_alpha5 = (static_cast<std::uint32_t>(c.a) * 31u + 127u) / 255u;
        s_last_poly_fmt = fmt;
        s_last_visible = visible;
        if (!visible) {
            return;
        }
    }

    if (s_bound_gl_id != gl_id) {
        s_bound_gl_id = gl_id;
        glBindTexture(0, gl_id);
    }
    if (s_bound_poly_fmt != fmt) {
        s_bound_poly_fmt = fmt;
        glPolyFmt(fmt);
    }
    if (s_bound_color != color_key) {
        s_bound_color = color_key;
        glColor3b(c.r, c.g, c.b);
    }

    t16 s0, t0, s1, t1;
    if (u0 == 0.0f && v0 == 0.0f && u1 == 1.0f && v1 == 1.0f) {
        s0 = 0;
        t0 = 0;
        s1 = static_cast<t16>(std::clamp(used_w << 4, -32768, 32767));
        t1 = static_cast<t16>(std::clamp(used_h << 4, -32768, 32767));
    } else {
        const float scale_w = static_cast<float>(used_w << 4);
        const float scale_h = static_cast<float>(used_h << 4);
        s0 = to_t16_prescaled(u0 * scale_w);
        t0 = to_t16_prescaled(v0 * scale_h);
        s1 = to_t16_prescaled(u1 * scale_w);
        t1 = to_t16_prescaled(v1 * scale_h);
    }
    const v16 z = next_depth();

    glBegin(GL_QUAD);
    if (angle == 0.0) {
        const v16 vx0 = to_v16(fx);
        const v16 vy0 = to_v16(fy);
        const v16 vx1 = to_v16(fx2);
        const v16 vy1 = to_v16(fy2);
        glTexCoord2t16(s0, t0);
        glVertex3v16(vx0, vy0, z);
        glTexCoord2t16(s1, t0);
        glVertex3v16(vx1, vy0, z);
        glTexCoord2t16(s1, t1);
        glVertex3v16(vx1, vy1, z);
        glTexCoord2t16(s0, t1);
        glVertex3v16(vx0, vy1, z);
    } else {
        const float rad = static_cast<float>(angle) * static_cast<float>(kPi / 180.0);
        const float cs = std::cos(rad);
        const float sn = std::sin(rad);
        const float wx = fdw * cs;
        const float wy = -fdw * sn;
        const float hx = fdh * sn;
        const float hy = fdh * cs;
        glTexCoord2t16(s0, t0);
        glVertex3v16(to_v16(fx), to_v16(fy), z);
        glTexCoord2t16(s1, t0);
        glVertex3v16(to_v16(fx + wx), to_v16(fy + wy), z);
        glTexCoord2t16(s1, t1);
        glVertex3v16(to_v16(fx + wx + hx), to_v16(fy + wy + hy), z);
        glTexCoord2t16(s0, t1);
        glVertex3v16(to_v16(fx + hx), to_v16(fy + hy), z);
    }
    glEnd();

    ++s_frame_draw_calls;
    ++s_flush_draw_calls;
    s_last_texture_id = static_cast<std::uint32_t>(gl_id);
}

inline void touch_lru(CachedTexture &tex) noexcept {
    if (tex.last_used_frame != s_frame_seq) {
        tex.last_used_frame = s_frame_seq;
        s_tex_lru.splice(s_tex_lru.begin(), s_tex_lru, tex.lru_it);
    }
}

inline CachedTexture *lookup_cached_tex(std::uint64_t key) noexcept {
    if (key == 0) {
        return nullptr;
    }
    if (s_last_cache_key == key && s_last_cache_tex != nullptr) {
        return s_last_cache_tex;
    }
    const auto it = s_tex_cache.find(key);
    if (it == s_tex_cache.end()) {
        return nullptr;
    }
    s_last_cache_key = key;
    s_last_cache_tex = &it->second;
    return s_last_cache_tex;
}

} // namespace

bool dsi_gpu_font_atlas_size(int width, int height, int &upload_w, int &upload_h) noexcept {
    if (width <= 0 || height <= 0) {
        return false;
    }
    struct CacheEntry {
        int w = 0;
        int h = 0;
        int uw = 0;
        int uh = 0;
        bool ok = false;
    };
    static CacheEntry cache[8];
    static unsigned next_slot = 0;
    for (const auto &entry : cache) {
        if (entry.w == width && entry.h == height) {
            if (!entry.ok) {
                return false;
            }
            upload_w = entry.uw;
            upload_h = entry.uh;
            return true;
        }
    }
    int result_w = 0;
    int result_h = 0;
    bool ok = false;
    const int direct_tex_w = next_pow2_clamped(width, 8, 1024);
    const int direct_tex_h = next_pow2_clamped(height, 8, 1024);
    const std::size_t direct_bytes =
        (static_cast<std::size_t>(direct_tex_w) * static_cast<std::size_t>(direct_tex_h)) / 2u;
    if (width <= direct_tex_w && height <= direct_tex_h && direct_bytes <= kMaxSingleTexBytes) {
        result_w = width;
        result_h = height;
        ok = true;
    } else {
        double best_score = -1.0;
        for (int tw = 8; tw <= 1024; tw <<= 1) {
            for (int th = 8; th <= 1024; th <<= 1) {
                const std::size_t bytes = (static_cast<std::size_t>(tw) * static_cast<std::size_t>(th)) / 2u;
                if (bytes > kMaxSingleTexBytes) {
                    continue;
                }
                // Scale both axes uniformly so downscaled glyphs keep their aspect ratio.
                const double scale = std::min({1.0, static_cast<double>(tw) / static_cast<double>(width),
                                               static_cast<double>(th) / static_cast<double>(height)});
                const int uw = std::max(1, static_cast<int>(std::lround(width * scale)));
                const int uh = std::max(1, static_cast<int>(std::lround(height * scale)));
                if (uw > tw || uh > th) {
                    continue;
                }
                const double score = static_cast<double>(uw) * static_cast<double>(uh);
                if (score > best_score) {
                    best_score = score;
                    result_w = uw;
                    result_h = uh;
                    ok = true;
                }
            }
        }
    }
    cache[next_slot] = CacheEntry{width, height, result_w, result_h, ok};
    next_slot = (next_slot + 1u) & 7u;
    if (!ok) {
        return false;
    }
    upload_w = result_w;
    upload_h = result_h;
    return true;
}

void dsi_gpu_begin() {
    ensure_hw_initialized();
    if (!s_in_frame) {
        s_in_frame = true;
        s_poly_id = 1;
        s_current_depth = kMinDepthV16;
        s_frame_draw_calls = 0;
        s_flush_draw_calls = 0;
        s_bound_gl_id = -1;
        s_bound_poly_fmt = 0xFFFFFFFFu;
        s_bound_color = 0xFFFFFFFFu;
        s_textures_used.clear();
        apply_matrices();
    }
}

void dsi_gpu_flush() {
    // Geometry commands are queued directly to GX FIFO; glFlush happens in present().
}

void dsi_gpu_presented() {
    s_in_frame = false;
    ++s_frame_seq;
    flush_pending_deletes();
    s_poly_id = 1;
    s_current_depth = kMinDepthV16;
}

void dsi_gpu_box(double x, double y, double width, double height, std::uint32_t rgba) {
    if (width <= 0.0 || height <= 0.0) {
        return;
    }
    const float fx = static_cast<float>(x);
    const float fy = static_cast<float>(y);
    const float fw = static_cast<float>(width);
    const float fh = static_cast<float>(height);
    const float fvw = s_viewport_wf;
    const float fvh = s_viewport_hf;
    const float cx0 = std::clamp(fx, 0.0f, fvw);
    const float cy0 = std::clamp(fy, 0.0f, fvh);
    const float cx1 = std::clamp(fx + fw, 0.0f, fvw);
    const float cy1 = std::clamp(fy + fh, 0.0f, fvh);
    if (cx1 <= cx0 || cy1 <= cy0) {
        return;
    }
    ensure_hw_initialized();
    const Color4 c = unpack_argb(rgba);
    if (s_frame_draw_calls == 0 && cx0 <= 0.0f && cy0 <= 0.0f &&
        cx1 >= fvw && cy1 >= fvh && c.a == 255) {
        glClearColor(c.r >> 3, c.g >> 3, c.b >> 3, 31);
    }
    bool visible = false;
    const std::uint32_t fmt = make_poly_fmt(c.a, visible);
    if (!visible) {
        return;
    }

    if (s_bound_gl_id != 0) {
        s_bound_gl_id = 0;
        glBindTexture(0, 0);
    }
    if (s_bound_poly_fmt != fmt) {
        s_bound_poly_fmt = fmt;
        glPolyFmt(fmt);
    }
    const std::uint32_t color_key =
        (static_cast<std::uint32_t>(c.r) << 16) | (static_cast<std::uint32_t>(c.g) << 8) | c.b;
    if (s_bound_color != color_key) {
        s_bound_color = color_key;
        glColor3b(c.r, c.g, c.b);
    }

    const v16 x0 = to_v16(cx0);
    const v16 y0 = to_v16(cy0);
    const v16 x1 = to_v16(cx1);
    const v16 y1 = to_v16(cy1);
    const v16 z = next_depth();

    glBegin(GL_QUAD);
    glVertex3v16(x0, y0, z);
    glVertex3v16(x1, y0, z);
    glVertex3v16(x1, y1, z);
    glVertex3v16(x0, y1, z);
    glEnd();

    ++s_frame_draw_calls;
    ++s_flush_draw_calls;
}

void dsi_gpu_box_batch_begin() {}

void dsi_gpu_box_batch_end() {}

void dsi_gpu_triangle(double x1, double y1, double x2, double y2, double x3, double y3, std::uint32_t rgba) {
    ensure_hw_initialized();
    const Color4 c = unpack_argb(rgba);
    bool visible = false;
    const std::uint32_t fmt = make_poly_fmt(c.a, visible);
    if (!visible) {
        return;
    }

    if (s_bound_gl_id != 0) {
        s_bound_gl_id = 0;
        glBindTexture(0, 0);
    }
    if (s_bound_poly_fmt != fmt) {
        s_bound_poly_fmt = fmt;
        glPolyFmt(fmt);
    }
    const std::uint32_t color_key =
        (static_cast<std::uint32_t>(c.r) << 16) | (static_cast<std::uint32_t>(c.g) << 8) | c.b;
    if (s_bound_color != color_key) {
        s_bound_color = color_key;
        glColor3b(c.r, c.g, c.b);
    }
    const v16 z = next_depth();

    glBegin(GL_TRIANGLES);
    glVertex3v16(to_v16(x1), to_v16(y1), z);
    glVertex3v16(to_v16(x2), to_v16(y2), z);
    glVertex3v16(to_v16(x3), to_v16(y3), z);
    glEnd();

    ++s_frame_draw_calls;
    ++s_flush_draw_calls;
}

void dsi_gpu_circle(double x, double y, double radius, bool outline, std::uint32_t rgba) {
    if (radius <= 0.0) {
        return;
    }
    ensure_hw_initialized();
    const Color4 c = unpack_argb(rgba);
    bool visible = false;
    const std::uint32_t fmt = make_poly_fmt(c.a, visible);
    if (!visible) {
        return;
    }

    constexpr int kSegments = 16;
    static constexpr float kCos16[kSegments] = {
        1.0000000f,  0.9238795f,  0.7071068f,  0.3826834f,
        0.0000000f, -0.3826834f, -0.7071068f, -0.9238795f,
       -1.0000000f, -0.9238795f, -0.7071068f, -0.3826834f,
        0.0000000f,  0.3826834f,  0.7071068f,  0.9238795f,
    };
    static constexpr float kSin16[kSegments] = {
        0.0000000f,  0.3826834f,  0.7071068f,  0.9238795f,
        1.0000000f,  0.9238795f,  0.7071068f,  0.3826834f,
        0.0000000f, -0.3826834f, -0.7071068f, -0.9238795f,
       -1.0000000f, -0.9238795f, -0.7071068f, -0.3826834f,
    };
    if (s_bound_gl_id != 0) {
        s_bound_gl_id = 0;
        glBindTexture(0, 0);
    }
    if (s_bound_poly_fmt != fmt) {
        s_bound_poly_fmt = fmt;
        glPolyFmt(fmt);
    }
    const std::uint32_t color_key =
        (static_cast<std::uint32_t>(c.r) << 16) | (static_cast<std::uint32_t>(c.g) << 8) | c.b;
    if (s_bound_color != color_key) {
        s_bound_color = color_key;
        glColor3b(c.r, c.g, c.b);
    }
    const v16 z = next_depth();
    const float fx = static_cast<float>(x);
    const float fy = static_cast<float>(y);
    const float fr = static_cast<float>(radius);

    if (!outline) {
        const v16 cx = to_v16(fx);
        const v16 cy = to_v16(fy);
        glBegin(GL_TRIANGLES);
        for (int i = 0; i < kSegments; ++i) {
            const int j = (i + 1) & 15;
            glVertex3v16(cx, cy, z);
            glVertex3v16(to_v16(fx + fr * kCos16[i]), to_v16(fy + fr * kSin16[i]), z);
            glVertex3v16(to_v16(fx + fr * kCos16[j]), to_v16(fy + fr * kSin16[j]), z);
        }
        glEnd();
    } else {
        const float inner = std::max(0.0f, fr - 1.0f);
        glBegin(GL_QUAD);
        for (int i = 0; i < kSegments; ++i) {
            const int j = (i + 1) & 15;
            const float c0 = kCos16[i];
            const float s0 = kSin16[i];
            const float c1 = kCos16[j];
            const float s1 = kSin16[j];
            glVertex3v16(to_v16(fx + inner * c0), to_v16(fy + inner * s0), z);
            glVertex3v16(to_v16(fx + fr * c0), to_v16(fy + fr * s0), z);
            glVertex3v16(to_v16(fx + fr * c1), to_v16(fy + fr * s1), z);
            glVertex3v16(to_v16(fx + inner * c1), to_v16(fy + inner * s1), z);
        }
        glEnd();
    }

    ++s_frame_draw_calls;
    ++s_flush_draw_calls;
}

void dsi_gpu_invalidate_cached_image(std::uint64_t key) {
    if (key == 0) {
        return;
    }
    if (s_last_cache_key == key) {
        s_last_cache_key = 0;
        s_last_cache_tex = nullptr;
    }
    const auto it = s_tex_cache.find(key);
    if (it == s_tex_cache.end()) {
        return;
    }
    if (it->second.gl_id > 0) {
        if (it->second.last_used_frame + 2 <= s_frame_seq) {
            int gl_id = it->second.gl_id;
            glDeleteTextures(1, &gl_id);
        } else {
            s_pending_delete_textures.push_back(it->second.gl_id);
        }
    }
    s_tex_vram_bytes = (s_tex_vram_bytes >= it->second.bytes) ? (s_tex_vram_bytes - it->second.bytes) : 0;
    s_tex_lru.erase(it->second.lru_it);
    s_tex_cache.erase(it);
}

bool dsi_gpu_has_cached_image(std::uint64_t key) {
    return lookup_cached_tex(key) != nullptr;
}

void dsi_gpu_preload_image(std::span<const std::uint32_t> pixels,
                           int stride,
                           int left,
                           int top,
                           int width,
                           int height,
                           std::uint64_t key) {
    if (key == 0) {
        return;
    }
    const auto existing = s_tex_cache.find(key);
    if (existing != s_tex_cache.end()) {
        touch_lru(existing->second);
        return;
    }

    int gl_id = 0;
    int tex_w = 0;
    int tex_h = 0;
    int used_w = 0;
    int used_h = 0;
    std::size_t bytes = 0;
    if (!upload_rgb5a1_texture(pixels, stride, left, top, width, height, gl_id, tex_w, tex_h, used_w, used_h, bytes)) {
        return;
    }

    s_tex_lru.push_front(key);
    s_tex_cache.emplace(
        key, CachedTexture{gl_id, tex_w, tex_h, width, height, used_w, used_h, bytes, s_frame_seq, s_tex_lru.begin()});
    s_tex_vram_bytes += bytes;
}

void dsi_gpu_preload_rgb5a1(std::span<const std::uint16_t> pixels,
                              int width,
                              int height,
                              std::uint64_t key) {
    if (key == 0 || width <= 0 || height <= 0 || pixels.size() < static_cast<std::size_t>(width) * height) {
        return;
    }
    const auto existing = s_tex_cache.find(key);
    if (existing != s_tex_cache.end()) {
        touch_lru(existing->second);
        return;
    }
    ensure_hw_initialized();

    int tex_w = next_pow2_clamped(width, 8, 512);
    int tex_h = next_pow2_clamped(height, 8, 512);
    while (static_cast<std::size_t>(tex_w) * static_cast<std::size_t>(tex_h) * sizeof(std::uint16_t) > kMaxSingleTexBytes &&
           (tex_w > 8 || tex_h > 8)) {
        if (static_cast<std::uint64_t>(tex_w) * static_cast<std::uint64_t>(height) >=
                static_cast<std::uint64_t>(tex_h) * static_cast<std::uint64_t>(width) &&
            tex_w > 8) {
            tex_w >>= 1;
        } else if (tex_h > 8) {
            tex_h >>= 1;
        } else {
            tex_w >>= 1;
        }
    }

    int gl_id = 0;
    glGenTextures(1, &gl_id);
    if (gl_id <= 0) {
        return;
    }
    s_bound_gl_id = gl_id;
    glBindTexture(0, gl_id);

    const int used_w = (width > tex_w) ? tex_w : width;
    const int used_h = (height > tex_h) ? tex_h : height;
    const std::size_t tex_bytes =
        static_cast<std::size_t>(tex_w) * static_cast<std::size_t>(tex_h) * sizeof(std::uint16_t);

    while (!s_tex_lru.empty() &&
           (s_tex_cache.size() >= kMaxCachedTextures || s_tex_vram_bytes + tex_bytes > kMaxTexVramBytes)) {
        if (!evict_one_stale_lru()) {
            evict_one_lru();
        }
    }

    const std::uint16_t *upload_ptr = pixels.data();
    static std::vector<std::uint16_t> pad_buf;
    if (used_w != tex_w || used_h != tex_h || used_w != width || used_h != height) {
        pad_buf.assign(static_cast<std::size_t>(tex_w) * static_cast<std::size_t>(tex_h), 0u);
        const bool resample_x = (used_w != width);
        const bool resample_y = (used_h != height);
        for (int dy = 0; dy < used_h; ++dy) {
            const int sy = resample_y ? (dy * height / used_h) : dy;
            const std::uint16_t *src_row = pixels.data() + static_cast<std::size_t>(sy) * static_cast<std::size_t>(width);
            std::uint16_t *dst_row = pad_buf.data() + static_cast<std::size_t>(dy) * static_cast<std::size_t>(tex_w);
            if (!resample_x) {
                std::copy_n(src_row, used_w, dst_row);
            } else {
                for (int dx = 0; dx < used_w; ++dx) {
                    dst_row[dx] = src_row[dx * width / used_w];
                }
            }
        }
        upload_ptr = pad_buf.data();
    }

    const int size_x = to_ds_tex_size_enum(tex_w);
    const int size_y = to_ds_tex_size_enum(tex_h);
    DC_FlushRange(const_cast<std::uint16_t *>(upload_ptr), tex_bytes);
    int ok = glTexImage2D(0, 0, GL_RGBA, size_x, size_y, 0, TEXGEN_OFF, upload_ptr);
    if (ok == 0 && !s_pending_delete_textures.empty()) {
        glDeleteTextures(static_cast<int>(s_pending_delete_textures.size()), s_pending_delete_textures.data());
        s_pending_delete_textures.clear();
        ok = glTexImage2D(0, 0, GL_RGBA, size_x, size_y, 0, TEXGEN_OFF, upload_ptr);
    }
    while (ok == 0 && !s_tex_lru.empty()) {
        if (!evict_one_stale_lru()) {
            evict_one_lru(true);
        }
        ok = glTexImage2D(0, 0, GL_RGBA, size_x, size_y, 0, TEXGEN_OFF, upload_ptr);
    }
    if (ok == 0 && !s_prev_delete_textures.empty()) {
        glDeleteTextures(static_cast<int>(s_prev_delete_textures.size()), s_prev_delete_textures.data());
        s_prev_delete_textures.clear();
        ok = glTexImage2D(0, 0, GL_RGBA, size_x, size_y, 0, TEXGEN_OFF, upload_ptr);
    }
    if (ok == 0) {
        glDeleteTextures(1, &gl_id);
        return;
    }

    s_tex_lru.push_front(key);
    s_tex_cache.emplace(
        key, CachedTexture{gl_id, tex_w, tex_h, width, height, used_w, used_h, tex_bytes, s_frame_seq, s_tex_lru.begin()});
    s_tex_vram_bytes += tex_bytes;
}

void dsi_gpu_preload_font_rgb5a1(std::span<const std::uint16_t> pixels,
                                   int width,
                                   int height,
                                   std::uint64_t key) {
    if (key == 0 || width <= 0 || height <= 0 ||
        pixels.size() < static_cast<std::size_t>(width) * static_cast<std::size_t>(height) ||
        dsi_gpu_has_cached_image(key)) {
        return;
    }
    ensure_hw_initialized();

    const int tex_w = next_pow2_clamped(width, 8, 1024);
    const int tex_h = next_pow2_clamped(height, 8, 1024);
    const std::size_t tex_bytes = (static_cast<std::size_t>(tex_w) * static_cast<std::size_t>(tex_h)) / 2u;
    if (width > tex_w || height > tex_h || tex_bytes > kMaxSingleTexBytes) {
        dsi_gpu_preload_rgb5a1(pixels, width, height, key);
        return;
    }

    int gl_id = 0;
    glGenTextures(1, &gl_id);
    if (gl_id <= 0) {
        dsi_gpu_preload_rgb5a1(pixels, width, height, key);
        return;
    }
    glBindTexture(0, gl_id);
    s_bound_gl_id = gl_id;

    while (!s_tex_lru.empty() &&
           (s_tex_cache.size() >= kMaxCachedTextures || s_tex_vram_bytes + tex_bytes > kMaxTexVramBytes)) {
        if (!evict_one_stale_lru()) {
            evict_one_lru();
        }
    }

    static std::vector<std::uint8_t> rgb16_buf;
    rgb16_buf.assign(tex_bytes, 0u);
    const std::size_t row_bytes = static_cast<std::size_t>(tex_w) / 2u;
    for (int y = 0; y < height; ++y) {
        const std::uint16_t *src_row =
            pixels.data() + static_cast<std::size_t>(y) * static_cast<std::size_t>(width);
        std::uint8_t *dst_row = rgb16_buf.data() + static_cast<std::size_t>(y) * row_bytes;
        for (int x = 0; x < width; ++x) {
            const std::uint16_t p = src_row[x];
            if ((p & 0x8000u) == 0u) {
                continue;
            }
            const int r = p & 31;
            const int g = (p >> 5) & 31;
            const int b = (p >> 10) & 31;
            const int lum = (r + g + g + b) >> 2;
            const std::uint8_t pal_idx = kLumToPal[std::clamp(lum, 0, 31)];
            dst_row[x >> 1] |= static_cast<std::uint8_t>((x & 1) ? (pal_idx << 4) : pal_idx);
        }
    }

    static std::uint16_t kFontPal16[16] = {
        RGB15(0, 0, 0),   RGB15(0, 0, 0),   RGB15(2, 2, 2),   RGB15(4, 4, 4),
        RGB15(7, 7, 7),   RGB15(9, 9, 9),   RGB15(11, 11, 11), RGB15(13, 13, 13),
        RGB15(15, 15, 15), RGB15(18, 18, 18), RGB15(20, 20, 20), RGB15(22, 22, 22),
        RGB15(24, 24, 24), RGB15(27, 27, 27), RGB15(29, 29, 29), RGB15(31, 31, 31),
    };
    const int size_x = to_ds_tex_size_enum(tex_w);
    const int size_y = to_ds_tex_size_enum(tex_h);
    DC_FlushRange(rgb16_buf.data(), tex_bytes);
    int ok = glTexImage2D(0, 0, GL_RGB16, size_x, size_y, 0, TEXGEN_OFF | GL_TEXTURE_COLOR0_TRANSPARENT,
                          rgb16_buf.data());
    while (ok == 0 && !s_tex_lru.empty()) {
        if (!evict_one_stale_lru()) {
            evict_one_lru(true);
        }
        ok = glTexImage2D(0, 0, GL_RGB16, size_x, size_y, 0, TEXGEN_OFF | GL_TEXTURE_COLOR0_TRANSPARENT,
                          rgb16_buf.data());
    }
    if (ok == 0) {
        glDeleteTextures(1, &gl_id);
        dsi_gpu_preload_rgb5a1(pixels, width, height, key);
        return;
    }
    DC_FlushRange(kFontPal16, sizeof(kFontPal16));
    glColorTableEXT(0, 0, 16, 0, 0, kFontPal16);

    s_tex_lru.push_front(key);
    s_tex_cache.emplace(
        key, CachedTexture{gl_id, tex_w, tex_h, width, height, width, height, tex_bytes, s_frame_seq, s_tex_lru.begin()});
    s_tex_vram_bytes += tex_bytes;
}

DsiTexHandle dsi_gpu_resolve_cached_image(std::uint64_t key) {
    CachedTexture *tex = lookup_cached_tex(key);
    if (!tex) {
        return {};
    }
    touch_lru(*tex);
    return {tex->gl_id, tex->used_w, tex->used_h};
}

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
                                 std::uint8_t alpha8) noexcept {
    if (gl_id <= 0 || w_q8 == 0 || h_q8 == 0 || (s_blend_enabled && alpha8 == 0)) {
        return;
    }
    const std::int32_t x2_q8 = x_q8 + w_q8;
    const std::int32_t y2_q8 = y_q8 + h_q8;
    const std::int32_t vw_q8 = s_viewport_w << 8;
    const std::int32_t vh_q8 = s_viewport_h << 8;
    const std::int32_t min_x = (w_q8 >= 0) ? x_q8 : x2_q8;
    const std::int32_t max_x = (w_q8 >= 0) ? x2_q8 : x_q8;
    const std::int32_t min_y = (h_q8 >= 0) ? y_q8 : y2_q8;
    const std::int32_t max_y = (h_q8 >= 0) ? y2_q8 : y_q8;
    if (max_x <= 0 || min_x >= vw_q8 || max_y <= 0 || min_y >= vh_q8) {
        return;
    }
    ensure_hw_initialized();
    const std::uint32_t alpha5 = (static_cast<std::uint32_t>(alpha8) * 31u + 127u) / 255u;
    const std::uint32_t color_key = tint & 0xFFFFFFu;
    const std::uint32_t fmt =
        (s_blend_enabled && alpha5 < 31u)
            ? (POLY_ALPHA(alpha5) | POLY_CULL_NONE |
               POLY_ID([&]() { const std::uint32_t id = s_poly_id; s_poly_id = (s_poly_id >= 62u) ? 1u : (s_poly_id + 1u); return id; }()))
            : (POLY_ALPHA(31) | POLY_CULL_NONE | POLY_ID(0));
    if (s_bound_gl_id != gl_id) {
        s_bound_gl_id = gl_id;
        glBindTexture(0, gl_id);
    }
    if (s_bound_poly_fmt != fmt) {
        s_bound_poly_fmt = fmt;
        glPolyFmt(fmt);
    }
    if (s_bound_color != color_key) {
        s_bound_color = color_key;
        const std::uint8_t r = static_cast<std::uint8_t>((tint >> 16) & 0xFFu);
        const std::uint8_t g = static_cast<std::uint8_t>((tint >> 8) & 0xFFu);
        const std::uint8_t b = static_cast<std::uint8_t>(tint & 0xFFu);
        glColor3b(r, g, b);
    }
    // 24.8 fixed-point pixels -> v16 (1 pixel = 32 v16 units): x_v16 = x_q8 >> 3
    const v16 z = next_depth();
    const v16 vx0 = static_cast<v16>(std::clamp<std::int32_t>(x_q8 >> 3, -32768, 32767));
    const v16 vy0 = static_cast<v16>(std::clamp<std::int32_t>(y_q8 >> 3, -32768, 32767));
    const v16 vx1 = static_cast<v16>(std::clamp<std::int32_t>(x2_q8 >> 3, -32768, 32767));
    const v16 vy1 = static_cast<v16>(std::clamp<std::int32_t>(y2_q8 >> 3, -32768, 32767));
    glBegin(GL_QUAD);
    glTexCoord2t16(s0_q4, t0_q4);
    glVertex3v16(vx0, vy0, z);
    glTexCoord2t16(s1_q4, t0_q4);
    glVertex3v16(vx1, vy0, z);
    glTexCoord2t16(s1_q4, t1_q4);
    glVertex3v16(vx1, vy1, z);
    glTexCoord2t16(s0_q4, t1_q4);
    glVertex3v16(vx0, vy1, z);
    glEnd();
    ++s_frame_draw_calls;
    ++s_flush_draw_calls;
    s_last_texture_id = static_cast<std::uint32_t>(gl_id);
}

void dsi_gpu_draw_sub_quads_fixed(int gl_id,
                                  const DsiSubQuad *quads,
                                  std::size_t count,
                                  unsigned tint,
                                  std::uint8_t alpha8) noexcept {
    if (gl_id <= 0 || !quads || count == 0 || (s_blend_enabled && alpha8 == 0)) {
        return;
    }
    const std::int32_t vw_q8 = s_viewport_w << 8;
    const std::int32_t vh_q8 = s_viewport_h << 8;
    const std::uint32_t alpha5 = (static_cast<std::uint32_t>(alpha8) * 31u + 127u) / 255u;
    const bool translucent = s_blend_enabled && alpha5 < 31u;
    const std::uint32_t opaque_fmt = POLY_ALPHA(31) | POLY_CULL_NONE | POLY_ID(0);
    const std::uint32_t color_key = tint & 0xFFFFFFu;
    bool hw_ready = false;
    bool in_batch = false;
    for (std::size_t i = 0; i < count; ++i) {
        const DsiSubQuad &q = quads[i];
        if (q.w_q8 == 0 || q.h_q8 == 0) {
            continue;
        }
        const std::int32_t x2_q8 = q.x_q8 + q.w_q8;
        const std::int32_t y2_q8 = q.y_q8 + q.h_q8;
        const std::int32_t min_x = (q.w_q8 >= 0) ? q.x_q8 : x2_q8;
        const std::int32_t max_x = (q.w_q8 >= 0) ? x2_q8 : q.x_q8;
        const std::int32_t min_y = (q.h_q8 >= 0) ? q.y_q8 : y2_q8;
        const std::int32_t max_y = (q.h_q8 >= 0) ? y2_q8 : q.y_q8;
        if (max_x <= 0 || min_x >= vw_q8 || max_y <= 0 || min_y >= vh_q8) {
            continue;
        }
        if (translucent) {
            if (in_batch) {
                glEnd();
                in_batch = false;
            }
            dsi_gpu_draw_sub_quad_fixed(gl_id, q.x_q8, q.y_q8, q.w_q8, q.h_q8, q.s0_q4, q.t0_q4,
                                        q.s1_q4, q.t1_q4, tint, alpha8);
            continue;
        }
        if (!hw_ready) {
            ensure_hw_initialized();
            hw_ready = true;
        }
        if (!in_batch) {
            if (s_bound_gl_id != gl_id) {
                s_bound_gl_id = gl_id;
                glBindTexture(0, gl_id);
            }
            if (s_bound_poly_fmt != opaque_fmt) {
                s_bound_poly_fmt = opaque_fmt;
                glPolyFmt(opaque_fmt);
            }
            if (s_bound_color != color_key) {
                s_bound_color = color_key;
                const std::uint8_t r = static_cast<std::uint8_t>((tint >> 16) & 0xFFu);
                const std::uint8_t g = static_cast<std::uint8_t>((tint >> 8) & 0xFFu);
                const std::uint8_t b = static_cast<std::uint8_t>(tint & 0xFFu);
                glColor3b(r, g, b);
            }
            glBegin(GL_QUAD);
            ++s_frame_draw_calls;
            ++s_flush_draw_calls;
            in_batch = true;
        }
        const v16 z = next_depth();
        const v16 vx0 = static_cast<v16>(std::clamp<std::int32_t>(q.x_q8 >> 3, -32768, 32767));
        const v16 vy0 = static_cast<v16>(std::clamp<std::int32_t>(q.y_q8 >> 3, -32768, 32767));
        const v16 vx1 = static_cast<v16>(std::clamp<std::int32_t>(x2_q8 >> 3, -32768, 32767));
        const v16 vy1 = static_cast<v16>(std::clamp<std::int32_t>(y2_q8 >> 3, -32768, 32767));
        glTexCoord2t16(q.s0_q4, q.t0_q4);
        glVertex3v16(vx0, vy0, z);
        glTexCoord2t16(q.s1_q4, q.t0_q4);
        glVertex3v16(vx1, vy0, z);
        glTexCoord2t16(q.s1_q4, q.t1_q4);
        glVertex3v16(vx1, vy1, z);
        glTexCoord2t16(q.s0_q4, q.t1_q4);
        glVertex3v16(vx0, vy1, z);
        s_last_texture_id = static_cast<std::uint32_t>(gl_id);
    }
    if (in_batch) {
        glEnd();
    }
}

bool dsi_gpu_cached_image(int width,
                          int height,
                          double x,
                          double y,
                          double draw_width,
                          double draw_height,
                          double angle,
                          unsigned tint,
                          double opacity,
                          std::uint64_t key) {
    (void)width;
    (void)height;
    CachedTexture *tex = lookup_cached_tex(key);
    if (!tex)
        return false;
    touch_lru(*tex);
    draw_textured_quad_internal(tex->gl_id, tex->used_w, tex->used_h, x, y, draw_width,
                                draw_height, 0.0f, 0.0f, 1.0f, 1.0f, angle, tint, opacity);
    return true;
}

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
                              double angle) {
    CachedTexture *tex = lookup_cached_tex(key);
    if (!tex)
        return false;
    touch_lru(*tex);
    draw_textured_quad_internal(tex->gl_id, tex->used_w, tex->used_h, x, y, dw, dh, u0, v0, u1, v1,
                                angle, tint, opacity);
    return true;
}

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
                   std::uint64_t key) {
    if (key != 0) {
        if (!dsi_gpu_has_cached_image(key)) {
            dsi_gpu_preload_image(pixels, stride, left, top, width, height, key);
        }
        (void)dsi_gpu_cached_image(width, height, x, y, draw_width, draw_height, angle, tint, opacity, key);
        return;
    }

    int gl_id = 0;
    int tex_w = 0;
    int tex_h = 0;
    int used_w = 0;
    int used_h = 0;
    std::size_t bytes = 0;
    if (!upload_rgb5a1_texture(pixels, stride, left, top, width, height, gl_id, tex_w, tex_h, used_w, used_h, bytes)) {
        return;
    }
    draw_textured_quad_internal(gl_id, used_w, used_h, x, y, draw_width, draw_height, 0.0f, 0.0f, 1.0f, 1.0f, angle,
                                tint, opacity);
    s_pending_delete_textures.push_back(gl_id);
}

void dsi_gpu_set_viewport(int width, int height) {
    s_viewport_w = std::max(1, width);
    s_viewport_h = std::max(1, height);
    s_viewport_wf = static_cast<float>(s_viewport_w);
    s_viewport_hf = static_cast<float>(s_viewport_h);
    if (s_hw_initialized) {
        glViewport(0, 0, 255, 191);
        apply_matrices();
    }
}

void dsi_gpu_set_blend_enable(bool enabled) {
    s_blend_enabled = enabled;
    s_tint_cache_valid = false;
    if (s_hw_initialized) {
        if (enabled) {
            glEnable(GL_BLEND);
        } else {
            glDisable(GL_BLEND);
        }
    }
}

void dsi_gpu_set_blend_mode(int src_rgb, int dst_rgb, int src_a, int dst_a, int eq_rgb, int eq_a) {
    (void)src_rgb;
    (void)dst_rgb;
    (void)src_a;
    (void)dst_a;
    (void)eq_rgb;
    (void)eq_a;
}

void dsi_gpu_set_alpha_test(bool enabled, float ref) {
    s_alpha_test_enabled = enabled;
    s_alpha_test_ref = ref;
    if (!s_hw_initialized) {
        return;
    }
    apply_alpha_test_hw();
}

void dsi_gpu_set_color_mask(bool r, bool g, bool b, bool a) {
    (void)r;
    (void)g;
    (void)b;
    (void)a;
}

void dsi_gpu_set_frame_number(std::size_t frame) {
    s_current_frame = frame;
}

std::size_t dsi_gpu_flush_draw_calls() {
    return s_flush_draw_calls;
}

std::size_t dsi_gpu_frame_draw_calls() {
    return s_frame_draw_calls;
}

std::uint32_t dsi_gpu_last_texture_id() {
    return s_last_texture_id;
}

std::vector<std::uint32_t> dsi_gpu_textures_used() {
    return s_textures_used;
}

std::uint32_t dsi_gpu_pixel(int x, int y) {
    (void)x;
    (void)y;
    return 0xff000000u;
}

std::uint32_t dsi_gpu_surface_pixel(std::uint32_t surface_id, int x, int y) {
    (void)surface_id;
    (void)x;
    (void)y;
    return 0xff000000u;
}

bool dsi_gpu_readback(int width, int height, std::span<std::uint32_t> pixels) noexcept {
    (void)width;
    (void)height;
    (void)pixels;
    return false;
}

std::uint32_t dsi_gpu_surface_create(int width, int height) {
    (void)width;
    (void)height;
    return 0u;
}

void dsi_gpu_surface_destroy(std::uint32_t surface_id) {
    (void)surface_id;
}

void dsi_gpu_surface_bind(std::uint32_t surface_id, int width, int height) {
    (void)surface_id;
    (void)width;
    (void)height;
}

void dsi_gpu_surface_clear(std::uint32_t argb) {
    (void)argb;
}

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
                          double opacity) {
    (void)surface_id;
    (void)left;
    (void)top;
    (void)width;
    (void)height;
    (void)x;
    (void)y;
    (void)dw;
    (void)dh;
    (void)angle;
    (void)tint;
    (void)opacity;
    return false;
}

} // namespace regml
#endif
