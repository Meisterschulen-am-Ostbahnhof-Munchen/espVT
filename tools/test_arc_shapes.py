"""Test the arc geometry of vt_scene_renderer.cpp without display hardware.

Sliced from the real source: `struct ArcRange` up to `// Graphics Context
object` (angle helpers and draw_ellipse()), `void draw_radial_line(` up to
`void record_rect(` (draw_meter() and draw_arched_bar_graph()), and
`void draw_outline(` up to `template <typename String>`. Checks
(ISO 11783-6 B.10.3, B.11.2, B.11.4; AEF IVA 34771, 34738, 37490):
- angles start at 3 o'clock and run anticlockwise, raw value x 2; the arc runs
  from start to end in the deflection direction, start == end is closed;
  with clockwise deflection the arc stays in place and the value runs
  clockwise from the end angle (AEF IVA 43220, 37540, 37585);
- the meter border is a square frame around its area (AEF IVA 34755);
- meter ticks at both ends and evenly between, needle at the value;
- the arched bar graph border outlines the band with its end lines and is a
  closed ring for start == end; it never draws a W x H rectangle;
- ellipse sections and segments.

Run with Python 3 and a host C++ compiler.
"""
from pathlib import Path
import os
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
source = (root / "main/vt_scene_renderer.cpp").read_text()


def between(start, end):
    first = source.index(start)
    return source[first:source.index(end, first)]


shapes = between("struct ArcRange\n{", "// Graphics Context object")
gauges = between("void draw_radial_line(", "void record_rect(std::uint16_t object_id")
outline = between("void draw_outline(", "template <typename String>")

prefix = r"""
#include <algorithm>
#include <cassert>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <vector>

namespace lcd_panel
{
constexpr int SIZE = 400;
std::vector<std::uint16_t> pixels(SIZE * SIZE, 0);
void fill_rect(int x, int y, int width, int height, std::uint16_t colour)
{
    for (int row = std::max(0, y); row < std::min(SIZE, y + height); ++row)
        for (int column = std::max(0, x); column < std::min(SIZE, x + width); ++column)
            pixels[static_cast<std::size_t>(row * SIZE + column)] = colour;
}
void draw_line(int x0, int y0, int x1, int y1, std::uint16_t colour, int thickness)
{
    const int steps = std::max({ std::abs(x1 - x0), std::abs(y1 - y0), 1 });
    for (int step = 0; step <= steps; ++step)
    {
        const int x = x0 + (x1 - x0) * step / steps;
        const int y = y0 + (y1 - y0) * step / steps;
        fill_rect(x - (thickness - 1) / 2, y - (thickness - 1) / 2, thickness, thickness, colour);
    }
}
}
struct RenderContext {};
bool frame_should_stop() { return false; }
namespace isobus
{
struct OutputEllipse
{
    enum class EllipseType { Closed, OpenDefinedByStartEndAngles, ClosedEllipseSegment, ClosedEllipseSection };
    EllipseType kind = EllipseType::Closed;
    std::uint16_t width = 0, height = 0;
    std::uint8_t start_angle = 0, end_angle = 0;
    std::uint16_t get_width() const { return width; }
    std::uint16_t get_height() const { return height; }
    std::uint8_t get_background_color() const { return 0; }
    std::uint16_t get_line_attributes() const { return 1; }
    std::uint16_t get_fill_attributes() const { return 2; }
    EllipseType get_ellipse_type() const { return kind; }
    std::uint8_t get_start_angle() const { return start_angle; }
    std::uint8_t get_end_angle() const { return end_angle; }
};
struct OutputMeter
{
    enum class Options { DrawArc, DrawBorder, DrawTicks, DeflectionDirection };
    std::uint16_t width = 0;
    std::uint8_t start_angle = 0, end_angle = 0, ticks = 0, options = 0;
    std::uint16_t value = 0, min_value = 0, max_value = 100;
    std::uint16_t get_width() const { return width; }
    std::uint8_t get_start_angle() const { return start_angle; }
    std::uint8_t get_end_angle() const { return end_angle; }
    std::uint8_t get_number_of_ticks() const { return ticks; }
    bool get_option(Options option) const { return (options >> static_cast<int>(option)) & 1U; }
    std::uint16_t get_variable_reference() const { return 0xFFFF; }
    std::uint16_t get_value() const { return value; }
    std::uint16_t get_min_value() const { return min_value; }
    std::uint16_t get_max_value() const { return max_value; }
    std::uint8_t get_arc_and_tick_colour() const { return 1; }
    std::uint8_t get_border_colour() const { return 2; }
    std::uint8_t get_needle_colour() const { return 3; }
};
struct OutputArchedBarGraph
{
    enum class Options { DrawBorder, DrawTargetLine, Undefined, BarGraphType, Deflection };
    std::uint16_t width = 0, height = 0, bar_width = 10;
    std::uint8_t start_angle = 0, end_angle = 0, options = 0;
    std::uint16_t value = 0, min_value = 0, max_value = 100, target = 0;
    std::uint16_t get_width() const { return width; }
    std::uint16_t get_height() const { return height; }
    std::uint16_t get_bar_graph_width() const { return bar_width; }
    std::uint8_t get_start_angle() const { return start_angle; }
    std::uint8_t get_end_angle() const { return end_angle; }
    bool get_option(Options option) const { return (options >> static_cast<int>(option)) & 1U; }
    std::uint16_t get_variable_reference() const { return 0xFFFF; }
    std::uint16_t get_value() const { return value; }
    std::uint16_t get_min_value() const { return min_value; }
    std::uint16_t get_max_value() const { return max_value; }
    std::uint16_t get_target_value_reference() const { return 0xFFFF; }
    std::uint16_t get_target_value() const { return target; }
    std::uint8_t get_colour() const { return 4; }
    std::uint8_t get_target_line_colour() const { return 5; }
};
}
constexpr std::uint16_t EDGE = 0x1111, BODY = 0x2222;
std::uint16_t colour(RenderContext &, std::uint8_t index) { return static_cast<std::uint16_t>(0x100 + index); }
std::uint16_t contrasting_text_colour(std::uint16_t) { return EDGE; }
std::uint16_t line_colour(RenderContext &, std::uint16_t, std::uint16_t) { return EDGE; }
int line_width(RenderContext &, std::uint16_t) { return 2; }
struct PatternStub {};
std::shared_ptr<PatternStub> fill_pattern(RenderContext &, std::uint16_t) { return nullptr; }
std::int32_t pattern_pixel(RenderContext &, PatternStub &, int, int) { return -1; }
std::uint16_t line_art_pattern(RenderContext &, std::uint16_t) { return 0xFFFF; }
bool fill_colour(RenderContext &, std::uint16_t, std::uint16_t, std::uint16_t, std::uint16_t &body)
{
    body = BODY;
    return true;
}
std::uint16_t referenced_u16_value(RenderContext &, std::uint16_t, std::uint16_t fallback) { return fallback; }
double normalized_value(std::uint16_t value, std::uint16_t minimum, std::uint16_t maximum)
{
    return maximum <= minimum ? 0.0 : std::clamp((static_cast<double>(value) - minimum) / (maximum - minimum), 0.0, 1.0);
}
"""

test = r"""
void clear() { std::fill(lcd_panel::pixels.begin(), lcd_panel::pixels.end(), 0); }
std::uint16_t at(int x, int y) { return lcd_panel::pixels[static_cast<std::size_t>(y * lcd_panel::SIZE + x)]; }
// Pixel at a distance from the centre (cx, cy) in a direction, anticlockwise from 3 o'clock
std::uint16_t at_polar(double cx, double cy, double radius, double degrees)
{
    const double radians = degrees * 3.14159265358979323846 / 180.0;
    return at(static_cast<int>(std::floor(cx + radius * std::cos(radians))), static_cast<int>(std::floor(cy - radius * std::sin(radians))));
}
bool near_polar(double cx, double cy, double radius, double degrees, std::uint16_t colour_value)
{
    const double radians = degrees * 3.14159265358979323846 / 180.0;
    const int x = static_cast<int>(std::floor(cx + radius * std::cos(radians)));
    const int y = static_cast<int>(std::floor(cy - radius * std::sin(radians)));
    for (int dy = -1; dy <= 1; ++dy)
        for (int dx = -1; dx <= 1; ++dx)
            if (at(x + dx, y + dy) == colour_value)
                return true;
    return false;
}
int count(std::uint16_t colour_value)
{
    return static_cast<int>(std::count(lcd_panel::pixels.begin(), lcd_panel::pixels.end(), colour_value));
}

int main()
{
    RenderContext context;
    const std::uint16_t ARC = 0x101, BORDER = 0x102, NEEDLE = 0x103, GRAPH = 0x104;

    // Ranges: anticlockwise 90..360 is 270 degrees, clockwise 225 -> 315 over the top is 270, start == end is closed
    auto range = arc_range(45, 180, false);
    assert((range.start == 90.0) && (range.sweep == 270.0) && !range.full);
    assert(in_arc(range, 180.0) && in_arc(range, 270.0) && in_arc(range, 359.0) && !in_arc(range, 45.0));
    range = arc_range(112, 157, true);
    assert((range.sweep == 270.0) && in_arc(range, 90.0) && !in_arc(range, 270.0));
    range = arc_range(30, 30, false);
    assert(range.full && (range.sweep == 360.0));

    // AEF 34771: meter arc from 90 to 360 degrees, anticlockwise
    auto meter = std::make_shared<isobus::OutputMeter>();
    meter->width = 200;
    meter->start_angle = 45;
    meter->end_angle = 180;
    meter->options = 0x01; // arc
    clear();
    draw_meter(context, meter, 100, 100);
    for (double degrees : { 95.0, 135.0, 180.0, 225.0, 270.0, 315.0, 355.0 })
    {
        assert(at_polar(200, 200, 99.0, degrees) == ARC);
    }
    for (double degrees : { 10.0, 45.0, 80.0 })
    {
        assert(at_polar(200, 200, 99.0, degrees) != ARC);
    }
    // Needle at the minimum points to the start (90 degrees, up)
    assert(at(200, 150) == NEEDLE);
    assert(at(200, 250) != NEEDLE);

    // AEF 34738: start 180, end 90 degrees, anticlockwise; a third of the 270 degrees points straight down
    meter->start_angle = 90;
    meter->end_angle = 45;
    meter->value = 50;
    meter->max_value = 150;
    meter->options = 0x00;
    clear();
    draw_meter(context, meter, 100, 100);
    assert((at(200, 250) == NEEDLE) && (at(200, 150) != NEEDLE) && (at(250, 200) != NEEDLE) && (at(150, 200) != NEEDLE));

    // Clockwise keeps the arc in place and runs from the end angle: raw 112
    // and 157 (224 and 314 degrees) run clockwise from 314 to 224 under the
    // bottom; ticks at both ends and in the middle; the border is the square
    // frame (AEF IVA 34755)
    meter->start_angle = 112;
    meter->end_angle = 157;
    meter->value = 25; // needle at 291.5 degrees, clear of the ticks
    meter->max_value = 100;
    meter->ticks = 3;
    meter->options = 0x0F;
    clear();
    draw_meter(context, meter, 100, 100);
    assert((at_polar(200, 200, 98.0, 270.0) == ARC) && (at_polar(200, 200, 98.0, 90.0) != ARC));
    // A 1 px tick on a diagonal may pass a pixel beside the exact point.
    assert(near_polar(200, 200, 90.0, 269.0, ARC) && near_polar(200, 200, 85.0, 314.0, ARC) && near_polar(200, 200, 85.0, 224.0, ARC));
    assert((at_polar(200, 200, 90.0, 0.0) == 0) && (at_polar(200, 200, 90.0, 180.0) == 0));
    assert(near_polar(200, 200, 60.0, 291.5, NEEDLE));
    // AEF IVA 43220: start 0, end 180 degrees, clockwise, value at the minimum points to 9 o'clock
    meter->start_angle = 0;
    meter->end_angle = 90;
    meter->value = 0;
    meter->options = 0x08;
    clear();
    draw_meter(context, meter, 100, 100);
    assert((at(150, 200) == NEEDLE) && (at(250, 200) != NEEDLE));
    meter->value = 100;
    clear();
    draw_meter(context, meter, 100, 100);
    assert((at(250, 200) == NEEDLE) && (at(150, 200) != NEEDLE));
    meter->value = 25;
    meter->start_angle = 112;
    meter->end_angle = 157;
    meter->options = 0x0F;
    clear();
    draw_meter(context, meter, 100, 100);
    for (int i = 100; i < 300; i += 7)
    {
        assert((at(i, 100) == BORDER) && (at(i, 299) == BORDER) && (at(100, i) == BORDER) && (at(299, i) == BORDER));
    }
    // Nothing outside the W x W square
    for (int i = 0; i < lcd_panel::SIZE; ++i)
    {
        assert((at(i, 99) == 0) && (at(i, 300) == 0) && (at(99, i) == 0) && (at(300, i) == 0));
    }

    // Arched bar graph 200 x 100, upper half (0 -> 180 anticlockwise), border only: the band outline with its end lines
    auto bar = std::make_shared<isobus::OutputArchedBarGraph>();
    bar->width = 200;
    bar->height = 100;
    bar->bar_width = 20;
    bar->start_angle = 0;
    bar->end_angle = 90;
    bar->options = 0x09; // border, not filled
    clear();
    draw_arched_bar_graph(context, bar, 100, 100);
    assert(at(200, 100) == GRAPH);   // outer arc at the top
    assert(at(200, 119) == GRAPH);   // inner arc at the top (100 - 20 below)
    assert(at(200, 110) == 0);       // inside the band, not filled
    assert(at(110, 149) == GRAPH);   // end line at 180 degrees, across the band
    assert(at(290, 149) == GRAPH);   // end line at 0 degrees
    assert((at(200, 151) == 0) && (at(200, 199) == 0)); // nothing below the start to end range
    assert((at(100, 100) == 0) && (at(299, 100) == 0)); // no rectangle corners
    // Value line at the minimum lies on the start line
    // Closed ring for start == end: no opening anywhere on the outline
    bar->start_angle = 0;
    bar->end_angle = 0;
    bar->width = 200;
    bar->height = 200;
    clear();
    draw_arched_bar_graph(context, bar, 100, 100);
    for (double degrees = 0.5; degrees < 360.0; degrees += 3.0)
    {
        assert(near_polar(200, 200, 99.3, degrees, GRAPH));
        assert(near_polar(200, 200, 80.5, degrees, GRAPH) && (at_polar(200, 200, 90.0, degrees) == 0));
    }
    // Clockwise runs from the end angle (AEF IVA 37540): 0 -> 180 runs from
    // 9 o'clock over the top to 3 o'clock; filled to half is the upper left quarter
    bar->start_angle = 0;
    bar->end_angle = 90;
    bar->options = 0x10; // clockwise, filled, no border
    bar->value = 50;
    clear();
    draw_arched_bar_graph(context, bar, 100, 100);
    assert(at_polar(200, 200, 90.0, 135.0) == GRAPH);
    assert(at_polar(200, 200, 90.0, 45.0) == 0);
    assert(at_polar(200, 200, 90.0, 315.0) == 0);
    assert(at_polar(200, 200, 90.0, 225.0) == 0);
    // AEF IVA 37585: 60 -> 220 degrees clockwise stays over the left side;
    // 75 % fills from 220 clockwise to 100 degrees
    bar->start_angle = 30;
    bar->end_angle = 110;
    bar->value = 75;
    clear();
    draw_arched_bar_graph(context, bar, 100, 100);
    assert((at_polar(200, 200, 90.0, 210.0) == GRAPH) && (at_polar(200, 200, 90.0, 180.0) == GRAPH) &&
           (at_polar(200, 200, 90.0, 110.0) == GRAPH));
    assert((at_polar(200, 200, 90.0, 80.0) == 0) && (at_polar(200, 200, 90.0, 320.0) == 0) &&
           (at_polar(200, 200, 90.0, 0.0) == 0));

    // Ellipse section 0 -> 90 degrees (upper right quarter) and segment 0 -> 180 (upper half)
    auto ellipse = std::make_shared<isobus::OutputEllipse>();
    ellipse->width = 200;
    ellipse->height = 200;
    ellipse->kind = isobus::OutputEllipse::EllipseType::ClosedEllipseSection;
    ellipse->start_angle = 0;
    ellipse->end_angle = 45;
    clear();
    draw_ellipse(context, ellipse, 100, 100);
    assert((at_polar(200, 200, 50.0, 45.0) == BODY) && (at_polar(200, 200, 50.0, 135.0) == 0) && (at_polar(200, 200, 50.0, 300.0) == 0));
    assert((at_polar(200, 200, 99.0, 45.0) == EDGE) && (at(250, 199) == EDGE) && (at(200, 150) == EDGE));
    ellipse->kind = isobus::OutputEllipse::EllipseType::ClosedEllipseSegment;
    ellipse->end_angle = 90;
    clear();
    draw_ellipse(context, ellipse, 100, 100);
    assert((at(200, 150) == BODY) && (at(200, 250) == 0) && (at(150, 199) == EDGE));
    ellipse->kind = isobus::OutputEllipse::EllipseType::OpenDefinedByStartEndAngles;
    clear();
    draw_ellipse(context, ellipse, 100, 100);
    assert((at(200, 150) == 0) && (at(200, 100) == EDGE) && (at(200, 299) == 0) && (count(BODY) == 0));
    ellipse->kind = isobus::OutputEllipse::EllipseType::Closed;
    clear();
    draw_ellipse(context, ellipse, 100, 100);
    assert((at(200, 200) == BODY) && (at(200, 100) == EDGE) && (at(200, 299) == EDGE) && (at(100, 200) == EDGE) && (at(299, 200) == EDGE));

    std::puts("PASS: meter and arched bar graph angles, ticks, needle, band border; ellipse section, segment, open arc");
    return 0;
}
"""

with tempfile.TemporaryDirectory(prefix="isovt-arc-test-") as directory:
    binary = os.path.join(directory, "test")
    subprocess.run(["c++", "-std=c++17", "-Wall", "-Wextra", "-x", "c++", "-", "-o", binary],
                   input=prefix + outline + shapes + gauges + test, text=True, check=True)
    subprocess.run([binary], check=True)
