#include "subtext.hpp"

#if 0 // subtext temporarily disabled
#include "dsi_fontpack.hpp"
#include <algorithm>
#include <limits>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <memory>
#include <nds.h>
#include <new>
#include <unistd.h>
#include <vector>

namespace regml {
namespace {

// The dialogue takes the top 128 rows of the lower screen; the console keeps the bottom 8 text rows.
constexpr int kWidth = 256;
constexpr int kRows = 128;
constexpr int kConsoleFirstRow = 16;
constexpr int kMargin = 8;
constexpr int kBorder = 2;
// A 16-bit bitmap on the sub engine's BG3, 64 KB into VRAM C (the console uses 44-56 KB); its
// rows 0-127 fill the rest of the bank, and window 0 keeps rows 128-191 to the console.
constexpr int kBitmapBase = 4;
constexpr std::uint16_t kWhite = 0xFFFF;
// Lines taller than this many pixels are shrunk: Undertale's overworld text has 18.
constexpr int kMaxLine = 20;
// Menus (text drawn outside a writer) show a little larger than in the game when they fit.
constexpr int kMenuZoom = 320; // 1.25 in 1/256 units
// The writer id that menu letters use.
constexpr char kMenuTag = 0;

struct GlyphInfo {
    std::uint8_t w = 0, h = 0;
    std::int16_t shift = 0, offset = 0;
    std::uint32_t bits = 0; // into Font::bits
};
struct Font {
    bool loaded = false;
    unsigned last_used = 0; // frame, so fonts out of use give their memory back
    std::array<std::int16_t, 256> index{};
    std::vector<GlyphInfo> glyphs;
    std::vector<std::uint8_t> bits;
};
struct FaceSprite {
    std::uint32_t sprite = 0;
    std::int16_t ox = 0, oy = 0;
    std::uint16_t frames = 0;
    std::uint8_t kind = 0; // 0 portrait, 1 menu icon (the cursor heart)
    std::uint32_t frames_at = 0;
};
struct FaceFrame {
    std::uint32_t sprite = 0, frame = 0;
    std::int16_t x = 0, y = 0;
    std::uint16_t w = 0, h = 0;
    std::vector<std::uint16_t> pixels;
};
struct Letter {
    const void *writer;
    int x, y;
    int font;
    std::uint32_t character;
    int color;
    int scale_x, scale_y; // 1/256 units
    bool operator==(const Letter &o) const noexcept {
        return writer == o.writer && x == o.x && y == o.y && font == o.font && character == o.character &&
               color == o.color && scale_x == o.scale_x && scale_y == o.scale_y;
    }
};
struct Face {
    int face; // into State::faces
    std::uint32_t frame;
    int x, y; // where the sprite's top-left corner lands, room units
    int scale_x, scale_y;
    bool operator==(const Face &o) const noexcept {
        return face == o.face && frame == o.frame && x == o.x && y == o.y && scale_x == o.scale_x &&
               scale_y == o.scale_y;
    }
};
struct Writer {
    const void *id;
    int origin_x, origin_y, line_height;
    int end_x = 0;     // where its lines wrap
    bool menu = false; // the letters of draw_text calls: menus, titles, the battle status line
};
// Where a writer's text goes on screen.
struct Placement {
    const void *id;
    int left, top, fit, base_x, base_y;
    bool operator==(const Placement &o) const noexcept {
        return id == o.id && left == o.left && top == o.top && fit == o.fit && base_x == o.base_x &&
               base_y == o.base_y;
    }
};
struct Rect {
    int x, y, w, h;
};

volatile std::uint16_t *screen() noexcept {
    return reinterpret_cast<volatile std::uint16_t *>(BG_BMP_RAM_SUB(kBitmapBase));
}

struct State {
    int fd = -1;
    std::vector<std::uint32_t> font_offsets;
    std::vector<Font> fonts;
    std::vector<FaceSprite> faces;
    std::vector<FaceFrame> face_cache; // the few portrait frames in use
    std::vector<Letter> letters, shown_letters;
    std::vector<Writer> writers;
    std::vector<Face> face_draws, shown_faces;
    std::vector<Face> icons, shown_icons; // menu icons drawn this step
    std::vector<Face> icon_draws;         // those beside the menu text
    std::vector<Placement> placements, shown_placements;
    std::vector<Rect> face_rects;
    int box_bottom = 0, shown_box_bottom = 0;
    // The widest a writer's message has been so far, so its text does not shrink halfway through.
    struct Widest {
        const void *id;
        std::size_t letters;
        int span;
    };
    std::vector<Widest> widest, next_widest;
    unsigned frame = 0;
    std::vector<std::uint16_t> sums, counts; // shrinking a glyph

    bool read_at(std::uint32_t offset, void *dst, std::size_t bytes) noexcept {
        if (::lseek(fd, static_cast<off_t>(offset), SEEK_SET) < 0)
            return false;
        auto *p = static_cast<std::uint8_t *>(dst);
        while (bytes > 0) {
            const auto got = ::read(fd, p, bytes);
            if (got <= 0)
                return false;
            p += got;
            bytes -= static_cast<std::size_t>(got);
        }
        return true;
    }
    static std::uint16_t le16(const std::uint8_t *p) noexcept {
        return static_cast<std::uint16_t>(p[0] | (p[1] << 8));
    }
    static std::uint32_t le32(const std::uint8_t *p) noexcept {
        return p[0] | (p[1] << 8) | (p[2] << 16) | (static_cast<std::uint32_t>(p[3]) << 24);
    }

    // Loads one font's glyphs the first time it is drawn (a few KB each).
    const Font *font(int id) {
        if (id < 0 || static_cast<std::size_t>(id) >= fonts.size())
            return nullptr;
        auto &f = fonts[static_cast<std::size_t>(id)];
        f.last_used = frame;
        if (f.loaded)
            return f.glyphs.empty() ? nullptr : &f;
        f.loaded = true;
        f.index.fill(-1);
        const auto at = font_offsets[static_cast<std::size_t>(id)];
        std::uint8_t head[4];
        if (!at || !read_at(at, head, sizeof head))
            return nullptr;
        const auto count = le16(head);
        std::vector<std::uint8_t> table(static_cast<std::size_t>(count) * dsi_fontpack_glyph_bytes);
        if (!read_at(at + 4, table.data(), table.size()))
            return nullptr;
        std::uint32_t first = 0xFFFFFFFFu, last = 0;
        for (std::size_t g = 0; g < count; ++g) {
            const auto *e = table.data() + g * dsi_fontpack_glyph_bytes;
            const std::uint32_t bytes = ((e[1] + 1u) / 2u) * e[2];
            first = std::min(first, le32(e + 8));
            last = std::max(last, le32(e + 8) + bytes);
        }
        if (count == 0 || last < first || last - first > 256 * 1024)
            return nullptr;
        f.bits.resize(last - first);
        if (!read_at(first, f.bits.data(), f.bits.size())) {
            f.bits.clear();
            return nullptr;
        }
        f.glyphs.resize(count);
        for (std::size_t g = 0; g < count; ++g) {
            const auto *e = table.data() + g * dsi_fontpack_glyph_bytes;
            auto &glyph = f.glyphs[g];
            glyph.w = e[1];
            glyph.h = e[2];
            glyph.shift = static_cast<std::int16_t>(le16(e + 4));
            glyph.offset = static_cast<std::int16_t>(le16(e + 6));
            glyph.bits = le32(e + 8) - first;
            f.index[e[0]] = static_cast<std::int16_t>(g);
        }
        return &f;
    }

    int find_face(std::uint32_t sprite) const noexcept {
        const auto it = std::lower_bound(faces.begin(), faces.end(), sprite,
                                         [](const FaceSprite &f, std::uint32_t s) { return f.sprite < s; });
        return it != faces.end() && it->sprite == sprite ? static_cast<int>(it - faces.begin()) : -1;
    }
    // One portrait frame, read from the card the first time and kept while in use (2 KB each).
    const FaceFrame *face_frame(int face, std::uint32_t frame) {
        const auto &sprite = faces[static_cast<std::size_t>(face)];
        for (const auto &cached : face_cache)
            if (cached.sprite == sprite.sprite && cached.frame == frame)
                return cached.pixels.empty() ? nullptr : &cached;
        if (face_cache.size() >= 8)
            face_cache.erase(face_cache.begin());
        face_cache.push_back(FaceFrame{sprite.sprite, frame, 0, 0, 0, 0, {}});
        auto &out = face_cache.back();
        std::uint8_t e[dsi_fontpack_frame_bytes];
        if (frame >= sprite.frames || !read_at(sprite.frames_at + frame * dsi_fontpack_frame_bytes, e, sizeof e))
            return nullptr;
        out.x = static_cast<std::int16_t>(le16(e));
        out.y = static_cast<std::int16_t>(le16(e + 2));
        out.w = le16(e + 4);
        out.h = le16(e + 6);
        const auto data = le32(e + 8);
        if (!data || out.w == 0 || out.h == 0 || out.w > 256 || out.h > 256)
            return nullptr;
        out.pixels.resize(static_cast<std::size_t>(out.w) * out.h);
        if (!read_at(data, out.pixels.data(), out.pixels.size() * 2)) {
            out.pixels.clear();
            return nullptr;
        }
        return &out;
    }
};

State *g_state = nullptr;

void fill(int x, int y, int w, int h, std::uint16_t color) noexcept {
    auto *px = screen();
    const int x1 = std::min(kWidth, x + w), y1 = std::min(kRows, y + h);
    for (int ty = std::max(y, 0); ty < y1; ++ty)
        for (int tx = std::max(x, 0); tx < x1; ++tx)
            px[ty * kWidth + tx] = color;
}

void clear_all() noexcept {
    auto *px = reinterpret_cast<volatile std::uint32_t *>(screen());
    for (int i = 0; i < kWidth * kRows / 2; ++i)
        px[i] = 0;
}

std::uint16_t text_color(int bgr, int level) noexcept {
    // Black text (Flowey's and the monsters' speech bubbles are white) turns white here.
    const int luma = ((bgr & 0xFF) * 3 + ((bgr >> 8) & 0xFF) * 6 + ((bgr >> 16) & 0xFF)) / 10;
    if (luma < 48)
        bgr = 0xFFFFFF;
    const auto c = [&](int v) { return (v * level / 15) >> 3; };
    return static_cast<std::uint16_t>(0x8000 | c(bgr & 0xFF) | (c((bgr >> 8) & 0xFF) << 5) |
                                      (c((bgr >> 16) & 0xFF) << 10));
}

bool inside(int x, int y) noexcept {
    return x >= kBorder && x < kWidth - kBorder && y >= kBorder && y < kRows - kBorder;
}

const Writer *writer_of(const State &s, const void *id) noexcept {
    for (const auto &w : s.writers)
        if (w.id == id)
            return &w;
    return nullptr;
}

void draw_letter(State &s, const Letter &l, const Placement &p) {
    const auto *f = s.font(l.font);
    const auto *writer = writer_of(s, l.writer);
    if (!f || !writer || f->index[l.character & 255] < 0)
        return;
    const auto &g = f->glyphs[static_cast<std::size_t>(f->index[l.character & 255])];
    const int sx = l.scale_x * p.fit / 256, sy = l.scale_y * p.fit / 256;
    if (sx <= 0 || sy <= 0 || g.w == 0 || g.h == 0)
        return;
    const int dx = p.base_x + ((l.x - writer->origin_x - p.left) * p.fit + 128) / 256 + (g.offset * sx + 128) / 256;
    const int dy = p.base_y + ((l.y - writer->origin_y - p.top) * p.fit + 128) / 256;
    const int dw = std::max(1, (g.w * sx + 128) / 256), dh = std::max(1, (g.h * sy + 128) / 256);
    std::array<std::uint16_t, 16> colors{};
    for (int level = 1; level < 16; ++level)
        colors[static_cast<std::size_t>(level)] = text_color(l.color & 0xFFFFFF, level);
    auto *px = screen();
    const auto put = [&](int x, int y, int v) {
        const int tx = dx + x, ty = dy + y;
        if (v && inside(tx, ty))
            px[ty * kWidth + tx] = colors[static_cast<std::size_t>(v)];
    };
    const int row_bytes = (g.w + 1) / 2;
    const auto *bits = f->bits.data() + g.bits;
    const auto coverage = [&](int x, int y) { return (bits[y * row_bytes + x / 2] >> ((x & 1) * 4)) & 15; };
    if (dw >= g.w && dh >= g.h) {
        if (dw % g.w == 0 && dh % g.h == 0) {
            for (int y = 0; y < dh; ++y)
                for (int x = 0; x < dw; ++x)
                    put(x, y, coverage(x * g.w / dw, y * g.h / dh));
            return;
        }
        // A zoom that is not a whole number: nearest neighbour would make some strokes one pixel
        // wider than others, so blend the four nearest source pixels (8.8 fixed point).
        for (int y = 0; y < dh; ++y) {
            const int fy = std::max(0, ((2 * y + 1) * g.h * 128) / dh - 128);
            const int y0 = std::min(g.h - 1, fy >> 8), y1 = std::min(g.h - 1, y0 + 1), wy = fy & 255;
            for (int x = 0; x < dw; ++x) {
                const int fx = std::max(0, ((2 * x + 1) * g.w * 128) / dw - 128);
                const int x0 = std::min(g.w - 1, fx >> 8), x1 = std::min(g.w - 1, x0 + 1), wx = fx & 255;
                const int top = coverage(x0, y0) * (256 - wx) + coverage(x1, y0) * wx;
                const int bottom = coverage(x0, y1) * (256 - wx) + coverage(x1, y1) * wx;
                const int v = (top * (256 - wy) + bottom * wy + 32768) >> 16;
                put(x, y, std::min(15, v));
            }
        }
        return;
    }
    // Shrinking: average the source pixels of each target pixel, so thin strokes stay visible as
    // grey instead of dropping out, then lift the greys a little.
    static constexpr std::array<std::uint8_t, 16> lift{0, 4, 5, 7, 8, 9, 10, 10, 11, 12, 12, 13, 14, 14, 15, 15};
    const std::size_t cells = static_cast<std::size_t>(dw) * static_cast<std::size_t>(dh);
    s.sums.assign(cells, 0);
    s.counts.assign(cells, 0);
    for (int y = 0; y < g.h; ++y)
        for (int x = 0; x < g.w; ++x) {
            const auto cell =
                static_cast<std::size_t>(std::min(dh - 1, y * dh / g.h) * dw + std::min(dw - 1, x * dw / g.w));
            s.sums[cell] = static_cast<std::uint16_t>(s.sums[cell] + coverage(x, y));
            ++s.counts[cell];
        }
    for (int y = 0; y < dh; ++y)
        for (int x = 0; x < dw; ++x) {
            const auto cell = static_cast<std::size_t>(y * dw + x);
            if (s.counts[cell])
                put(x, y, lift[static_cast<std::size_t>((s.sums[cell] + s.counts[cell] / 2) / s.counts[cell])]);
        }
}

// A portrait's bounds in room units, relative to a writer's origin.
Rect face_bounds(State &s, const Face &face, const Writer &writer) {
    const auto *frame = s.face_frame(face.face, face.frame);
    if (!frame)
        return {0, 0, 0, 0};
    return {face.x - writer.origin_x + frame->x * face.scale_x / 256,
            face.y - writer.origin_y + frame->y * face.scale_y / 256, frame->w * face.scale_x / 256,
            frame->h * face.scale_y / 256};
}

// Draws sprites (portraits beside the first writer's text, or menu icons) placed like a writer's
// text, remembering where they went when rects is given.
void draw_sprites(State &s, const std::vector<Face> &list, const Placement &p, const Writer &writer,
                  std::vector<Rect> *rects) {
    auto *px = screen();
    for (const auto &face : list) {
        const auto *frame = s.face_frame(face.face, face.frame);
        if (!frame)
            continue;
        const auto b = face_bounds(s, face, writer);
        const int dx = p.base_x + ((b.x - p.left) * p.fit + 128) / 256;
        const int dy = p.base_y + ((b.y - p.top) * p.fit + 128) / 256;
        const int dw = std::max(1, (b.w * p.fit + 128) / 256), dh = std::max(1, (b.h * p.fit + 128) / 256);
        for (int y = 0; y < dh; ++y)
            for (int x = 0; x < dw; ++x) {
                const int tx = dx + x, ty = dy + y;
                const auto c = frame->pixels[static_cast<std::size_t>(y * frame->h / dh) * frame->w +
                                             static_cast<std::size_t>(x * frame->w / dw)];
                if ((c & 0x8000) && inside(tx, ty))
                    px[ty * kWidth + tx] = c;
            }
        if (rects)
            rects->push_back({dx, dy, dw, dh});
    }
}

void draw_faces(State &s, const Placement &p, const Writer &writer) {
    draw_sprites(s, s.face_draws, p, writer, &s.face_rects);
}

void lay_out(State &s) {
    s.placements.clear();
    s.icon_draws.clear();
    s.next_widest.clear();
    int cursor = kBorder + 4;
    for (std::size_t wi = 0; wi < s.writers.size(); ++wi) {
        const auto &writer = s.writers[wi];
        // Bounds of this writer's letters (and, for the first one, the portraits), relative to
        // where its text starts. A menu has no start: just the bounds of its letters.
        int left = 0, top = 0, right = 0, bottom = writer.line_height * 3;
        if (writer.menu) {
            left = top = std::numeric_limits<int>::max();
            right = bottom = std::numeric_limits<int>::min();
        }
        std::size_t letter_count = 0;
        for (const auto &l : s.letters) {
            if (l.writer != writer.id)
                continue;
            ++letter_count;
            const auto *f = s.font(l.font);
            if (!f || f->index[l.character & 255] < 0)
                continue;
            const auto &g = f->glyphs[static_cast<std::size_t>(f->index[l.character & 255])];
            const int x0 = l.x - writer.origin_x + g.offset * l.scale_x / 256;
            const int y0 = l.y - writer.origin_y;
            left = std::min(left, x0);
            top = std::min(top, y0);
            right = std::max(right, x0 + g.w * l.scale_x / 256);
            bottom = std::max(bottom, y0 + g.h * l.scale_y / 256);
        }
        if (writer.menu && (left > right || top > bottom)) {
            // No letter the fontpack has: an empty placement, so placements match writers.
            left = top = 0;
            right = bottom = 1;
        } else if (writer.menu) {
            // The cursor heart, where it is beside the menu text.
            const int near_left = left - 40, near_right = right + 40, near_top = top - 12, near_bottom = bottom + 12;
            for (const auto &icon : s.icons) {
                const auto b = face_bounds(s, icon, writer);
                if (b.w <= 0 || b.x + b.w < near_left || b.x > near_right || b.y + b.h < near_top ||
                    b.y > near_bottom)
                    continue;
                s.icon_draws.push_back(icon);
                left = std::min(left, b.x);
                top = std::min(top, b.y);
                right = std::max(right, b.x + b.w);
                bottom = std::max(bottom, b.y + b.h);
            }
        }
        if (wi == 0 && !writer.menu)
            for (const auto &face : s.face_draws) {
                const auto b = face_bounds(s, face, writer);
                if (b.w <= 0)
                    continue;
                left = std::min(left, b.x);
                top = std::min(top, b.y);
                right = std::max(right, b.x + b.w);
                bottom = std::max(bottom, b.y + b.h);
            }
        // Original size, unless the lines are taller than kMaxLine (the 640x480 battle text) or
        // the text is wider than the screen.
        const int avail = kWidth - 2 * kMargin;
        int span = std::max(1, right - left);
        if (!writer.menu) {
            // Battle text (taller lines than kMaxLine) is shrunk to its full width from the first
            // letter, so it keeps one size while it types out.
            if (writer.line_height > kMaxLine && writer.end_x > writer.origin_x)
                span = std::max(span, writer.end_x - writer.origin_x);
            // Fewer letters than last time: a new message, which starts from its own width.
            for (const auto &w : s.widest)
                if (w.id == writer.id && letter_count >= w.letters)
                    span = std::max(span, w.span);
            s.next_widest.push_back({writer.id, letter_count, span});
        }
        int fit = 256;
        int base_x = kMargin;
        if (writer.menu) {
            // A little larger than in the game, as long as it fits what is left of the screen.
            const int height = std::max(1, bottom - top);
            const int avail_height = std::max(16, kRows - kBorder - 4 - cursor);
            fit = std::min({kMenuZoom, avail * 256 / span, avail_height * 256 / height});
            fit = std::max(fit, 64);
            base_x = std::max(kMargin, (kWidth - span * fit / 256) / 2);
        } else if (writer.line_height > kMaxLine) {
            fit = kMaxLine * 256 / writer.line_height;
        }
        if (span * fit > avail * 256)
            fit = avail * 256 / span;
        s.placements.push_back(Placement{writer.id, left, top, fit, base_x, cursor});
        cursor += ((bottom - top) * fit + 255) / 256 + 6;
    }
    s.box_bottom = s.writers.empty() ? 0 : std::min(kRows, cursor + 2);
    s.widest.swap(s.next_widest);
}

void redraw(State &s) {
    clear_all();
    s.face_rects.clear();
    if (s.writers.empty())
        return;
    draw_faces(s, s.placements[0], s.writers[0]);
    for (std::size_t wi = 0; wi < s.writers.size(); ++wi)
        if (s.writers[wi].menu && wi < s.placements.size())
            draw_sprites(s, s.icon_draws, s.placements[wi], s.writers[wi], nullptr);
    for (const auto &l : s.letters)
        for (std::size_t wi = 0; wi < s.writers.size(); ++wi)
            if (s.writers[wi].id == l.writer)
                draw_letter(s, l, s.placements[wi]);
    // A frame like the game's text box.
    const int bottom = s.box_bottom;
    fill(0, 0, kWidth, kBorder, kWhite);
    fill(0, bottom - kBorder, kWidth, kBorder, kWhite);
    fill(0, 0, kBorder, bottom, kWhite);
    fill(kWidth - kBorder, 0, kBorder, bottom, kWhite);
}

} // namespace

void dsi_subtext_init(const std::filesystem::path &dir) {
    if (g_state)
        return;
    const auto path = (dir / "regml-dsi.fontpack").string();
    const int fd = ::open(path.c_str(), O_RDONLY);
    if (fd < 0) {
        std::printf("Sin dialogos abajo: falta %s\n", path.c_str());
        return;
    }
    try {
        auto state = std::make_unique<State>();
        state->fd = fd;
        std::uint8_t head[dsi_fontpack_header_bytes];
        if (!state->read_at(0, head, sizeof head) ||
            std::memcmp(head, dsi_fontpack_magic.data(), dsi_fontpack_magic.size()) != 0) {
            std::printf("regml-dsi.fontpack es de otra version: generalo de nuevo\n");
            ::close(fd);
            return;
        }
        const auto count = State::le32(head + 8);
        const auto faces_at = State::le32(head + 12);
        if (count > 4096) {
            ::close(fd);
            return;
        }
        std::vector<std::uint8_t> table(static_cast<std::size_t>(count) * 4);
        if (!state->read_at(dsi_fontpack_header_bytes, table.data(), table.size())) {
            ::close(fd);
            return;
        }
        state->font_offsets.resize(count);
        for (std::size_t i = 0; i < count; ++i)
            state->font_offsets[i] = State::le32(table.data() + i * 4);
        state->fonts.resize(count);
        std::uint8_t face_head[4];
        if (faces_at && state->read_at(faces_at, face_head, sizeof face_head)) {
            const auto face_count = std::min<std::uint32_t>(State::le32(face_head), 4096);
            std::vector<std::uint8_t> entries(face_count * dsi_fontpack_face_bytes);
            if (state->read_at(faces_at + 4, entries.data(), entries.size()))
                for (std::uint32_t i = 0; i < face_count; ++i) {
                    const auto *e = entries.data() + i * dsi_fontpack_face_bytes;
                    state->faces.push_back(FaceSprite{State::le32(e), static_cast<std::int16_t>(State::le16(e + 4)),
                                                      static_cast<std::int16_t>(State::le16(e + 6)),
                                                      State::le16(e + 8), e[10], State::le32(e + 12)});
                }
            std::sort(state->faces.begin(), state->faces.end(),
                      [](const FaceSprite &a, const FaceSprite &b) { return a.sprite < b.sprite; });
        }
        state->letters.reserve(256);
        state->shown_letters.reserve(256);
        g_state = state.release();
    } catch (const std::bad_alloc &) {
        ::close(fd);
        return;
    }
    // Lower screen: the console keeps its text layer on top, the dialogue bitmap goes under it.
    consoleClear();
    consoleSetWindow(nullptr, 0, kConsoleFirstRow, 32, 24 - kConsoleFirstRow);
    REG_BG3CNT_SUB = static_cast<std::uint16_t>(BG_BMP16_256x256 | BG_BMP_BASE(kBitmapBase) | BG_PRIORITY(3));
    REG_BG3PA_SUB = 1 << 8;
    REG_BG3PB_SUB = 0;
    REG_BG3PC_SUB = 0;
    REG_BG3PD_SUB = 1 << 8;
    REG_BG3X_SUB = 0;
    REG_BG3Y_SUB = 0;
    clear_all();
    // Window 0 covers the console rows and shows only the console there; elsewhere both layers.
    // (Registers: left << 8 | right, top << 8 | bottom; layer bits 0-3 are BG0-BG3.)
#ifndef REG_WIN0H_SUB
#define REG_WIN0H_SUB (*(volatile std::uint16_t *)0x04001040)
#define REG_WIN0V_SUB (*(volatile std::uint16_t *)0x04001044)
#define REG_WININ_SUB (*(volatile std::uint16_t *)0x04001048)
#define REG_WINOUT_SUB (*(volatile std::uint16_t *)0x0400104A)
#endif
    REG_WIN0H_SUB = 0 << 8 | 255;
    REG_WIN0V_SUB = static_cast<std::uint16_t>(kRows << 8 | 192);
    REG_WININ_SUB = 1 << 0;
    REG_WINOUT_SUB = 1 << 0 | 1 << 3;
    REG_DISPCNT_SUB = MODE_5_2D | DISPLAY_BG0_ACTIVE | DISPLAY_BG3_ACTIVE | DISPLAY_WIN0_ON;
    std::printf("Subtext: %u faces\n", static_cast<unsigned>(g_state->faces.size()));
}

void dsi_subtext_frame_begin() noexcept {
    if (!g_state)
        return;
    g_state->letters.clear();
    g_state->writers.clear();
    g_state->face_draws.clear();
    g_state->icons.clear();
    // Drop the glyphs of fonts unused for about ten seconds (they load again when needed).
    if ((++g_state->frame & 63) == 0)
        for (auto &f : g_state->fonts)
            if (f.loaded && g_state->frame - f.last_used > 600) {
                f.loaded = false;
                std::vector<GlyphInfo>().swap(f.glyphs);
                std::vector<std::uint8_t>().swap(f.bits);
            }
}

void dsi_subtext_letter(const void *writer, double origin_x, double origin_y, double line_height, double end_x,
                        int font,
                        unsigned character, double x, double y, int color, double scale_x, double scale_y,
                        double angle) noexcept {
    auto *s = g_state;
    if (!s || angle != 0 || !(scale_x > 0) || !(scale_y > 0) || s->letters.size() >= 2048)
        return;
    const auto round = [](double v) { return static_cast<int>(std::lround(std::isfinite(v) ? v : 0)); };
    try {
        if (!writer_of(*s, writer))
            s->writers.push_back(Writer{writer, round(origin_x), round(origin_y), std::max(0, round(line_height)),
                                        round(end_x)});
        s->letters.push_back(Letter{writer, round(x), round(y), font, character, color,
                                    round(std::min(scale_x, 8.0) * 256), round(std::min(scale_y, 8.0) * 256)});
    } catch (const std::bad_alloc &) {
    }
}

bool dsi_subtext_needs_writer(const void *writer) noexcept {
    return g_state && !writer_of(*g_state, writer);
}

bool dsi_subtext_writer_drawing = false;

void dsi_subtext_menu_letter(int font, unsigned character, double x, double y, int color, double scale_x,
                             double scale_y) noexcept {
    auto *s = g_state;
    if (!s || dsi_subtext_writer_drawing || character == ' ' || !(scale_x > 0) || !(scale_y > 0) ||
        s->letters.size() >= 2048)
        return;
    const auto round = [](double v) { return static_cast<int>(std::lround(std::isfinite(v) ? v : 0)); };
    try {
        if (!writer_of(*s, &kMenuTag)) {
            Writer menu{&kMenuTag, 0, 0, 0, 0};
            menu.menu = true;
            s->writers.push_back(menu);
        }
        s->letters.push_back(Letter{&kMenuTag, round(x), round(y), font, character, color,
                                    round(std::min(scale_x, 8.0) * 256), round(std::min(scale_y, 8.0) * 256)});
    } catch (const std::bad_alloc &) {
    }
}

void dsi_subtext_sprite(int sprite, unsigned frame, double x, double y, double scale_x, double scale_y,
                        double alpha) noexcept {
    auto *s = g_state;
    if (!s || s->faces.empty() || sprite < 0 || !(alpha > 0) || !(scale_x > 0) || !(scale_y > 0))
        return;
    const int face = s->find_face(static_cast<std::uint32_t>(sprite));
    if (face < 0)
        return;
    const auto &f = s->faces[static_cast<std::size_t>(face)];
    const auto round = [](double v) { return static_cast<int>(std::lround(std::isfinite(v) ? v : 0)); };
    auto &list = f.kind == 1 ? s->icons : s->face_draws;
    if (list.size() >= 8)
        return;
    try {
        list.push_back(Face{face, frame, round(x - f.ox * scale_x), round(y - f.oy * scale_y),
                            round(std::min(scale_x, 8.0) * 256), round(std::min(scale_y, 8.0) * 256)});
    } catch (const std::bad_alloc &) {
    }
}

void dsi_subtext_present() noexcept {
    auto *s = g_state;
    if (!s)
        return;
    // Portraits only show with a text writer on screen.
    if (s->writers.empty())
        s->face_draws.clear();
    if (s->letters == s->shown_letters && s->face_draws == s->shown_faces && s->icons == s->shown_icons)
        return;
    try {
        // Menu text goes below the dialogue.
        std::stable_partition(s->writers.begin(), s->writers.end(), [](const Writer &w) { return !w.menu; });
        lay_out(*s);
        // A new line can make the frame taller without moving the text: redraw it all then.
        const bool typing = s->placements == s->shown_placements && s->box_bottom == s->shown_box_bottom &&
                            !s->writers.empty() && s->icons == s->shown_icons &&
                            s->letters.size() >= s->shown_letters.size() &&
                            std::equal(s->shown_letters.begin(), s->shown_letters.end(), s->letters.begin());
        if (typing) {
            // Only the new letters, and the portrait when it changed (its mouth moves).
            if (!(s->face_draws == s->shown_faces)) {
                for (const auto &r : s->face_rects)
                    fill(std::max(r.x, kBorder), std::max(r.y, kBorder), r.w, r.h, 0);
                s->face_rects.clear();
                draw_faces(*s, s->placements[0], s->writers[0]);
            }
            for (std::size_t i = s->shown_letters.size(); i < s->letters.size(); ++i)
                for (std::size_t wi = 0; wi < s->writers.size(); ++wi)
                    if (s->writers[wi].id == s->letters[i].writer)
                        draw_letter(*s, s->letters[i], s->placements[wi]);
        } else {
            redraw(*s);
        }
        s->shown_letters = s->letters;
        s->shown_faces = s->face_draws;
        s->shown_icons = s->icons;
        s->shown_placements = s->placements;
        s->shown_box_bottom = s->box_bottom;
    } catch (const std::bad_alloc &) {
    }
}

bool dsi_subtext_active() noexcept {
    return g_state != nullptr;
}

void dsi_subtext_release_console() noexcept {
    if (!g_state)
        return;
    REG_DISPCNT_SUB = MODE_0_2D | DISPLAY_BG0_ACTIVE;
    consoleSetWindow(nullptr, 0, 0, 32, 24);
    consoleClear();
    g_state->letters.clear();
    g_state->shown_letters.clear();
}

} // namespace regml
#else
namespace regml {
void dsi_subtext_init(const std::filesystem::path &) {}
void dsi_subtext_frame_begin() noexcept {}
void dsi_subtext_letter(const void *, double, double, double, double, int, unsigned, double, double, int, double,
                        double, double) noexcept {}
bool dsi_subtext_needs_writer(const void *) noexcept { return false; }
bool dsi_subtext_writer_drawing = false;
void dsi_subtext_menu_letter(int, unsigned, double, double, int, double, double) noexcept {}
void dsi_subtext_sprite(int, unsigned, double, double, double, double, double) noexcept {}
void dsi_subtext_present() noexcept {}
bool dsi_subtext_active() noexcept {
    return false;
}
void dsi_subtext_release_console() noexcept {}
} // namespace regml
#endif
