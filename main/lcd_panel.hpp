#pragma once

#include <cstdint>

#include "esp_err.h"

namespace lcd_panel
{
enum class TextEncoding : std::uint8_t
{
    ISO8859_1 = 0,
    ISO8859_15 = 1,
    ISO8859_2 = 2,
    ISO8859_4 = 4,
    ISO8859_5 = 5,
    ISO8859_7 = 7,
    UTF8 = 0xFF, // terminal UI texts
};

// A rectangle in LCD pixels.
struct Rect
{
    int x = 0;
    int y = 0;
    int width = 0;
    int height = 0;
};

esp_err_t init();
// Unicode code point of one byte in an ISO 8859 code page of ISO 11783-6
// (0x80-0x9F and unassigned bytes give '?').
std::uint16_t decode_iso8859(std::uint8_t value, TextEncoding encoding);
bool is_ready();
esp_err_t begin_frame();
esp_err_t present();
// Ends the frame without showing it. The draw buffer then differs from the
// LCD: the next frame must redraw everything, and copy_frame() waits for it.
void discard_frame();
// Offscreen drawing: until end_offscreen(), every drawing function draws into
// pixels (width x height RGB565, row by row) instead of the LCD draw buffer, in
// a full-screen area of that size without view transform. It waits for the LCD
// frame like begin_frame(), so call it outside begin_frame()/present().
esp_err_t begin_offscreen(std::uint16_t *pixels, int width, int height);
void end_offscreen();
// Copies the last presented frame (board::LCD_WIDTH x board::LCD_HEIGHT RGB565,
// landscape) into destination. Only backends whose draw buffer keeps the last
// frame (supports_partial_present()) can do this; returns false otherwise,
// and when no frame is shown within 3 s (the last present failed or the frame
// was discarded, so the LCD shows an older frame).
bool copy_frame(std::uint16_t *destination);
// Partial update: the draw buffer keeps the last frame between frames, so a caller
// can redraw a few rectangles (with set_frame_clip()) and show only those.
// Counts begin_frame() calls, so a caller can tell whether someone else drew
// into the buffer since its own last frame.
std::uint32_t frame_generation();
bool supports_partial_present();
// Shows only these rectangles of the draw buffer and ends the frame.
esp_err_t present_rects(const Rect *rects, int count);
// Limits all drawing of the current frame to this LCD rectangle, on top of every
// clip set with set_clip_rect(); fill() fills only the rectangle.
void set_frame_clip(const Rect &rect);
void clear_frame_clip();
// LCD rectangle covered by a rectangle in current drawing coordinates.
Rect to_lcd_rect(int x, int y, int width, int height);
void set_view_transform(int offset_x, int offset_y, int scale_numerator, int scale_denominator);
void set_view_transform_xy(int offset_x,
                           int offset_y,
                           int scale_x_numerator,
                           int scale_x_denominator,
                           int scale_y_numerator,
                           int scale_y_denominator);
void reset_view_transform();
// Rounding of scaled coordinates: true (default) to the nearest physical
// pixel, false rounded down. Kept by set_view_transform(); returns the
// previous setting.
bool set_view_rounding(bool nearest);
void set_clip_rect(int x, int y, int width, int height);
void reset_clip_rect();
// Current clip in LCD pixels, to restore it after a nested clip.
Rect get_clip_rect();
void restore_clip_rect(const Rect &rect);
// Narrows the current clip to a rectangle in current drawing coordinates
// (view transform applied), e.g. to clip text pixel-wise to its object.
void intersect_clip_rect(int x, int y, int width, int height);
// All coordinates are relative to the current drawing area. begin_frame()
// selects the whole LCD; use_ui_area() selects the centered UI_WIDTH x UI_HEIGHT
// window the menu and status screens are laid out for, scaled by
// board::UI_SCALE_NUMERATOR / UI_SCALE_DENOMINATOR.
void use_full_screen();
void use_ui_area();
// LCD position of a point in the current drawing area (without view transform).
int to_lcd_x(int x);
int to_lcd_y(int y);
esp_err_t fill(std::uint16_t color);
esp_err_t fill_rect(int x, int y, int width, int height, std::uint16_t color);
// Fills a rectangle given in LCD pixels (as to_lcd_rect() returns them),
// ignoring the view transform; the clip applies.
esp_err_t fill_lcd_rect(int x, int y, int width, int height, std::uint16_t color);
// RGB565 pixel already drawn in this frame at a point in current drawing
// coordinates; fallback when the point is outside the frame or no frame is open.
std::uint16_t read_pixel(int x, int y, std::uint16_t fallback);
esp_err_t draw_rgb565(int x, int y, int width, int height, const std::uint16_t *pixels,
                      int source_width = 0, int source_height = 0);
// Draws an image with R, G, B, A bytes per pixel over what is there, scaled to
// the logical width x height rectangle straight at LCD resolution.
esp_err_t draw_rgba(int x, int y, int width, int height, const std::uint32_t *pixels, int source_width, int source_height);
// Fills a rectangle with a colour that covers alpha / 255 of what is there.
esp_err_t blend_rect(int x, int y, int width, int height, std::uint16_t color, std::uint8_t alpha);
// Layer for an object with non-opaque colours (see alpha_layer_model.hpp).
// begin_layer() redirects all drawing into the colour plane and limits it to
// area (LCD pixels), whose height it cuts to what the layer holds. After
// next_layer_plane() drawing goes into the transmittance plane. end_layer()
// restores target and clip and, with show, blends both planes over the frame.
// False without memory: then nothing changes.
bool begin_layer(Rect &area);
void next_layer_plane();
void end_layer(bool show);
void draw_line(int x0, int y0, int x1, int y1, std::uint16_t color, int thickness = 1);
// Diagonal hatching (lower left to upper right) over a rectangle, lines spacing
// drawing pixels apart. Only the part inside the current clip is visited, so a
// huge, mostly clipped rectangle costs no more than its visible area.
void hatch_rect(int x, int y, int width, int height, int spacing, std::uint16_t color);
// Like draw_line, but each end covers all physical pixels of the logical pen
// square at that end, also at a fractional view scale (VT Output Line).
void draw_line_covering_ends(int x0, int y0, int x1, int y1, std::uint16_t color, int thickness = 1);
// UTF-8 UI text in 6x10 cells per scale step.
void draw_text(int x, int y, int scale, const char *text, std::uint16_t color);
// Number of characters in a UTF-8 UI text.
int text_length(const char *text);
void draw_text_sized(int x,
                     int y,
                     int character_width,
                     int character_height,
                     const char *text,
                     std::uint16_t color,
                     bool bold = false,
                     bool underlined = false,
                     bool crossed_out = false,
                     TextEncoding encoding = TextEncoding::ISO8859_1,
                     bool italic = false);
// Proportional fonts (Font Attributes style bit 7): UTF-8 text in Roboto with
// its own advance per character, character_height VT pixels high. Widths are in
// VT pixels; a character without a glyph takes the width of '?'.
float proportional_advance(std::uint16_t codepoint, int character_height);
float proportional_text_width(const char *text, int character_height);
void draw_text_proportional(int x,
                            int y,
                            int character_height,
                            const char *text,
                            std::uint16_t color,
                            bool bold = false,
                            bool underlined = false,
                            bool crossed_out = false,
                            bool italic = false);
}
