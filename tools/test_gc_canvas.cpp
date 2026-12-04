// Host test for the Graphics Context raster routines in main/gc_canvas.cpp.
//
//   c++ -std=c++17 -Imain tools/test_gc_canvas.cpp main/gc_canvas.cpp -o /tmp/gc && /tmp/gc

#include "gc_canvas.hpp"

#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

namespace
{
int failures = 0;

void check(bool condition, const char *what, int line)
{
    if (!condition)
    {
        std::printf("FAIL line %d: %s\n", line, what);
        ++failures;
    }
}
#define CHECK(condition) check((condition), #condition, __LINE__)

struct TestCanvas
{
    std::vector<std::uint8_t> storage;
    gc_canvas::Canvas canvas;

    TestCanvas(int width, int height, int limit = 256, int background = 0) :
      storage(static_cast<std::size_t>(width) * height, 0)
    {
        canvas.pixels = storage.data();
        canvas.width = width;
        canvas.height = height;
        canvas.colour_limit = limit;
        gc_canvas::fill_canvas(canvas, background);
    }

    int at(int x, int y) const
    {
        return storage[static_cast<std::size_t>(y) * canvas.width + x];
    }

    int count(int colour) const
    {
        int result = 0;
        for (const auto value : storage)
        {
            result += (value == colour) ? 1 : 0;
        }
        return result;
    }

    // Rows as text, '.' for the background 0 and a hex digit otherwise
    std::string row(int y) const
    {
        std::string text;
        for (int x = 0; x < canvas.width; ++x)
        {
            const int value = at(x, y);
            text.push_back(value == 0 ? '.' : "0123456789ABCDEF"[value & 0xF]);
        }
        return text;
    }
};

gc_canvas::Pen pen(int colour, int width = 1, std::uint16_t art = 0xFFFF)
{
    gc_canvas::Pen result;
    result.colour = colour;
    result.width = width;
    result.line_art = art;
    return result;
}

gc_canvas::Fill solid(int colour)
{
    gc_canvas::Fill result;
    result.kind = gc_canvas::Fill::Kind::Solid;
    result.colour = colour;
    return result;
}

void test_fill_and_formats()
{
    CHECK(gc_canvas::colour_limit_of_format(0) == 2);
    CHECK(gc_canvas::colour_limit_of_format(1) == 16);
    CHECK(gc_canvas::colour_limit_of_format(2) == 256);

    TestCanvas canvas(8, 4, 256, 7);
    CHECK(canvas.count(7) == 32);

    // A monochrome canvas cannot hold colour 12; it is not written
    TestCanvas mono(4, 4, 2, 1);
    gc_canvas::set_pixel(mono.canvas, 1, 1, 12);
    CHECK(mono.at(1, 1) == 1);
    gc_canvas::set_pixel(mono.canvas, 1, 1, 0);
    CHECK(mono.at(1, 1) == 0);
}

void test_clipping()
{
    TestCanvas canvas(10, 10);
    gc_canvas::fill_rect(canvas.canvas, -5, -5, 8, 8, 3);
    CHECK(canvas.count(3) == 9);
    CHECK(canvas.at(2, 2) == 3);
    CHECK(canvas.at(3, 3) == 0);

    // Far outside, also with the 16 bit extremes of a cursor and size
    gc_canvas::fill_rect(canvas.canvas, 32767, 32767, 65535, 65535, 4);
    gc_canvas::fill_rect(canvas.canvas, -32768, -32768, 65535, 65535, 5);
    CHECK(canvas.count(5) == 100);
    gc_canvas::set_pixel(canvas.canvas, -1, 0, 6);
    gc_canvas::set_pixel(canvas.canvas, 10, 0, 6);
    CHECK(canvas.count(6) == 0);

    // A long line far outside the canvas ends quickly and draws nothing
    TestCanvas empty(10, 10);
    gc_canvas::draw_line(empty.canvas, { -32768, -32768 }, { 32767, -32768 }, pen(1, 3));
    CHECK(empty.count(1) == 0);
    // A line crossing the canvas is clipped to it
    gc_canvas::draw_line(empty.canvas, { -100, 4 }, { 100, 4 }, pen(1));
    CHECK(empty.count(1) == 10);
}

void test_lines()
{
    TestCanvas canvas(10, 10);
    gc_canvas::draw_line(canvas.canvas, { 0, 0 }, { 9, 9 }, pen(1));
    for (int i = 0; i < 10; ++i)
    {
        CHECK(canvas.at(i, i) == 1);
    }
    CHECK(canvas.count(1) == 10);

    // Both end pixels, either direction
    TestCanvas back(10, 3);
    gc_canvas::draw_line(back.canvas, { 7, 1 }, { 2, 1 }, pen(2));
    CHECK(back.row(1) == "..222222..");

    // Square brush: width 3 covers one pixel before and one after the centre
    TestCanvas wide(10, 5);
    gc_canvas::draw_line(wide.canvas, { 2, 2 }, { 7, 2 }, pen(1, 3));
    CHECK(wide.row(0) == "..........");
    CHECK(wide.row(1) == ".11111111.");
    CHECK(wide.row(2) == ".11111111.");
    CHECK(wide.row(3) == ".11111111.");
    // Width 2: one pixel before the centre, none after
    TestCanvas even(6, 4);
    gc_canvas::draw_line(even.canvas, { 2, 2 }, { 3, 2 }, pen(1, 2));
    CHECK(even.row(1) == ".111..");
    CHECK(even.row(2) == ".111..");
    CHECK(even.row(3) == "......");

    // Line art 1010...: one bit per pen width
    TestCanvas dashed(16, 1);
    gc_canvas::draw_line(dashed.canvas, { 0, 0 }, { 15, 0 }, pen(1, 1, 0xAAAA));
    CHECK(dashed.row(0) == "1.1.1.1.1.1.1.1.");
    TestCanvas dashed2(16, 2);
    gc_canvas::draw_line(dashed2.canvas, { 1, 1 }, { 14, 1 }, pen(1, 2, 0xAAAA));
    CHECK(dashed2.row(0) == "11..11..11..11..");

    // Line suppression: no colour, width 0 or line art 0
    TestCanvas none(4, 4);
    gc_canvas::draw_line(none.canvas, { 0, 0 }, { 3, 3 }, pen(gc_canvas::NO_COLOUR));
    gc_canvas::draw_line(none.canvas, { 0, 0 }, { 3, 3 }, pen(1, 0));
    gc_canvas::draw_line(none.canvas, { 0, 0 }, { 3, 3 }, pen(1, 1, 0));
    CHECK(none.count(1) == 0);

    // Line art continues along a polyline
    TestCanvas poly(9, 1);
    int phase = 0;
    gc_canvas::draw_line(poly.canvas, { 0, 0 }, { 3, 0 }, pen(1, 1, 0xAAAA), &phase);
    CHECK(phase == 3);
}

void test_rectangles()
{
    // Border inside the rectangle, fill in the interior only
    TestCanvas canvas(8, 6);
    gc_canvas::draw_rectangle(canvas.canvas, 1, 1, 6, 4, pen(1), solid(2));
    CHECK(canvas.row(0) == "........");
    CHECK(canvas.row(1) == ".111111.");
    CHECK(canvas.row(2) == ".122221.");
    CHECK(canvas.row(3) == ".122221.");
    CHECK(canvas.row(4) == ".111111.");
    CHECK(canvas.row(5) == "........");

    // Width 2 border
    TestCanvas thick(8, 6);
    gc_canvas::draw_rectangle(thick.canvas, 0, 0, 8, 6, pen(1, 2), solid(3));
    CHECK(thick.row(1) == "11111111");
    CHECK(thick.row(2) == "11333311");
    CHECK(thick.row(3) == "11333311");
    CHECK(thick.row(4) == "11111111");

    // No line attributes: only the fill, over the whole rectangle
    TestCanvas fill_only(4, 3);
    gc_canvas::draw_rectangle(fill_only.canvas, 0, 0, 4, 3, pen(gc_canvas::NO_COLOUR), solid(4));
    CHECK(fill_only.count(4) == 12);

    // No fill: the interior stays
    TestCanvas outline(5, 5, 256, 9);
    gc_canvas::draw_rectangle(outline.canvas, 0, 0, 5, 5, pen(1), gc_canvas::Fill{});
    CHECK(outline.at(2, 2) == 9);
    CHECK(outline.count(1) == 16);

    // Line art around the border, clockwise from the upper left corner
    TestCanvas art(4, 3);
    gc_canvas::draw_rectangle(art.canvas, 0, 0, 4, 3, pen(1, 1, 0xAAAA), gc_canvas::Fill{});
    CHECK(art.row(0) == "1.1.");
    CHECK(art.at(3, 1) == 1);

    // Pattern fill anchored at the canvas origin
    const std::uint8_t pattern[] = { 5, 6, 7, 8 };
    gc_canvas::Fill patterned;
    patterned.kind = gc_canvas::Fill::Kind::Pattern;
    patterned.pattern = pattern;
    patterned.pattern_width = 2;
    patterned.pattern_height = 2;
    TestCanvas tiles(5, 4);
    gc_canvas::draw_rectangle(tiles.canvas, 1, 1, 4, 3, pen(gc_canvas::NO_COLOUR), patterned);
    CHECK(tiles.at(1, 1) == 8);
    CHECK(tiles.at(2, 1) == 7);
    CHECK(tiles.at(2, 2) == 5);
    CHECK(tiles.at(0, 0) == 0);
}

void test_ellipses()
{
    // A filled circle of diameter 9 is symmetric and touches the middle of each side
    TestCanvas canvas(9, 9);
    gc_canvas::draw_ellipse(canvas.canvas, 0, 0, 9, 9, pen(1), solid(2));
    for (int y = 0; y < 9; ++y)
    {
        for (int x = 0; x < 9; ++x)
        {
            CHECK(canvas.at(x, y) == canvas.at(8 - x, y));
            CHECK(canvas.at(x, y) == canvas.at(x, 8 - y));
            CHECK(canvas.at(x, y) == canvas.at(y, x));
        }
    }
    CHECK(canvas.at(4, 0) == 1);
    CHECK(canvas.at(0, 4) == 1);
    CHECK(canvas.at(4, 4) == 2);
    CHECK(canvas.at(0, 0) == 0);
    CHECK(canvas.at(1, 4) == 2);

    // Border only: the centre stays
    TestCanvas ring(9, 9);
    gc_canvas::draw_ellipse(ring.canvas, 0, 0, 9, 9, pen(1), gc_canvas::Fill{});
    CHECK(ring.at(4, 4) == 0);
    CHECK(ring.at(4, 0) == 1);

    // Fill without a border covers the same pixels as border plus fill
    TestCanvas plain(9, 9);
    gc_canvas::draw_ellipse(plain.canvas, 0, 0, 9, 9, pen(gc_canvas::NO_COLOUR), solid(3));
    CHECK(plain.count(3) == canvas.count(1) + canvas.count(2));

    // Clipped at the canvas edge
    TestCanvas clipped(5, 5);
    gc_canvas::draw_ellipse(clipped.canvas, -5, -5, 10, 10, pen(1), solid(2));
    CHECK(clipped.at(0, 0) == 2);
    CHECK(clipped.at(4, 4) == 0);
}

void test_polygons()
{
    // Closed triangle: filled, border over the fill
    TestCanvas canvas(10, 10);
    const std::vector<gc_canvas::Point> triangle = { { 0, 0 }, { 9, 0 }, { 0, 9 }, { 0, 0 } };
    gc_canvas::draw_polygon(canvas.canvas, triangle, true, pen(1), solid(2));
    CHECK(canvas.at(0, 0) == 1);
    CHECK(canvas.at(9, 0) == 1);
    CHECK(canvas.at(0, 9) == 1);
    CHECK(canvas.at(2, 2) == 2);
    CHECK(canvas.at(8, 8) == 0);
    CHECK(canvas.at(5, 4) == 1);

    // Open: no fill even with a fill
    TestCanvas open(10, 10);
    const std::vector<gc_canvas::Point> path = { { 0, 0 }, { 9, 0 }, { 0, 9 } };
    gc_canvas::draw_polygon(open.canvas, path, false, pen(1), solid(2));
    CHECK(open.count(2) == 0);
    CHECK(open.at(0, 5) == 0);
    CHECK(open.at(9, 0) == 1);

    // Square: fill and no border covers exactly its pixels
    TestCanvas square(8, 8);
    const std::vector<gc_canvas::Point> corners = { { 1, 1 }, { 5, 1 }, { 5, 5 }, { 1, 5 }, { 1, 1 } };
    gc_canvas::draw_polygon(square.canvas, corners, true, pen(gc_canvas::NO_COLOUR), solid(3));
    CHECK(square.count(3) == 16);
    CHECK(square.at(1, 1) == 3);
    CHECK(square.at(4, 4) == 3);
    CHECK(square.at(5, 5) == 0);

    // Concave polygon (even-odd): the notch stays empty
    TestCanvas notch(10, 10);
    const std::vector<gc_canvas::Point> u_shape = { { 0, 0 }, { 3, 0 }, { 3, 6 }, { 6, 6 }, { 6, 0 }, { 9, 0 }, { 9, 9 }, { 0, 9 }, { 0, 0 } };
    gc_canvas::draw_polygon(notch.canvas, u_shape, true, pen(gc_canvas::NO_COLOUR), solid(4));
    CHECK(notch.at(1, 2) == 4);
    CHECK(notch.at(4, 2) == 0);
    CHECK(notch.at(7, 2) == 4);
    CHECK(notch.at(4, 7) == 4);

    // Partly outside the canvas
    TestCanvas outside(5, 5);
    const std::vector<gc_canvas::Point> big = { { -10, -10 }, { 20, -10 }, { 20, 20 }, { -10, 20 }, { -10, -10 } };
    gc_canvas::draw_polygon(outside.canvas, big, true, pen(1), solid(2));
    CHECK(outside.count(2) == 25);
}

void test_text_coverage()
{
    TestCanvas canvas(6, 3, 256, 9);
    const std::uint8_t coverage[] = {
        0, 255, 127, 128, //
        200, 0, 0, 10,
    };
    // Opaque: covered pixels foreground, the others background
    gc_canvas::draw_coverage(canvas.canvas, 1, 1, 4, 2, coverage, 1, 2);
    CHECK(canvas.row(0) == "999999");
    CHECK(canvas.row(1) == "921219");
    CHECK(canvas.row(2) == "912229");
    // Transparent: only covered pixels, clipped at the left edge
    TestCanvas transparent(4, 2, 256, 9);
    gc_canvas::draw_coverage(transparent.canvas, -1, 0, 4, 2, coverage, 1, gc_canvas::NO_COLOUR);
    CHECK(transparent.row(0) == "1919");
    CHECK(transparent.row(1) == "9999");
}

void test_zoom()
{
    CHECK(gc_canvas::magnification(1.0F) == 1.0);
    CHECK(gc_canvas::magnification(2.0F) == 2.0);
    CHECK(gc_canvas::magnification(0.25F) == 0.25);
    CHECK(gc_canvas::magnification(-2.0F) == 0.5);
    CHECK(gc_canvas::magnification(0.0F) == 1.0);

    // 3:1: each canvas pixel shows as three viewport pixels
    CHECK(gc_canvas::viewport_to_canvas(10, 0, 3.0) == 10);
    CHECK(gc_canvas::viewport_to_canvas(10, 2, 3.0) == 10);
    CHECK(gc_canvas::viewport_to_canvas(10, 3, 3.0) == 11);
    // 1:4: every fourth canvas pixel
    CHECK(gc_canvas::viewport_to_canvas(0, 1, 0.25) == 4);
    // 0.1 steps without rounding down by one
    CHECK(gc_canvas::viewport_to_canvas(0, 3, 0.1) == 30);
    // Negative viewport origin
    CHECK(gc_canvas::viewport_to_canvas(-5, 0, 1.0) == -5);
}

void test_copy_to_picture()
{
    TestCanvas canvas(4, 3);
    for (int y = 0; y < 3; ++y)
    {
        for (int x = 0; x < 4; ++x)
        {
            gc_canvas::set_pixel(canvas.canvas, x, y, y * 4 + x);
        }
    }

    // Smaller picture: clipped; transparency colour 5 is not copied
    std::vector<std::uint8_t> small(3 * 2, 0xEE);
    gc_canvas::copy_canvas_to_picture(canvas.canvas, small.data(), 3, 2, 256, 5);
    CHECK(small[0] == 0);
    CHECK(small[2] == 2);
    CHECK(small[3] == 4);
    CHECK(small[4] == 0xEE);
    CHECK(small[5] == 6);

    // Larger picture: extra pixels stay
    std::vector<std::uint8_t> large(6 * 4, 0xEE);
    gc_canvas::copy_canvas_to_picture(canvas.canvas, large.data(), 6, 4, 256, gc_canvas::NO_COLOUR);
    CHECK(large[3] == 3);
    CHECK(large[4] == 0xEE);
    CHECK(large[6 * 2 + 3] == 11);
    CHECK(large[6 * 3] == 0xEE);

    // Colours the picture cannot hold are not copied (4 bit picture, colours >= 16)
    TestCanvas wide(2, 1);
    gc_canvas::set_pixel(wide.canvas, 0, 0, 3);
    gc_canvas::set_pixel(wide.canvas, 1, 0, 200);
    std::vector<std::uint8_t> nibble(2, 1);
    gc_canvas::copy_canvas_to_picture(wide.canvas, nibble.data(), 2, 1, 16, gc_canvas::NO_COLOUR);
    CHECK(nibble[0] == 3);
    CHECK(nibble[1] == 1);

    // Viewport: panned by (1, 1), zoomed 2:1, pixels outside the canvas stay
    std::vector<std::uint8_t> view(4 * 4, 0xEE);
    gc_canvas::copy_viewport_to_picture(canvas.canvas, 1, 1, 4, 4, 2.0F, view.data(), 4, 4, 256, gc_canvas::NO_COLOUR);
    CHECK(view[0] == 5);
    CHECK(view[1] == 5);
    CHECK(view[2] == 6);
    CHECK(view[4 * 2 + 0] == 9);
    CHECK(view[4 * 3 + 3] == 10);

    TestCanvas tiny(2, 2);
    gc_canvas::fill_canvas(tiny.canvas, 7);
    std::vector<std::uint8_t> beyond(3 * 3, 0xEE);
    gc_canvas::copy_viewport_to_picture(tiny.canvas, 1, 1, 3, 3, 1.0F, beyond.data(), 3, 3, 256, gc_canvas::NO_COLOUR);
    CHECK(beyond[0] == 7);
    CHECK(beyond[1] == 0xEE);
    CHECK(beyond[3] == 0xEE);
    // Viewport smaller than the picture
    std::vector<std::uint8_t> part(3 * 3, 0xEE);
    gc_canvas::copy_viewport_to_picture(tiny.canvas, 0, 0, 1, 1, 1.0F, part.data(), 3, 3, 256, gc_canvas::NO_COLOUR);
    CHECK(part[0] == 7);
    CHECK(part[1] == 0xEE);
}
}

int main()
{
    test_fill_and_formats();
    test_clipping();
    test_lines();
    test_rectangles();
    test_ellipses();
    test_polygons();
    test_text_coverage();
    test_zoom();
    test_copy_to_picture();
    if (failures != 0)
    {
        std::printf("%d check(s) failed\n", failures);
        return EXIT_FAILURE;
    }
    std::printf("gc_canvas: all checks passed\n");
    return EXIT_SUCCESS;
}
