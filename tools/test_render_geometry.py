"""Test renderer geometry helpers from the real sources without display hardware.

- lcd_panel.cpp map_line_ends_to_pixels(): the ends of a scaled Output Line
  cover their whole pen square (5/4 scale, 480 to 600 px).
- vt_scene_renderer.cpp add_target(): touch targets are cut to the container.
- vt_scene_renderer.cpp format_number(): leading zeros fill the whole field;
  truncation gives the decimal result of a float32 scale (AEF IVA 34900).

Run with Python 3 and a host C++ compiler.
"""
from pathlib import Path
import os
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
lcd_source = (root / "main/lcd_panel.cpp").read_text()
renderer_source = (root / "main/vt_scene_renderer.cpp").read_text()

map_ends = lcd_source[lcd_source.index("void map_line_ends_to_pixels("):
                      lcd_source.index("// Bresenham line in physical pixels")]
add_target_start = renderer_source.index("void add_target(RenderContext &context,",
                                         renderer_source.index("void add_target(RenderContext &context,") + 1)
add_target = renderer_source[add_target_start:renderer_source.index("void draw_picture(", add_target_start)]
format_number = renderer_source[renderer_source.index("std::string format_number(RenderContext &context,"):
                                renderer_source.index("void add_target(RenderContext &context,")]
context_struct = renderer_source[renderer_source.index("struct RenderContext\n{"):]
context_struct = context_struct[:context_struct.index("};") + 2]

prefix = r"""
#include <algorithm>
#include <cassert>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <map>
#include <memory>
#include <string>
#include <vector>

int scale_numerator = 1;
int scale_denominator = 1;
int transform(int value) { return (value * scale_numerator) / scale_denominator; }

namespace isobus
{
enum class VirtualTerminalObjectType { NumberVariable, FontAttributes, OutputNumber };
struct VTObject
{
    VirtualTerminalObjectType type = VirtualTerminalObjectType::OutputNumber;
    virtual ~VTObject() = default;
    VirtualTerminalObjectType get_object_type() const { return type; }
};
struct NumberVariable : VTObject { std::uint32_t get_value() const { return 0; } };
struct FontAttributes : VTObject
{
    std::uint8_t width = 6;
    std::uint8_t get_font_width_pixels() const { return width; }
};
struct NumberVTObject : VTObject
{
    enum class Options { DisplayLeadingZeros, DisplayZeroAsBlank, Truncate };
    std::uint32_t value = 0;
    float offset = 0;
    float scale = 1;
    int decimals = 0;
    bool exponential = false;
    bool leading_zeros = false;
    std::uint16_t width = 0;
    std::uint16_t font = 0xFFFF;
    std::uint8_t get_number_of_decimals() const { return static_cast<std::uint8_t>(decimals); }
    std::uint32_t get_value() const { return value; }
    std::uint16_t get_variable_reference() const { return 0xFFFF; }
    std::int32_t get_offset() const { return static_cast<std::int32_t>(offset); }
    float get_scale() const { return scale; }
    bool truncate = false;
    bool get_option(Options option) const
    {
        return ((option == Options::DisplayLeadingZeros) && leading_zeros) || ((option == Options::Truncate) && truncate);
    }
    bool get_format() const { return exponential; }
    std::uint16_t get_width() const { return width; }
    std::uint16_t get_font_attributes() const { return font; }
};
struct VirtualTerminalServerManagedWorkingSet {};
}
using ObjectTree = std::map<std::uint16_t, std::shared_ptr<isobus::VTObject>>;
std::shared_ptr<isobus::VTObject> find_object(const ObjectTree &tree, std::uint16_t id)
{
    const auto found = tree.find(id);
    return found == tree.end() ? nullptr : found->second;
}
constexpr std::uint16_t NULL_OBJECT_ID = 0xFFFF;
namespace vt_scene_renderer
{
enum class HitKind { None, Button };
struct HitTarget
{
    HitKind kind = HitKind::None;
    std::uint16_t object_id = 0xFFFF;
    std::uint16_t parent_id = 0xFFFF;
    std::uint8_t key_code = 0;
    std::uint64_t working_set_name = 0;
};
}
struct ScreenRect
{
    int x = 0;
    int y = 0;
    int width = 0;
    int height = 0;
    vt_scene_renderer::HitTarget target;
};
int font_cell_width(const isobus::FontAttributes &font) { return std::max(1, static_cast<int>(font.get_font_width_pixels())); }
std::uint64_t working_set_name(const std::shared_ptr<isobus::VirtualTerminalServerManagedWorkingSet> &) { return 0; }
int screen_x(int x) { return x; }
int screen_y(int y) { return y; }
int screen_width(int, int width) { return width; }
int screen_height(int, int height) { return height; }
struct { bool decimal_comma = false; } terminal_settings;
"""

test = r"""
void check_ends(int start, int end, int pen, int expected_low, int expected_high)
{
    const int brush = std::max(1, (pen * scale_numerator + scale_denominator - 1) / scale_denominator);
    int physical_start = 0;
    int physical_end = 0;
    map_line_ends_to_pixels(start, end, pen, brush, transform, physical_start, physical_end);
    const int low = std::min(physical_start, physical_end) - brush / 2;
    const int high = std::max(physical_start, physical_end) + (brush - 1) / 2;
    if ((low != expected_low) || (high != expected_high))
    {
        std::fprintf(stderr, "ends %d..%d pen %d at %d/%d: covered %d..%d, expected %d..%d\n",
                     start, end, pen, scale_numerator, scale_denominator, low, high, expected_low, expected_high);
        assert(false);
    }
}

int main()
{
    // 1:1: the ends stay the centres
    for (int pen = 1; pen <= 10; ++pen)
    {
        const int brush = pen;
        int a = 0, b = 0;
        map_line_ends_to_pixels(20, 60, pen, brush, transform, a, b);
        assert((a == 20) && (b == 60));
        map_line_ends_to_pixels(60, 20, pen, brush, transform, a, b);
        assert((a == 60) && (b == 20));
    }
    // 5/4: a 4x4 VT diagonal (0..3) with pen 1 is 5 px; the line reaches the last pixel
    scale_numerator = 5;
    scale_denominator = 4;
    check_ends(0, 3, 1, 0, 4);
    check_ends(3, 0, 1, 0, 4);
    // Pen 2 over VT 0..7: centres 1..7 (renderer inset) cover VT 0..7 = physical 0..9
    check_ends(1, 7, 2, 0, 9);

    // Touch targets are cut to the container
    std::vector<ScreenRect> targets;
    std::shared_ptr<isobus::VirtualTerminalServerManagedWorkingSet> working_set;
    ObjectTree tree;
    RenderContext context = { .working_set = working_set, .object_tree = tree, .data_mask_id = 1, .targets = targets };
    add_target(context, 30, 5, 20, 10, vt_scene_renderer::HitKind::Button, 7, 0, NULL_OBJECT_ID);
    assert((targets.size() == 1) && (targets[0].x == 30) && (targets[0].width == 20));
    targets.clear();
    context.target_clip_left = 0;
    context.target_clip_top = 0;
    context.target_clip_right = 40;
    context.target_clip_bottom = 40;
    add_target(context, 30, 5, 20, 10, vt_scene_renderer::HitKind::Button, 7, 0, NULL_OBJECT_ID);
    assert((targets.size() == 1) && (targets[0].x == 30) && (targets[0].width == 10) && (targets[0].height == 10));
    targets.clear();
    add_target(context, 45, 5, 20, 10, vt_scene_renderer::HitKind::Button, 7, 0, NULL_OBJECT_ID);
    assert(targets.empty());

    // Leading zeros fill a field wider than 63 characters: 480 px / 6 px = 80
    auto number = std::make_shared<isobus::NumberVTObject>();
    number->value = 42;
    number->leading_zeros = true;
    number->width = 480;
    std::string text = format_number(context, number);
    assert(text.size() == 80);
    assert(text.substr(78) == "42");
    assert(text.find_first_not_of('0') == 78);
    number->offset = -100;
    text = format_number(context, number);
    assert((text.size() == 80) && (text[0] == '-') && (text.substr(78) == "58") && (text[1] == '0'));

    // Truncation takes the decimal result of the float32 scale (AEF IVA 34900,
    // 34901, 64804, 64805), but a value that really ends in ...79 stays down
    struct Truncated { std::uint32_t value; float offset; float scale; int decimals; const char *expected; };
    for (const auto &check : { Truncated{ 897952U, 0.0F, 2.5e-05F, 4, "22.4488" },
                               Truncated{ 0U, -897952.0F, 2.5e-05F, 4, "-22.4488" },
                               Truncated{ 1122440U, 0.0F, 2e-06F, 5, "2.24488" },
                               Truncated{ 2244879U, 0.0F, 0.00001F, 4, "22.4487" },
                               Truncated{ 22448799U, 0.0F, 0.000001F, 4, "22.4487" },
                               Truncated{ 0U, -2244879.0F, 0.00001F, 4, "-22.4487" },
                               Truncated{ 123456789U, 0.0F, 1.0F, 0, "123456789" },
                               Truncated{ 7U, 0.0F, 0.5F, 0, "3" },
                               Truncated{ 0U, 0.0F, 1.0F, 2, "0.00" } })
    {
        auto truncated = std::make_shared<isobus::NumberVTObject>();
        truncated->truncate = true;
        truncated->value = check.value;
        truncated->offset = check.offset;
        truncated->scale = check.scale;
        truncated->decimals = check.decimals;
        text = format_number(context, truncated);
        if (text != check.expected)
        {
            std::printf("truncated %u%+.0f * %g: got %s, expected %s\n", check.value, check.offset, check.scale, text.c_str(), check.expected);
        }
        assert(text == check.expected);
    }
    std::puts("PASS: scaled line ends, container-clipped touch targets, 80-character leading zeros, decimal truncation");
}
"""

with tempfile.TemporaryDirectory(prefix="isovt-geometry-test-") as directory:
    binary = str(Path(directory) / "test")
    subprocess.run([os.environ.get("CXX", "c++"), "-std=c++20", "-Wall", "-x", "c++", "-", "-o", binary],
                   input=prefix + context_struct + "\n" + map_ends + format_number + add_target + test,
                   text=True, check=True)
    subprocess.run([binary], check=True)
