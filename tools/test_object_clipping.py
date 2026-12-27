"""Test object clipping (ISO 11783-6 4.6.15) from the real renderer source.

Slices from main/vt_scene_renderer.cpp, by string anchors:
- clips_to_own_area() and ObjectClip ("// ISO 11783-6 4.6.15: the VT clips"
  up to "// Button Face (ISO 11783-6 B.7");
- render_object() (its definition up to the definition of render_children());
- draw_polygon() and draw_ellipse() (up to "// Graphics Context object").

They run against a stub panel that keeps a pixel grid and honours the clip, and
check that:
- a polygon whose points lie beyond its width x height (AEF 30981) and an
  ellipse with a thick edge (AEF 30978) leave every pixel outside the object
  in the background colour; the ellipse fits by itself, its edge grown inwards;
- an object with width or height 0 draws nothing, not even a focus frame, and
  its children (a list item) neither;
- a list item is clipped to the list, and clipping nests inside the parent's
  clip; the focus frame of a normal object is still drawn, inside the object's
  clip, so even a frame reaching outside leaves nothing there (AEF 88843).

Run with Python 3 and a host C++ compiler.
"""
from pathlib import Path
import os
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
source = (root / "main/vt_scene_renderer.cpp").read_text()


def between(start, end, after=0):
    first = source.index(start, after)
    return source[first:source.index(end, first)]


clip_helpers = between("// ISO 11783-6 4.6.15: the VT clips", "// Button Face (ISO 11783-6 B.7")
render_object_signature = ("void render_object(RenderContext &context,\n"
                           "                   const std::shared_ptr<isobus::VTObject> &object,\n"
                           "                   int x,\n"
                           "                   int y,\n"
                           "                   int depth)\n{")
render_object = between(render_object_signature, "void render_children(RenderContext &context,",
                        source.index("void render_object_content("))
shapes = between("void draw_polygon(", "// Graphics Context object")
context_struct = between("struct RenderContext\n{", "};") + "};\n"

prefix = r"""
#include <algorithm>
#include <cassert>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <map>
#include <memory>
#include <vector>

namespace lcd_panel
{
struct Rect
{
    int x = 0;
    int y = 0;
    int width = 0;
    int height = 0;
};
constexpr int SIZE = 600;
std::vector<std::uint16_t> pixels(SIZE * SIZE, 0);
Rect clip{ 0, 0, SIZE, SIZE };
void plot(int x, int y, std::uint16_t colour)
{
    if ((x >= clip.x) && (x < clip.x + clip.width) && (y >= clip.y) && (y < clip.y + clip.height) &&
        (x >= 0) && (y >= 0) && (x < SIZE) && (y < SIZE))
    {
        pixels[static_cast<std::size_t>(y * SIZE + x)] = colour;
    }
}
void fill_rect(int x, int y, int width, int height, std::uint16_t colour)
{
    for (int row = y; row < y + height; ++row)
        for (int column = x; column < x + width; ++column)
            plot(column, row, colour);
}
void draw_line(int x0, int y0, int x1, int y1, std::uint16_t colour, int thickness = 1)
{
    const int steps = std::max(std::abs(x1 - x0), std::abs(y1 - y0));
    for (int step = 0; step <= steps; ++step)
    {
        const int x = steps ? x0 + (x1 - x0) * step / steps : x0;
        const int y = steps ? y0 + (y1 - y0) * step / steps : y0;
        fill_rect(x - thickness / 2, y - thickness / 2, thickness, thickness, colour);
    }
}
Rect get_clip_rect() { return clip; }
void restore_clip_rect(const Rect &rect) { clip = rect; }
void intersect_clip_rect(int x, int y, int width, int height)
{
    const int left = std::max(clip.x, x);
    const int top = std::max(clip.y, y);
    const int right = std::min(clip.x + clip.width, x + width);
    const int bottom = std::min(clip.y + clip.height, y + height);
    clip = Rect{ left, top, std::max(0, right - left), std::max(0, bottom - top) };
}
}

namespace isobus
{
enum class VirtualTerminalObjectType
{
    Container, Button, InputBoolean, InputString, InputNumber, InputList, OutputString, OutputNumber,
    OutputList, OutputLine, OutputRectangle, OutputEllipse, OutputPolygon, OutputMeter,
    OutputLinearBarGraph, OutputArchedBarGraph, PictureGraphic, ScaledGraphic, Animation, GraphicsContext, ObjectPointer
};
struct VTObject
{
    VirtualTerminalObjectType type = VirtualTerminalObjectType::OutputRectangle;
    std::uint16_t id = 1;
    std::uint16_t width = 0;
    std::uint16_t height = 0;
    std::uint16_t child = 0xFFFF; // list item or pointer target
    virtual ~VTObject() = default;
    VirtualTerminalObjectType get_object_type() const { return type; }
    std::uint16_t get_width() const { return width; }
    std::uint16_t get_height() const { return height; }
    std::uint16_t get_id() const { return id; }
    std::uint8_t get_background_color() const { return 0; }
};
struct OutputPolygon : VTObject
{
    enum class PolygonType { Convex, NonConvex, Complex, Open };
    struct Point { std::int16_t xValue; std::int16_t yValue; };
    std::vector<Point> points;
    PolygonType kind = PolygonType::Complex;
    std::uint8_t get_number_of_points() const { return static_cast<std::uint8_t>(points.size()); }
    Point get_point(std::uint8_t index) const { return points[index]; }
    PolygonType get_type() const { return kind; }
    std::uint16_t get_line_attributes() const { return 1; }
    std::uint16_t get_fill_attributes() const { return 2; }
};
struct OutputEllipse : VTObject
{
    enum class EllipseType { Closed, OpenDefinedByStartEndAngles, ClosedEllipseSegment, ClosedEllipseSection };
    EllipseType kind = EllipseType::Closed;
    std::uint8_t start_angle = 0;
    std::uint8_t end_angle = 0;
    std::uint16_t get_line_attributes() const { return 1; }
    std::uint16_t get_fill_attributes() const { return 2; }
    EllipseType get_ellipse_type() const { return kind; }
    std::uint8_t get_start_angle() const { return start_angle; }
    std::uint8_t get_end_angle() const { return end_angle; }
};
struct VirtualTerminalServerManagedWorkingSet {};
}
using ObjectTree = std::map<std::uint16_t, std::shared_ptr<isobus::VTObject>>;
namespace vt_scene_renderer { struct HitTarget {}; }
struct ScreenRect { int x, y, width, height; vt_scene_renderer::HitTarget target; };

constexpr std::uint16_t LINE = 0x1111;
constexpr std::uint16_t FILL = 0x2222;
constexpr std::uint16_t FOCUS = 0x3333;
int edge_width = 1;
std::uint16_t colour(...) { return 0x4444; }
std::uint16_t contrasting_text_colour(std::uint16_t) { return LINE; }
std::uint16_t fixed_colour(std::uint16_t value) { return value; }
std::uint16_t line_colour(...) { return LINE; }
int line_width(...) { return edge_width; }
struct PatternStub {};
std::shared_ptr<PatternStub> fill_pattern(...) { return nullptr; }
std::int32_t pattern_pixel(...) { return -1; }
void fill_pattern_span(...) {}
void draw_line_art(...) {}
std::uint16_t line_art_pattern(...) { return 0xFFFF; }
bool fill_colour(const auto &, std::uint16_t, std::uint16_t, std::uint16_t, std::uint16_t &body)
{
    body = FILL;
    return true;
}
"""

middle = r"""
struct RenderContext;
void record_object_rect(RenderContext &, const std::shared_ptr<isobus::VTObject> &, int, int) {}
int focus_frames = 0;
// Only opaque colours here; tools/test_alpha_render.py tests the blending
bool static_drawing = false;
bool has_alpha_colours(RenderContext &) { return false; }
bool draws_palette_colours(isobus::VirtualTerminalObjectType) { return true; }
bool has_foreground(isobus::VirtualTerminalObjectType) { return false; }
enum class PaintPart { All, Background, Foreground };
PaintPart paint_part = PaintPart::All;
void draw_blended(RenderContext &, const std::shared_ptr<isobus::VTObject> &, int, int, int, const lcd_panel::Rect &) {}
// A frame that tries to reach 4 px outside the object; the clip must cut it
void draw_focus_frame_if_focused(RenderContext &, const std::shared_ptr<isobus::VTObject> &object, int x, int y)
{
    if (object->id != 99)
    {
        return;
    }
    ++focus_frames;
    lcd_panel::fill_rect(x - 4, y - 4, object->width + 8, 2, FOCUS);
}
struct ObjectTiming { explicit ObjectTiming(const std::shared_ptr<isobus::VTObject> &) {} };
void sync_picture_height(const std::shared_ptr<isobus::VTObject> &) {}
void render_object(RenderContext &context, const std::shared_ptr<isobus::VTObject> &object, int x, int y, int depth);
void render_object_content(RenderContext &context, const std::shared_ptr<isobus::VTObject> &object, int x, int y, int depth)
{
    using Type = isobus::VirtualTerminalObjectType;
    switch (object->type)
    {
        case Type::OutputPolygon:
            draw_polygon(context, std::static_pointer_cast<isobus::OutputPolygon>(object), x, y);
            break;
        case Type::OutputEllipse:
            draw_ellipse(context, std::static_pointer_cast<isobus::OutputEllipse>(object), x, y);
            break;
        case Type::OutputRectangle:
            lcd_panel::fill_rect(x, y, object->width, object->height, FILL);
            break;
        case Type::InputList:
        case Type::OutputList:
        case Type::ObjectPointer:
        {
            const auto found = context.object_tree.find(object->child);
            if (found != context.object_tree.end())
            {
                render_object(context, found->second, x, y, depth + 1);
            }
            break;
        }
        default:
            break;
    }
}
"""

test = r"""
void clear()
{
    std::fill(lcd_panel::pixels.begin(), lcd_panel::pixels.end(), 0);
    lcd_panel::clip = lcd_panel::Rect{ 0, 0, lcd_panel::SIZE, lcd_panel::SIZE };
}

// Pixels drawn outside [x, x + width) x [y, y + height), and inside it
void count(int x, int y, int width, int height, int &outside, int &inside)
{
    outside = 0;
    inside = 0;
    for (int row = 0; row < lcd_panel::SIZE; ++row)
        for (int column = 0; column < lcd_panel::SIZE; ++column)
        {
            if (lcd_panel::pixels[static_cast<std::size_t>(row * lcd_panel::SIZE + column)] == 0)
                continue;
            const bool in = (column >= x) && (column < x + width) && (row >= y) && (row < y + height);
            ++(in ? inside : outside);
        }
}

int main()
{
    ObjectTree tree;
    std::vector<ScreenRect> targets;
    std::shared_ptr<isobus::VirtualTerminalServerManagedWorkingSet> working_set;
    RenderContext context{ working_set, tree, 0, targets };
    int outside = 0;
    int inside = 0;

    // AEF 30981 1a: a 183 x 183 polygon whose points reach x = 316, y = 340
    auto polygon = std::make_shared<isobus::OutputPolygon>();
    polygon->type = isobus::VirtualTerminalObjectType::OutputPolygon;
    polygon->width = 183;
    polygon->height = 183;
    polygon->points = { { 0, 0 }, { 306, 60 }, { 120, 330 } };
    edge_width = 3;
    clear();
    render_object(context, polygon, 10, 10, 0);
    count(10, 10, 183, 183, outside, inside);
    assert((outside == 0) && (inside > 1000));

    // Polygon width 0 / height 0: nothing at all
    for (int axis = 0; axis < 2; ++axis)
    {
        polygon->width = axis == 0 ? 0 : 183;
        polygon->height = axis == 0 ? 183 : 0;
        clear();
        render_object(context, polygon, 10, 10, 0);
        count(0, 0, 0, 0, outside, inside);
        assert(outside == 0);
    }

    // AEF 30978: a thick edge stays inside the ellipse's rectangle
    auto ellipse = std::make_shared<isobus::OutputEllipse>();
    ellipse->type = isobus::VirtualTerminalObjectType::OutputEllipse;
    ellipse->width = 100;
    ellipse->height = 60;
    edge_width = 8;
    clear();
    render_object(context, ellipse, 50, 70, 0);
    count(50, 70, 100, 60, outside, inside);
    assert((outside == 0) && (inside > 3000));

    // ... and it lies inside without the clip, touching all four sides
    // (B.10.1: thick lines grow inwards instead of being clipped)
    for (int pen : { 1, 2, 7, 8, 20 })
    {
        edge_width = pen;
        clear();
        draw_ellipse(context, ellipse, 50, 70);
        count(50, 70, 100, 60, outside, inside);
        assert(outside == 0);
        const auto at = [](int column, int row) { return lcd_panel::pixels[static_cast<std::size_t>(row * lcd_panel::SIZE + column)]; };
        assert((at(50, 100) != 0) && (at(149, 100) != 0) && (at(100, 70) != 0) && (at(100, 129) != 0));
    }
    edge_width = 8;

    // Nested: the ellipse inside a narrower parent clip stays inside both
    clear();
    lcd_panel::intersect_clip_rect(0, 0, 120, 600);
    render_object(context, ellipse, 50, 70, 0);
    count(50, 70, 70, 60, outside, inside);
    assert((outside == 0) && (inside > 1000));
    assert((lcd_panel::clip.width == 120) && (lcd_panel::clip.height == 600));

    // AEF 45079/45081: a list item larger than the list is clipped to the list,
    // and a list with width or height 0 shows nothing, not its item, not its
    // focus frame
    auto item = std::make_shared<isobus::VTObject>();
    item->id = 5;
    item->width = 300;
    item->height = 300;
    tree[5] = item;
    auto list = std::make_shared<isobus::VTObject>();
    list->type = isobus::VirtualTerminalObjectType::InputList;
    list->id = 99;
    list->child = 5;
    list->width = 80;
    list->height = 40;
    clear();
    render_object(context, list, 100, 100, 0);
    count(100, 100, 80, 40, outside, inside);
    // The focus frame is drawn inside the list's clip: nothing outside
    assert((inside == 80 * 40) && (outside == 0) && (focus_frames == 1));
    for (int axis = 0; axis < 2; ++axis)
    {
        list->width = axis == 0 ? 0 : 80;
        list->height = axis == 0 ? 40 : 0;
        clear();
        render_object(context, list, 100, 100, 0);
        count(0, 0, 0, 0, outside, inside);
        assert((outside == 0) && (focus_frames == 1));
    }

    // An Object Pointer has no area of its own: its target is clipped to
    // itself, not to the pointer's (unused) width x height
    auto pointer = std::make_shared<isobus::VTObject>();
    pointer->type = isobus::VirtualTerminalObjectType::ObjectPointer;
    pointer->child = 5;
    item->width = 30;
    item->height = 20;
    clear();
    render_object(context, pointer, 0, 0, 0);
    count(0, 0, 30, 20, outside, inside);
    assert((outside == 0) && (inside == 30 * 20));

    // Touch-target clip is restored after each object
    assert((context.target_clip_left == std::numeric_limits<int>::min()) &&
           (context.target_clip_right == std::numeric_limits<int>::max()));
    std::puts("PASS: polygon/ellipse/list clipped to their area, zero size draws nothing, clips nest");
}
"""

with tempfile.TemporaryDirectory(prefix="isovt-clipping-test-") as directory:
    binary = str(Path(directory) / "test")
    subprocess.run([os.environ.get("CXX", "c++"), "-std=c++20", "-Wall", "-x", "c++", "-", "-o", binary],
                   input=prefix + "bool frame_should_stop() { return false; }\n" + context_struct + clip_helpers + shapes + middle + render_object + test,
                   text=True, check=True)
    subprocess.run([binary], check=True)
