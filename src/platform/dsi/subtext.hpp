#pragma once
// Lower-screen dialogue: the letters Undertale's text writer draws each frame are drawn again,
// sharp and at their original size, on the DSi's lower screen (the upper one shrinks the game's
// 320x240 view to 256x192, which blurs small text). Needs regml-dsi.fontpack next to data.win.
#include <filesystem>

namespace regml {

// Opens <dir>/regml-dsi.fontpack and sets up the lower screen; without the file it does nothing.
void dsi_subtext_init(const std::filesystem::path &dir);
// Called before each game step: forget the letters of the previous one.
void dsi_subtext_frame_begin() noexcept;
// One letter drawn by a text writer. writer identifies the writer instance; (origin_x, origin_y) is
// where its text starts, line_height its line spacing and end_x where its lines wrap, all in room
// units, as is (x, y). color is GameMaker's 0xBBGGRR.
void dsi_subtext_letter(const void *writer, double origin_x, double origin_y, double line_height, double end_x,
                        int font, unsigned character, double x, double y, int color, double scale_x, double scale_y,
                        double angle) noexcept;
// Whether dsi_subtext_letter would use the origin, line height and end it is given for this writer
// (the first letter of each writer in a step); later letters may pass anything there.
bool dsi_subtext_needs_writer(const void *writer) noexcept;
// Set while a text writer draws its letters, so its draw_text calls are not taken for menu text.
extern bool dsi_subtext_writer_drawing;
// One letter of text drawn outside a writer (menus, titles): shown below the dialogue, a little
// larger when it fits. (x, y) is its pen position in room units.
void dsi_subtext_menu_letter(int font, unsigned character, double x, double y, int color, double scale_x,
                             double scale_y) noexcept;
// A sprite drawn this step; portraits (sprites the fontpack has) go beside the text, the cursor
// heart beside menu text. (x, y) is
// where the sprite's origin is drawn, in room units.
void dsi_subtext_sprite(int sprite, unsigned frame, double x, double y, double scale_x, double scale_y,
                        double alpha) noexcept;
// Called after each game step: redraws the lower screen when its letters changed.
void dsi_subtext_present() noexcept;
// Whether regml-dsi.fontpack was loaded.
bool dsi_subtext_active() noexcept;
// Gives the whole lower screen back to the console (error messages).
void dsi_subtext_release_console() noexcept;

} // namespace regml
