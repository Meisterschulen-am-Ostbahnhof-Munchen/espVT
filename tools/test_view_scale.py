"""Test the VT to LCD scaling of lcd_panel.cpp scale_rounded() without hardware.

The AEF IVA expects a scaled object at round(v * s): AEF 34119 draws an Output
Rectangle at (10,10), 240 x 100, line width 1, on a 480 px data mask shown on
800 px (5/3). Its 1 px lines must be 1 px wide on their own side of the box,
outside the interior IVA requires to be background (x 20..414, y 20..181).

The function is sliced from `int scale_rounded(` to the comment of
`scale_view()`.
Run with Python 3 and a host C++ compiler.
"""
from pathlib import Path
import os
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
source = (root / "main/lcd_panel.cpp").read_text()
function = source[source.index("int scale_rounded("):source.index("// value * numerator / denominator in the rounding")]

program = "#include <cassert>\n#include <cstdio>\n" + function + r"""
int main()
{
    const auto s = [](int v) { return scale_rounded(v, 5, 3); };
    // Halves and negative values round like floor(v * s + 0.5)
    assert(s(0) == 0 && s(1) == 2 && s(2) == 3 && s(3) == 5 && s(10) == 17 && s(240) == 400);
    assert(s(-1) == -2 && s(-2) == -3 && s(-3) == -5);
    assert(scale_rounded(1, 1, 2) == 1 && scale_rounded(-1, 1, 2) == 0 && scale_rounded(3, 5, 4) == 4);
    // 1:1 is the identity
    for (int v = -50; v <= 50; ++v)
    {
        assert(scale_rounded(v, 1, 1) == v);
    }
    // AEF 34119: lines [edge(v), edge(v + 1)) at 5/3
    const int left_line_first = s(10), left_line_end = s(11);
    const int right_line_first = s(249), right_line_end = s(250);
    const int top_line_first = s(10), top_line_end = s(11);
    const int bottom_line_first = s(109), bottom_line_end = s(110);
    assert((left_line_first == 17) && (left_line_end == 18));     // x 17 only
    assert((right_line_first == 415) && (right_line_end == 417)); // x 415..416
    assert((top_line_first == 17) && (top_line_end == 18));       // y 17 only
    assert((bottom_line_first == 182) && (bottom_line_end == 183)); // y 182 only
    // IVA interior x 20..414, y 20..181 stays free of lines
    assert((left_line_end - 1 < 20) && (right_line_first > 414) && (top_line_end - 1 < 20) && (bottom_line_first > 181));
    std::puts("PASS: VT to LCD scaling rounds to the nearest pixel (AEF IVA 34119 rectangle)");
    return 0;
}
"""

with tempfile.TemporaryDirectory(prefix="isovt-view-scale-test-") as directory:
    source_path = os.path.join(directory, "test.cpp")
    binary = os.path.join(directory, "test")
    Path(source_path).write_text(program)
    subprocess.run(["c++", "-std=c++17", "-Wall", "-Wextra", "-Werror", source_path, "-o", binary], check=True)
    subprocess.run([binary], check=True)
