"""Test that bold text stays inside its character cell (lcd_panel.cpp blit_glyph()).

AEF IVA 38298 compares a 6x8 bold Output String 6 px wide (the cell, which
clips) with the same string in a 10 px wide object. Bold smears each glyph
pixel to the right; the smear must stop at the cell edge, or the wider object
shows one more anti-aliased column than the narrow one.

The function is sliced from `void blit_glyph(` to `// Bold strokes are widened`.
Run with Python 3 and a host C++ compiler.
"""
from pathlib import Path
import os
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
source = (root / "main/lcd_panel.cpp").read_text()
function = source[source.index("void blit_glyph("):source.index("// Bold strokes are widened")]

program = r"""
#include <algorithm>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <iterator>
#include <limits>
namespace vt_font { struct Glyph { int width; int height; const std::uint8_t *alpha; }; }
struct ViewTransform { int clip_x, clip_y, clip_width, clip_height; };
ViewTransform view_transform{ 0, 0, 40, 4 };
constexpr int target_width = 40, target_height = 4;
std::uint16_t pixels[target_width * target_height];
std::uint16_t *frame = pixels;
std::uint16_t blend_rgb565(std::uint16_t, std::uint16_t color, std::uint8_t) { return color; }
""" + function + r"""
int painted_right(int clip_right, int smear_right)
{
    std::fill(std::begin(pixels), std::end(pixels), 0);
    view_transform.clip_width = clip_right;
    // A glyph whose last covered column is 9, in a cell from 0 to 10
    static const std::uint8_t alpha[10] = { 0, 255, 0, 0, 0, 0, 0, 0, 0, 128 };
    const vt_font::Glyph glyph{ 10, 1, alpha };
    blit_glyph(glyph, 0, 0, 0xFFFF, 2, smear_right);
    int right = -1;
    for (int x = 0; x < target_width; ++x)
    {
        if (pixels[x] != 0) right = x;
    }
    return right;
}
int main()
{
    // Wide object, cell edge at 10: the smear stops at column 9
    assert(painted_right(40, 10) == 9);
    // Object exactly as wide as the cell: the same pixels
    assert(painted_right(10, 10) == 9);
    // Inside the cell the smear still widens the stroke (column 1 -> 1..3)
    std::fill(std::begin(pixels), std::end(pixels), 0);
    painted_right(40, 10);
    assert(pixels[1] && pixels[2] && pixels[3] && !pixels[4]);
    // Without a limit (proportional text) the smear runs on
    assert(painted_right(40, std::numeric_limits<int>::max()) == 11);
    std::puts("bold cell tests passed");
}
"""

with tempfile.TemporaryDirectory(prefix="isovt-bold-test-") as directory:
    binary = os.path.join(directory, "test")
    subprocess.run(["c++", "-std=c++17", "-Wall", "-x", "c++", "-", "-o", binary],
                   input=program, text=True, check=True)
    subprocess.run([binary], check=True)
