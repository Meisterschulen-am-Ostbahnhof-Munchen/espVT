"""Test the float fast paths of vt_scene_renderer.cpp against the exact tests.

EllipseTest, ArcTest, RayTest and CircleTest (used by paint_pixels() for
ellipses, meters and arched bar graphs) must give the same answer as
inside_ellipse(), in_arc(polar_degrees()), distance_to_ray() and std::hypot()
for every pixel centre. The ESP32-P4 has no double FPU; the fast paths keep
one large Arched Bar Graph from holding a frame for over a second.

Sliced from `struct ArcRange\\n{` to `// Paints a width x height`.
Run with Python 3 and a host C++ compiler.
"""
from pathlib import Path
import os
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
source = (root / "main/vt_scene_renderer.cpp").read_text()
start = source.index("struct ArcRange\n{")
helpers = source[start:source.index("// Paints a width x height", start)]

program = r"""
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <random>
""" + helpers + r"""
int main()
{
    std::mt19937 rng(7);
    auto r = [&](int lo, int hi) { return std::uniform_int_distribution<int>(lo, hi)(rng); };
    long checks = 0;
    for (int shape = 0; shape < 400; ++shape)
    {
        const int width = r(1, 600), height = (shape % 4 == 0) ? width : r(1, 600);
        const double rx = width / 2.0 - r(0, 40), ry = height / 2.0 - r(0, 40);
        const auto range = arc_range(static_cast<std::uint8_t>(r(0, 180)), static_cast<std::uint8_t>(r(0, 180)), (shape & 1) != 0);
        const double fraction = (shape % 3 == 0) ? 1.0 : r(0, 100) / 100.0;
        const EllipseTest ellipse(rx, ry);
        const ArcTest arc(range, fraction);
        const RayTest ray(arc_angle(range, fraction));
        const CircleTest circle(rx);
        const float limit = static_cast<float>(r(1, 30));
        for (int row = 0; row < height; row += 1 + shape % 3)
        {
            const float dy = height / 2.0F - (row + 0.5F);
            for (int column = 0; column < width; ++column)
            {
                const float dx = column + 0.5F - width / 2.0F;
                if ((ellipse.contains(dx, dy) != inside_ellipse(dx, dy, rx, ry)) ||
                    (arc.contains(dx, dy) != in_arc(range, polar_degrees(dx, dy), fraction)) ||
                    (ray.closer_than(dx, dy, limit) != (distance_to_ray(dx, dy, arc_angle(range, fraction)) < limit)) ||
                    (circle.contains(dx, dy) != (std::hypot(static_cast<double>(dx), static_cast<double>(dy)) <= rx)))
                {
                    std::printf("FAIL: shape %d (%d x %d) at %.1f, %.1f\n", shape, width, height, dx, dy);
                    return 1;
                }
                ++checks;
            }
        }
    }
    std::printf("arc fast path tests passed (%ld pixels)\n", checks);
    return 0;
}
"""

with tempfile.TemporaryDirectory(prefix="isovt-arc-fast-test-") as directory:
    binary = os.path.join(directory, "test")
    subprocess.run(["c++", "-std=c++17", "-O2", "-Wall", "-x", "c++", "-", "-o", binary],
                   input=program, text=True, check=True)
    subprocess.run([binary], check=True)
