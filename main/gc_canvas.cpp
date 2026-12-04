#include "gc_canvas.hpp"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>

namespace gc_canvas
{
namespace
{
bool is_drawable(const Canvas &canvas, int colour)
{
    return (canvas.pixels != nullptr) && (colour >= 0) && (colour < canvas.colour_limit);
}

// Pixels a square brush covers before its centre: width / 2 before and
// (width - 1) / 2 after, like the panel's lines.
int brush_before(int width)
{
    return width / 2;
}

bool pen_draws(const Pen &pen)
{
    return (pen.colour != NO_COLOUR) && (pen.width > 0) && (pen.line_art != 0U);
}

bool art_bit(std::uint16_t line_art, int step, int width)
{
    const int bit = (step / std::max(1, width)) % 16;
    return (line_art & (0x8000U >> bit)) != 0U;
}

int fill_colour_at(const Canvas &canvas, const Fill &fill, int x, int y)
{
    if (fill.kind == Fill::Kind::Solid)
    {
        return fill.colour;
    }
    if ((fill.kind == Fill::Kind::Pattern) && (fill.pattern != nullptr) &&
        (fill.pattern_width > 0) && (fill.pattern_height > 0))
    {
        // The pattern starts at the canvas's upper left corner and repeats
        // across and down (ISO 11783-6 4.6.21, anchored to the drawing surface)
        const int pattern_x = ((x % fill.pattern_width) + fill.pattern_width) % fill.pattern_width;
        const int pattern_y = ((y % fill.pattern_height) + fill.pattern_height) % fill.pattern_height;
        return fill.pattern[static_cast<std::size_t>(pattern_y) * fill.pattern_width + pattern_x];
    }
    (void)canvas;
    return NO_COLOUR;
}

// Fills the pixels first..last (inclusive) of one row.
void fill_span(Canvas &canvas, int y, int first, int last, const Fill &fill)
{
    if ((fill.kind == Fill::Kind::None) || (y < 0) || (y >= canvas.height))
    {
        return;
    }
    first = std::max(first, 0);
    last = std::min(last, canvas.width - 1);
    if (fill.kind == Fill::Kind::Solid)
    {
        if (is_drawable(canvas, fill.colour) && (first <= last))
        {
            std::memset(canvas.pixels + static_cast<std::size_t>(y) * canvas.width + first,
                        fill.colour,
                        static_cast<std::size_t>(last - first + 1));
        }
        return;
    }
    for (int x = first; x <= last; ++x)
    {
        set_pixel(canvas, x, y, fill_colour_at(canvas, fill, x, y));
    }
}

void stamp(Canvas &canvas, int centre_x, int centre_y, int width, int colour)
{
    fill_rect(canvas, centre_x - brush_before(width), centre_y - brush_before(width), width, width, colour);
}
}

int colour_limit_of_format(std::uint8_t format)
{
    switch (format)
    {
        case 0:
            return 2;
        case 1:
            return 16;
        default:
            return 256;
    }
}

void fill_canvas(Canvas &canvas, int colour)
{
    if (canvas.pixels == nullptr)
    {
        return;
    }
    const int value = is_drawable(canvas, colour) ? colour : 0;
    std::memset(canvas.pixels, value, static_cast<std::size_t>(canvas.width) * canvas.height);
}

void set_pixel(Canvas &canvas, int x, int y, int colour)
{
    if ((x < 0) || (y < 0) || (x >= canvas.width) || (y >= canvas.height) || !is_drawable(canvas, colour))
    {
        return;
    }
    canvas.pixels[static_cast<std::size_t>(y) * canvas.width + x] = static_cast<std::uint8_t>(colour);
}

void fill_rect(Canvas &canvas, int x, int y, int width, int height, int colour)
{
    Fill fill;
    fill.kind = Fill::Kind::Solid;
    fill.colour = colour;
    fill_rect(canvas, x, y, width, height, fill);
}

void fill_rect(Canvas &canvas, int x, int y, int width, int height, const Fill &fill)
{
    if ((width <= 0) || (height <= 0))
    {
        return;
    }
    // 64 bit: a rectangle of 65535 x 65535 at the far end of the cursor range
    const long long right = static_cast<long long>(x) + width - 1;
    const long long bottom = static_cast<long long>(y) + height - 1;
    const int first_row = std::max(0, y);
    const int last_row = static_cast<int>(std::min<long long>(bottom, canvas.height - 1));
    const int first_column = std::max(0, x);
    const int last_column = static_cast<int>(std::min<long long>(right, canvas.width - 1));
    for (int row = first_row; row <= last_row; ++row)
    {
        fill_span(canvas, row, first_column, last_column, fill);
    }
}

void draw_line(Canvas &canvas, Point a, Point b, const Pen &pen, int *phase)
{
    if (!pen_draws(pen))
    {
        return;
    }
    const long long delta_x = std::llabs(static_cast<long long>(b.x) - a.x);
    const long long delta_y = -std::llabs(static_cast<long long>(b.y) - a.y);
    const int step_x = (a.x < b.x) ? 1 : -1;
    const int step_y = (a.y < b.y) ? 1 : -1;
    const int start_phase = (phase != nullptr) ? *phase : 0;
    long long error = delta_x + delta_y;
    int x = a.x;
    int y = a.y;
    // Steps along the longer axis. A solid line stamps the brush at every step;
    // with line art one square per pen width, where its bit is set, so a bit
    // paints exactly pen width pixels along the line.
    int step = 0;
    // Only the part that can reach the canvas is walked: far outside it the
    // brush cannot touch any pixel, so long lines stay cheap.
    const int margin = pen.width;
    while (true)
    {
        const bool near_canvas = (x >= -margin) && (y >= -margin) &&
                                 (x < canvas.width + margin) && (y < canvas.height + margin);
        const int along = start_phase + step;
        const bool solid = (pen.line_art == 0xFFFF);
        if (near_canvas &&
            (solid || (((along % pen.width) == 0) && art_bit(pen.line_art, along, pen.width))))
        {
            stamp(canvas, x, y, pen.width, pen.colour);
        }
        if ((x == b.x) && (y == b.y))
        {
            break;
        }
        const long long doubled_error = 2 * error;
        if (doubled_error >= delta_y)
        {
            error += delta_y;
            x += step_x;
        }
        if (doubled_error <= delta_x)
        {
            error += delta_x;
            y += step_y;
        }
        ++step;
    }
    if (phase != nullptr)
    {
        *phase = start_phase + step;
    }
}

void draw_rectangle(Canvas &canvas, int x, int y, int width, int height, const Pen &pen, const Fill &fill)
{
    if ((width <= 0) || (height <= 0))
    {
        return;
    }
    if (!pen_draws(pen))
    {
        fill_rect(canvas, x, y, width, height, fill);
        return;
    }
    const int edge = std::min({ pen.width, width, height });
    fill_rect(canvas, x + edge, y + edge, width - 2 * edge, height - 2 * edge, fill);
    if (pen.line_art == 0xFFFF)
    {
        fill_rect(canvas, x, y, width, edge, pen.colour);
        fill_rect(canvas, x, y + height - edge, width, edge, pen.colour);
        fill_rect(canvas, x, y, edge, height, pen.colour);
        fill_rect(canvas, x + width - edge, y, edge, height, pen.colour);
        return;
    }
    // Line art runs around the border clockwise from the upper left corner, one
    // bit per pen width, continuing from edge to edge.
    int step = 0;
    const auto square = [&](int left, int top) {
        if (art_bit(pen.line_art, step, edge))
        {
            const int right = std::min(left + edge, x + width);
            const int bottom = std::min(top + edge, y + height);
            fill_rect(canvas, left, top, right - left, bottom - top, pen.colour);
        }
        step += edge;
    };
    for (int left = x; left < x + width; left += edge)
    {
        square(left, y);
    }
    for (int top = y + edge; top < y + height; top += edge)
    {
        square(x + width - edge, top);
    }
    for (int left = x + width - 2 * edge; left > x - edge; left -= edge)
    {
        square(std::max(x, left), y + height - edge);
    }
    for (int top = y + height - 2 * edge; top > y; top -= edge)
    {
        square(x, std::max(y + edge, top));
    }
}

void draw_ellipse(Canvas &canvas, int x, int y, int width, int height, const Pen &pen, const Fill &fill)
{
    if ((width <= 0) || (height <= 0))
    {
        return;
    }
    const double radius_x = width / 2.0;
    const double radius_y = height / 2.0;
    const double centre_x = x + radius_x;
    const double centre_y = y + radius_y;
    const bool border = pen_draws(pen);
    const int thickness = border ? pen.width : 0;
    const double inner_x = radius_x - thickness;
    const double inner_y = radius_y - thickness;

    // Pixels whose centre lies inside an ellipse: first..last on one row, empty
    // when first > last.
    const auto span = [&](double rx, double ry, double row_centre, int &first, int &last) {
        first = 1;
        last = 0;
        if ((rx <= 0.0) || (ry <= 0.0))
        {
            return;
        }
        const double normalized = (row_centre - centre_y) / ry;
        if (std::fabs(normalized) > 1.0)
        {
            return;
        }
        const double half = rx * std::sqrt(1.0 - normalized * normalized);
        first = static_cast<int>(std::ceil(centre_x - half - 0.5));
        last = static_cast<int>(std::floor(centre_x + half - 0.5));
    };

    const int first_row = std::max(0, y);
    const int last_row = static_cast<int>(std::min<long long>(static_cast<long long>(y) + height - 1, canvas.height - 1));
    for (int row = first_row; row <= last_row; ++row)
    {
        const double row_centre = row + 0.5;
        int outer_first = 0;
        int outer_last = 0;
        span(radius_x, radius_y, row_centre, outer_first, outer_last);
        if (outer_first > outer_last)
        {
            continue;
        }
        if (!border)
        {
            fill_span(canvas, row, outer_first, outer_last, fill);
            continue;
        }
        int inner_first = 0;
        int inner_last = 0;
        span(inner_x, inner_y, row_centre, inner_first, inner_last);
        if (inner_first > inner_last)
        {
            fill_span(canvas, row, outer_first, outer_last, Fill{ Fill::Kind::Solid, pen.colour });
            continue;
        }
        fill_span(canvas, row, inner_first, inner_last, fill);
        fill_span(canvas, row, outer_first, inner_first - 1, Fill{ Fill::Kind::Solid, pen.colour });
        fill_span(canvas, row, inner_last + 1, outer_last, Fill{ Fill::Kind::Solid, pen.colour });
    }
}

void draw_polygon(Canvas &canvas, const std::vector<Point> &points, bool closed, const Pen &pen, const Fill &fill)
{
    if (points.empty())
    {
        return;
    }
    if (closed && (points.size() >= 3) && (fill.kind != Fill::Kind::None))
    {
        int top = points.front().y;
        int bottom = points.front().y;
        for (const auto &point : points)
        {
            top = std::min(top, point.y);
            bottom = std::max(bottom, point.y);
        }
        top = std::max(top, 0);
        bottom = std::min(bottom, canvas.height - 1);
        std::vector<double> crossings;
        for (int row = top; row <= bottom; ++row)
        {
            const double row_centre = row + 0.5;
            crossings.clear();
            for (std::size_t index = 0; index < points.size(); ++index)
            {
                const Point &first = points[index];
                const Point &second = points[(index + 1) % points.size()];
                const double y0 = first.y + 0.5;
                const double y1 = second.y + 0.5;
                if (((y0 <= row_centre) && (y1 > row_centre)) || ((y1 <= row_centre) && (y0 > row_centre)))
                {
                    const double x0 = first.x + 0.5;
                    const double x1 = second.x + 0.5;
                    crossings.push_back(x0 + (row_centre - y0) * (x1 - x0) / (y1 - y0));
                }
            }
            std::sort(crossings.begin(), crossings.end());
            for (std::size_t index = 0; index + 1 < crossings.size(); index += 2)
            {
                // Pixel centres from crossings[index] up to, not including,
                // crossings[index + 1], so shapes sharing an edge don't overlap
                const int first = static_cast<int>(std::ceil(crossings[index] - 0.5));
                const int last = static_cast<int>(std::ceil(crossings[index + 1] - 0.5)) - 1;
                if (first <= last)
                {
                    fill_span(canvas, row, first, last, fill);
                }
            }
        }
    }
    if (points.size() == 1)
    {
        draw_line(canvas, points.front(), points.front(), pen);
        return;
    }
    int phase = 0;
    for (std::size_t index = 0; index + 1 < points.size(); ++index)
    {
        draw_line(canvas, points[index], points[index + 1], pen, &phase);
    }
}

void draw_coverage(Canvas &canvas,
                   int x,
                   int y,
                   int width,
                   int height,
                   const std::uint8_t *coverage,
                   int foreground,
                   int background,
                   std::uint8_t threshold)
{
    if ((coverage == nullptr) || (width <= 0) || (height <= 0))
    {
        return;
    }
    for (int row = std::max(0, -y); row < height; ++row)
    {
        const int canvas_y = y + row;
        if (canvas_y >= canvas.height)
        {
            break;
        }
        for (int column = std::max(0, -x); column < width; ++column)
        {
            const int canvas_x = x + column;
            if (canvas_x >= canvas.width)
            {
                break;
            }
            const bool covered = coverage[static_cast<std::size_t>(row) * width + column] >= threshold;
            set_pixel(canvas, canvas_x, canvas_y, covered ? foreground : background);
        }
    }
}

double magnification(float zoom)
{
    if (!(std::fabs(zoom) > 0.0F))
    {
        return 1.0;
    }
    if (zoom < 0.0F)
    {
        return 1.0 / -static_cast<double>(zoom);
    }
    return static_cast<double>(zoom);
}

int viewport_to_canvas(int origin, int offset, double magnification)
{
    // A small epsilon keeps 0.1 steps from falling one pixel short
    return origin + static_cast<int>(std::floor(offset / magnification + 1e-9));
}

void copy_canvas_to_picture(const Canvas &canvas,
                            std::uint8_t *picture,
                            int picture_width,
                            int picture_height,
                            int picture_colour_limit,
                            int transparent_colour)
{
    if ((canvas.pixels == nullptr) || (picture == nullptr))
    {
        return;
    }
    const int width = std::min(canvas.width, picture_width);
    const int height = std::min(canvas.height, picture_height);
    for (int row = 0; row < height; ++row)
    {
        for (int column = 0; column < width; ++column)
        {
            const int colour = canvas.pixels[static_cast<std::size_t>(row) * canvas.width + column];
            if ((colour != transparent_colour) && (colour < picture_colour_limit))
            {
                picture[static_cast<std::size_t>(row) * picture_width + column] = static_cast<std::uint8_t>(colour);
            }
        }
    }
}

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
                              int transparent_colour)
{
    if ((canvas.pixels == nullptr) || (picture == nullptr))
    {
        return;
    }
    const double scale = magnification(zoom);
    const int width = std::min(viewport_width, picture_width);
    const int height = std::min(viewport_height, picture_height);
    for (int row = 0; row < height; ++row)
    {
        const int canvas_y = viewport_to_canvas(viewport_y, row, scale);
        if ((canvas_y < 0) || (canvas_y >= canvas.height))
        {
            continue;
        }
        for (int column = 0; column < width; ++column)
        {
            const int canvas_x = viewport_to_canvas(viewport_x, column, scale);
            if ((canvas_x < 0) || (canvas_x >= canvas.width))
            {
                continue;
            }
            const int colour = canvas.pixels[static_cast<std::size_t>(canvas_y) * canvas.width + canvas_x];
            if ((colour != transparent_colour) && (colour < picture_colour_limit))
            {
                picture[static_cast<std::size_t>(row) * picture_width + column] = static_cast<std::uint8_t>(colour);
            }
        }
    }
}
}
