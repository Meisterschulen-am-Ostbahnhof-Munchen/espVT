#pragma once

#include <cstdint>
#include <vector>

// Raster routines for the canvas of a Graphics Context object (ISO 11783-6
// B.18, F.56). A canvas holds one colour palette index per pixel. Everything
// here is plain C++ without ESP-IDF or AgIsoStack++, so the host test in
// tools/test_gc_canvas.cpp compiles it as it is.
//
// Drawing is clipped to the canvas (F.56). A colour index the canvas format
// cannot hold (colour_limit) is treated as transparent and not written, like
// the colours of a drawn VT object outside the canvas format (Table F.1, Draw
// VT Object).
namespace gc_canvas
{
constexpr int NO_COLOUR = -1;

struct Canvas
{
    std::uint8_t *pixels = nullptr; ///< width * height palette indices, row by row
    int width = 0;
    int height = 0;
    int colour_limit = 256; ///< 2 (monochrome), 16 (4 bit) or 256 (8 bit)
};

struct Point
{
    int x = 0;
    int y = 0;
};

// Square brush of a Line Attributes object: width pixels, line art one bit per
// pen width along the line, bit 15 first and repeating. A width of 0 or no
// colour draws nothing (line suppression).
struct Pen
{
    int colour = NO_COLOUR;
    int width = 1;
    std::uint16_t line_art = 0xFFFF;
};

// Interior of a shape: nothing, one colour, or a Picture Graphic's palette
// indices repeated across the canvas from its upper left corner.
struct Fill
{
    enum class Kind : std::uint8_t
    {
        None,
        Solid,
        Pattern,
    };
    Kind kind = Kind::None;
    int colour = NO_COLOUR;
    const std::uint8_t *pattern = nullptr;
    int pattern_width = 0;
    int pattern_height = 0;
};

// Number of colours a Graphics Context or Picture Graphic format holds
// (0 monochrome, 1 = 4 bit, 2 = 8 bit; Table B.59).
int colour_limit_of_format(std::uint8_t format);

void fill_canvas(Canvas &canvas, int colour);
void set_pixel(Canvas &canvas, int x, int y, int colour);
void fill_rect(Canvas &canvas, int x, int y, int width, int height, int colour);
void fill_rect(Canvas &canvas, int x, int y, int width, int height, const Fill &fill);

// Line from a to b, both end pixels included, as the Output Line drawing rules
// place the brush. phase counts pen steps of earlier segments, so line art
// continues along a polyline; pass nullptr to start at bit 15.
void draw_line(Canvas &canvas, Point a, Point b, const Pen &pen, int *phase = nullptr);

// Output Rectangle rules: the border lies inside the width x height rectangle,
// the fill covers the interior only.
void draw_rectangle(Canvas &canvas, int x, int y, int width, int height, const Pen &pen, const Fill &fill);

// Closed ellipse inside the width x height rectangle: the border is pen.width
// pixels thick along the inside of the bounding ellipse, the fill covers the
// interior. Line art is not applied to the ellipse border.
void draw_ellipse(Canvas &canvas, int x, int y, int width, int height, const Pen &pen, const Fill &fill);

// Polygon through the points in order. A closed polygon (last point equals the
// first) is filled scan-line wise (even-odd at pixel centres), then the border
// is drawn over it.
void draw_polygon(Canvas &canvas, const std::vector<Point> &points, bool closed, const Pen &pen, const Fill &fill);

// Text and other masks: coverage holds width * height values 0..255; pixels
// at or above threshold get foreground, the others background (NO_COLOUR for
// transparent).
void draw_coverage(Canvas &canvas,
                   int x,
                   int y,
                   int width,
                   int height,
                   const std::uint8_t *coverage,
                   int foreground,
                   int background,
                   std::uint8_t threshold = 128);

// Zoom of the viewport (Table B.59, F.56): canvas pixels advance by 1/zoom per
// viewport pixel from the viewport's upper left corner. F.56 defines zoom > 0
// (2.0 = 2:1 magnification, 0.5 = 1:2 demagnification). espVT reads a
// negative zoom as demagnification by its magnitude (-2.0 = 1:2) and 0 as 1:1.
double magnification(float zoom);
// Canvas coordinate shown at viewport pixel `offset` from a viewport origin.
int viewport_to_canvas(int origin, int offset, double magnification);

// Copy Canvas to Picture Graphic (Table F.1): the upper left min(width) x
// min(height) area. Pixels with transparent_colour (NO_COLOUR for none) and
// colours the picture cannot hold are not copied.
void copy_canvas_to_picture(const Canvas &canvas,
                            std::uint8_t *picture,
                            int picture_width,
                            int picture_height,
                            int picture_colour_limit,
                            int transparent_colour);

// Copy Viewport to Picture Graphic (Table F.1): the viewport as shown (panned
// and zoomed), clipped to the picture. Viewport pixels outside the canvas are
// not copied, nor are transparent_colour and colours the picture cannot hold.
void copy_viewport_to_picture(const Canvas &canvas,
                              int viewport_x,
                              int viewport_y,
                              int viewport_width,
                              int viewport_height,
                              float zoom,
                              std::uint8_t *picture,
                              int picture_width,
                              int picture_height,
                              int picture_colour_limit,
                              int transparent_colour);
}
