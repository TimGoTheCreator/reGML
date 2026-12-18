#pragma once
#include "canvas.hpp"
#include "package.hpp"
#include <array>
#include <bitset>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
namespace regml {
class GmrtProject;
class GameAssets {
  public:
    explicit GameAssets(const Package &package, const std::filesystem::path &directory = {});
    GameAssets(const Package &package, const GmrtProject &project);
    struct Sprite {
        std::string_view name;
        int width = 0, height = 0, ox = 0, oy = 0, left = 0, right = 0, top = 0, bottom = 0;
        int bbox_mode = 0, auto_left = 0, auto_right = 0, auto_top = 0, auto_bottom = 0;
        std::span<const std::uint32_t> frames;
        bool precise = false;
        bool dynamic = false, valid = true;
        std::size_t mask_offset = 0, mask_count = 0;
#if REGML_DSI
        std::size_t mask_source = 0;
#endif
    };
    struct SpriteFrameInfo {
        int x = 0, y = 0, width = 0, height = 0, texture = -1;
        int original_width = 0, original_height = 0, crop_width = 0, crop_height = 0;
        int x_offset = 0, y_offset = 0;
    };
    const Sprite &sprite(int id) const;
    [[nodiscard]] std::optional<SpriteFrameInfo> sprite_frame_info(int id, std::size_t frame) const;
    bool set_sprite_offset(int id, int x, int y);
    int create_sprite_from_surface(const Canvas &surface,
                                   int x,
                                   int y,
                                   int width,
                                   int height,
                                   bool remove_background,
                                   bool smooth,
                                   int origin_x,
                                   int origin_y);
    int create_sprite_from_file(
        const std::filesystem::path &path, bool remove_background, bool smooth, int origin_x, int origin_y);
    [[nodiscard]] std::size_t sprite_count() const noexcept { return sprites_.size(); }
    bool mask_pixel(int id, double frame, int x, int y) const;
    [[nodiscard]] std::span<const std::uint8_t> mask_frame(int id, std::size_t frame) const;
    [[nodiscard]] bool sprite_exists(int id) const noexcept {
        id = unpack_sprite_reference(id);
        return id >= 0 && static_cast<std::size_t>(id) < sprites_.size() &&
               sprites_[static_cast<std::size_t>(id)].valid;
    }
    [[nodiscard]] std::string_view sprite_name(int id) const { return sprite(id).name; }
    [[nodiscard]] std::array<double, 8> sprite_uvs(int id, double frame);
    void texture_texel_size(int id, double frame, double &width, double &height);
    int duplicate_sprite(int id);
    bool delete_sprite(int id);
    bool set_sprite_bbox(int id, int left, int top, int right, int bottom);
    bool set_sprite_bbox_mode(int id, int mode);
    [[nodiscard]] int sprite_bbox_mode(int id) const;
    [[nodiscard]] std::pair<int, int> background_size(int id) const;
    struct TileSource {
        int x = 0, y = 0, width = 0, height = 0;
    };
    [[nodiscard]] std::optional<TileSource>
    background_tile_source(int id,
                           std::uint32_t tile,
                           std::uint64_t elapsed_us = 0,
                           std::optional<std::size_t> animation_frame = std::nullopt) const;
    void prefetch(int id);
    void prefetch(int id, double frame);
    void gpu_preload_sprite(int id, double frame);
    bool prefetch_texture_group(std::string_view name);
    void flush_texture_group(std::string_view name);
    void draw_background(Canvas &canvas, int id, double x, double y);
    void draw_background_stretched(Canvas &canvas, int id, double x, double y, double width, double height);
    void draw_background_part_ext(Canvas &canvas,
                                  int id,
                                  double left,
                                  double top,
                                  double width,
                                  double height,
                                  double x,
                                  double y,
                                  double sx,
                                  double sy,
                                  unsigned color,
                                  double alpha);
    void draw_tile(Canvas &canvas,
                   int id,
                   int source_x,
                   int source_y,
                   int width,
                   int height,
                   double x,
                   double y,
                   double sx,
                   double sy,
                   unsigned color,
                   std::uint32_t tile_data = 0);
    void draw_sprite(Canvas &canvas,
                     int id,
                     double frame,
                     double x,
                     double y,
                     double sx = 1,
                     double sy = 1,
                     double angle = 0,
                     unsigned color = 0xffffff,
                     double alpha = 1);
    void draw_sprite_stretched(Canvas &canvas,
                               int id,
                               double frame,
                               double x,
                               double y,
                               double width,
                               double height,
                               unsigned color = 0xffffff,
                               double alpha = 1);
    void
    draw_sprite_pos(Canvas &canvas, int id, double frame, const std::array<double, 8> &corners, double alpha);
    [[nodiscard]] std::uint32_t sample_sprite(int id, double frame, double u, double v, bool repeat = true);
    [[nodiscard]] std::uint64_t ensure_sprite_gpu_texture(int id, double frame);
    void draw_sprite_part(Canvas &canvas,
                          int id,
                          double frame,
                          double left,
                          double top,
                          double width,
                          double height,
                          double x,
                          double y,
                          double sx,
                          double sy,
                          unsigned color,
                          double alpha);
    void draw_sprite_general(Canvas &canvas,
                             int id,
                             double frame,
                             double left,
                             double top,
                             double width,
                             double height,
                             double x,
                             double y,
                             double sx,
                             double sy,
                             double angle,
                             const std::array<unsigned, 4> &colors,
                             double alpha);
    void draw_text(Canvas &canvas,
                   int font,
                   double x,
                   double y,
                   std::string_view text,
                   unsigned color,
                   double alpha,
                   int halign = 0,
                   int valign = 0,
                   double sx = 1,
                   double sy = 1,
                   double angle = 0);
    double text_width(int font, std::string_view text) const;
    double text_character_width(int font, unsigned char character) const noexcept;
    double text_height(int font) const;
    int add_sprite_font(int sprite, std::string_view string_map, bool proportional, int separation);
    void view(double x, double y, double sx, double sy, double px, double py);
    [[nodiscard]] std::array<double, 6> view_state() const noexcept {
        return {view_x_, view_y_, view_sx_, view_sy_, port_x_, port_y_};
    }
    std::array<double, 2> transform_point(double x, double y) const noexcept;
    [[nodiscard]] double view_scale_x() const noexcept { return view_sx_; }
    [[nodiscard]] double view_scale_y() const noexcept { return view_sy_; }
    void draw_circle(Canvas &canvas, double x, double y, double radius, bool outline) const;
    void draw_line(Canvas &canvas, double x1, double y1, double x2, double y2, double width = 1) const;
    void draw_triangle(
        Canvas &canvas, double x1, double y1, double x2, double y2, double x3, double y3, bool outline) const;
    void draw_ellipse(Canvas &canvas, double x1, double y1, double x2, double y2, bool outline) const;
    void draw_round_rectangle(Canvas &canvas,
                              double x1,
                              double y1,
                              double x2,
                              double y2,
                              double radius_x,
                              double radius_y,
                              bool outline) const;
    void rectangle(Canvas &canvas, double x1, double y1, double x2, double y2, bool outline) const;
    void evict_cpu_caches() noexcept;

  private:
    static int unpack_sprite_reference(int id) noexcept {
        if (id < 0)
            return id;
        const auto reference = static_cast<std::uint32_t>(id);
        return (reference >> 24) == 1 ? static_cast<int>(reference & 0x00ffffffU) : id;
    }
    enum class TextureFormat : std::uint8_t { png, qoi, bzip2_qoi };
    struct Page {
        int width = 0, height = 0;
        std::size_t png = 0;
        std::size_t data_size = 0;
        TextureFormat format = TextureFormat::png;
        std::filesystem::path external_file;
        std::size_t last_used = 0;
        std::vector<std::uint32_t> pixels;
        bool generated = false;
    };
    struct Region {
        int x = 0, y = 0, w = 0, h = 0, tx = 0, ty = 0, tw = 0, th = 0, page = 0;
        mutable std::int8_t alpha_mode = -1;
        mutable std::int8_t solid_mode = -1;
        mutable std::uint32_t solid_rgba = 0;
    };
    struct RegionEntry {
        std::uint32_t pointer = 0;
        Region region;
    };
    struct Tileset {
        int width = 0, height = 0, border_x = 0, border_y = 0, columns = 0, count = 0, frames_per_tile = 1;
        std::uint64_t frame_length_us = 0;
        std::vector<std::uint32_t> tile_ids;
    };
    struct Glyph {
        std::uint16_t x = 0, y = 0, w = 0, h = 0;
        std::int16_t shift = 0, offset = 0;
        std::uint16_t page = 0;
        mutable std::int8_t alpha_mode = -1;
    };
    static_assert(sizeof(Glyph) <= 16, "font glyph metadata should stay compact");
    struct Font {
        std::size_t region = 0;
        int size = 0;
        std::array<Glyph, 256> glyphs{};
        std::bitset<256> has_glyph{};
        const Region *atlas = nullptr;
        std::uint16_t orig_atlas_x = 0, orig_atlas_y = 0;
        bool has_orig_atlas = false;
        bool page_per_glyph = false;
    };
    static_assert(sizeof(std::bitset<256>) <= 32, "glyph presence should stay bit-packed");
#if REGML_DSI
    static constexpr std::size_t max_dynamic_sprites_ = 64;
#else
    static constexpr std::size_t max_dynamic_sprites_ = 4096;
#endif
    static constexpr std::size_t max_dynamic_sprite_bytes_ = 16ULL * 1024 * 1024;
    const Package &package_;
    std::uint32_t cache_generation_ = 0;
    double view_x_ = 0, view_y_ = 0, view_sx_ = 1, view_sy_ = 1, port_x_ = 0, port_y_ = 0;
    std::vector<Sprite> sprites_;
    std::vector<std::uint32_t> sprite_frame_regions_;
    std::vector<std::uint8_t> mask_data_;
#if REGML_DSI
    mutable std::vector<std::unique_ptr<std::vector<std::uint8_t>>> mask_cache_;
#endif
    std::vector<Page> pages_;
    Page scratch_page_;
    Page scratch_region_;
    int scratch_page_id_ = -1;
    std::array<int, 5> scratch_region_key_{};
    bool scratch_region_valid_ = false;
    std::vector<RegionEntry> regions_;
    std::vector<const Region *> background_regions_;
    std::vector<Tileset> tilesets_;
    std::vector<Font> fonts_;
    std::vector<std::unique_ptr<Region>> dynamic_font_atlases_;
    std::size_t dynamic_sprite_count_ = 0;
    std::size_t dynamic_sprite_bytes_ = 0;
    std::vector<std::size_t> backgrounds_;
    struct DsiTexpackPage {
        std::uint32_t orig_w = 0, orig_h = 0, scaled_w = 0, scaled_h = 0;
        std::uint64_t data_offset = 0;
        std::uint32_t data_bytes = 0;
        bool valid = false;
    };
    struct DsiTexpackRect {
        std::uint32_t page = 0;
        std::uint16_t rx = 0, ry = 0, rw = 0, rh = 0;
        std::uint64_t data_offset = 0;
    };
    std::filesystem::path dsi_texpack_path_;
    std::vector<DsiTexpackPage> dsi_texpack_pages_;
    std::vector<DsiTexpackRect> dsi_texpack_rects_;
#if REGML_WII
    static constexpr std::size_t page_cache_limit_ = 2ULL * 1024 * 1024;
    static constexpr std::size_t region_cache_limit_ = 512ULL * 1024;
#elif REGML_DSI
    static constexpr std::size_t page_cache_limit_ = 256ULL * 1024;
    static constexpr std::size_t region_cache_limit_ = 64ULL * 1024;
#elif REGML_WIIU
    // Wii U has enough memory to retain large decoded texture pages. A tiny
    // low-memory cache repeatedly inflates the same font atlas once per glyph
    // during transformed text draws, stalling transitions for seconds.
    static constexpr std::size_t page_cache_limit_ = 32ULL * 1024 * 1024;
    static constexpr std::size_t region_cache_limit_ = 8ULL * 1024 * 1024;
#elif REGML_LOW_MEMORY
    static constexpr std::size_t page_cache_limit_ = 2ULL * 1024 * 1024;
    static constexpr std::size_t region_cache_limit_ = 512ULL * 1024;
#else
    static constexpr std::size_t page_cache_limit_ = 0;
    static constexpr std::size_t region_cache_limit_ = 0;
#endif
    std::size_t page_cache_bytes_ = 0, page_cache_clock_ = 0;
    std::vector<std::uint32_t> page_buffer_;
    mutable std::vector<std::uint32_t> dsi_sub_pixels_;
    mutable std::vector<std::uint16_t> dsi_sub_pixels_u16_;
    struct RegionKeyHash {
        std::size_t operator()(const std::array<int, 5> &key) const noexcept {
            std::size_t hash = 0;
            for (const auto value : key)
                hash = (hash * 16777619U) ^ static_cast<std::size_t>(value);
            return hash;
        }
    };
    std::unordered_map<std::array<int, 5>, Page, RegionKeyHash> region_cache_;
    std::size_t region_cache_bytes_ = 0;
    const Page &region_pixels(const Region &region, int &source_x, int &source_y);
    std::vector<int> scaled_x_;
    std::vector<int> scaled_y_;
    struct ScaledRun {
        int offset, count, source_x;
        std::uint32_t rgba = 0;
    };
    std::vector<ScaledRun> scaled_runs_;
    [[nodiscard]] std::uint32_t find_region_index(std::size_t pointer) const noexcept;
    [[nodiscard]] const Region *find_region(std::size_t pointer) const noexcept;
    std::uint64_t image_cache_key(const Region &region) const noexcept;
    bool page_dimensions(int id, int &width, int &height);
#if REGML_WII
    bool ensure_wii_gpu_page(int page_id, std::uint64_t page_key, int &page_w, int &page_h);
#elif REGML_DSI
    bool ensure_dsi_gpu_page(int page_id, std::uint64_t page_key, int &page_w, int &page_h);
    bool read_dsi_texpack_region_rgb5a1(int page_id,
                                          int rx,
                                          int ry,
                                          int rw,
                                          int rh,
                                          std::vector<std::uint16_t> &out,
                                          int *out_w = nullptr,
                                          int *out_h = nullptr,
                                          int target_w = 0,
                                          int target_h = 0);
    bool read_dsi_texpack_region(int page_id,
                                 int rx,
                                 int ry,
                                 int rw,
                                 int rh,
                                 std::vector<std::uint32_t> &out);
#endif
    Page &load_page(int id);
    void release_scratch_page() noexcept;
    void release_scratch_region() noexcept;
    void release_page_pixels(int id, const Page &page) noexcept;
    void blit(Canvas &canvas,
              const Region &r,
              double x,
              double y,
              double sx,
              double sy,
              double angle,
              unsigned color,
              double alpha);
};
} // namespace regml
