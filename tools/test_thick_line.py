"""Test that thick lines cover exactly the union of brush squares (lcd_panel.cpp draw_physical_line()).

draw_physical_line() stamps the whole square brush only at the first point and
then adds the brush's leading column and row per Bresenham step. This compares
it pixel for pixel with stamping the full brush at every step, for many lines
and pen widths up to 40 px.

The function is sliced from `void draw_physical_line(` to the end of the
anonymous namespace that follows it. Run with Python 3 and a host C++ compiler.
"""
from pathlib import Path
import os
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
source = (root / "main/lcd_panel.cpp").read_text()
start = source.index("void draw_physical_line(")
function = source[start:source.index("\n}\n", start) + 3]

program = r"""
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <set>
#include <utility>
std::set<std::pair<int, int>> painted;
void write_pixel(int x, int y, std::uint16_t) { painted.insert({ x, y }); }
""" + function + r"""
std::set<std::pair<int, int>> reference(int x0, int y0, int x1, int y1, int thickness)
{
    std::set<std::pair<int, int>> result;
    const int delta_x = std::abs(x1 - x0);
    const int delta_y = -std::abs(y1 - y0);
    const int step_x = x0 < x1 ? 1 : -1;
    const int step_y = y0 < y1 ? 1 : -1;
    int error = delta_x + delta_y;
    while (true)
    {
        for (int oy = -(thickness / 2); oy <= ((thickness - 1) / 2); ++oy)
            for (int ox = -(thickness / 2); ox <= ((thickness - 1) / 2); ++ox)
                result.insert({ x0 + ox, y0 + oy });
        if ((x0 == x1) && (y0 == y1)) break;
        const int e2 = 2 * error;
        if (e2 >= delta_y) { error += delta_y; x0 += step_x; }
        if (e2 <= delta_x) { error += delta_x; y0 += step_y; }
    }
    return result;
}
int main()
{
    std::srand(1);
    int cases = 0;
    for (int thickness = 1; thickness <= 40; ++thickness)
    {
        for (int i = 0; i < 60; ++i)
        {
            const int x0 = std::rand() % 120 - 60, y0 = std::rand() % 120 - 60;
            const int x1 = std::rand() % 120 - 60, y1 = std::rand() % 120 - 60;
            painted.clear();
            draw_physical_line(x0, y0, x1, y1, 0, thickness);
            if (painted != reference(x0, y0, x1, y1, thickness))
            {
                std::printf("FAIL: (%d,%d)-(%d,%d) width %d\n", x0, y0, x1, y1, thickness);
                return 1;
            }
            ++cases;
        }
        // Points, horizontal, vertical and diagonal lines
        const int lines[][4] = { { 0, 0, 0, 0 }, { 0, 0, 30, 0 }, { 0, 0, 0, -30 }, { 0, 0, 25, 25 }, { 5, 5, -20, 25 } };
        for (const auto &l : lines)
        {
            painted.clear();
            draw_physical_line(l[0], l[1], l[2], l[3], 0, thickness);
            assert(painted == reference(l[0], l[1], l[2], l[3], thickness));
            ++cases;
        }
    }
    std::printf("thick line tests passed (%d lines)\n", cases);
}
"""

with tempfile.TemporaryDirectory(prefix="isovt-line-test-") as directory:
    binary = os.path.join(directory, "test")
    subprocess.run(["c++", "-std=c++17", "-O2", "-Wall", "-x", "c++", "-", "-o", binary],
                   input=program, text=True, check=True)
    subprocess.run([binary], check=True)
