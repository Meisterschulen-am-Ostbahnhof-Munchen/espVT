"""Test that the Button border has the pixels of the Pool Maker preview, in VT pixels before scaling.

Slices draw_button_border() from main/vt_scene_renderer.cpp and compares it with a reference painted the way the
preview describes it, and with the preview's corner samples.
"""
from pathlib import Path
import os
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
source = (root / "main/vt_scene_renderer.cpp").read_text()
start = source.index("constexpr int BUTTON_BORDER_LIT_WIDTH")
border = source[start:source.index("// Proprietary 3D look of held Keys", start)]

prefix = r'''
#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <vector>
struct RenderContext {};
// The colour index is the grey value itself
std::uint16_t colour(RenderContext &, std::uint8_t index, int shift = 0) { return static_cast<std::uint16_t>(std::clamp(index + shift, 0, 255)); }
std::uint8_t colour_alpha(RenderContext &, std::uint8_t) { return 77; }
constexpr int SIZE = 100, OFFSET = 7, EMPTY = -1;
std::vector<int> screen;
int &pixel(int x, int y) { return screen[static_cast<std::size_t>(y * SIZE + x)]; }
#define CHECK(condition) do { if (!(condition)) { std::cerr << "line " << __LINE__ << ": " #condition "\n"; std::exit(1); } } while (false)
namespace lcd_panel {
void blend_rect(int x, int y, int width, int height, std::uint16_t value, std::uint8_t alpha) {
    CHECK(alpha == 77);
    for (int row = y; row < y + height; ++row)
        for (int column = x; column < x + width; ++column) {
            CHECK(pixel(column, row) == EMPTY); // never blended twice
            pixel(column, row) = value;
        }
}
}
'''
test = r'''
std::vector<int> reference(int w, int h, int r, bool sunken) {
    std::vector<int> result(SIZE * SIZE, EMPTY);
    const auto set = [&](int x, int y, int value) { result[static_cast<std::size_t>((y + OFFSET) * SIZE + x + OFFSET)] = value; };
    int light = std::min(r + 40, 255), shadow = std::max(r - 40, 0);
    if (sunken) std::swap(light, shadow);
    for (int i = 0; i < 4; ++i) {
        const int first = (i < 2) ? light : r, second = (i < 2) ? shadow : r;
        for (int y = i; y <= h - 1 - i; ++y) set(i, y, first);
        for (int x = i; x <= w - 1 - i; ++x) set(x, i, first);
        for (int x = i; x <= w - 1 - i; ++x) set(x, h - 1 - i, second);
        for (int y = i; y <= h - 1 - i; ++y) set(w - 1 - i, y, second);
    }
    return result;
}
int main() {
    RenderContext context;
    for (const int r : { 0, 20, 153, 240, 255 })
        for (const bool sunken : { false, true })
            for (const auto &size : { std::pair{ 8, 8 }, { 9, 11 }, { 80, 40 }, { 41, 80 } }) {
                screen.assign(SIZE * SIZE, EMPTY);
                draw_button_border(context, OFFSET, OFFSET, size.first, size.second, 4, static_cast<std::uint8_t>(r), sunken);
                CHECK(screen == reference(size.first, size.second, r, sunken));
            }

    screen.assign(SIZE * SIZE, EMPTY);
    draw_button_border(context, 0, 0, 40, 30, 4, 153, false);
    const int bottom_left[6][4] = { { 193, 193, 153, 153 }, { 193, 193, 153, 153 }, { 193, 193, 153, 153 },
                                    { 193, 193, 153, 153 }, { 193, 113, 113, 113 }, { 113, 113, 113, 113 } };
    for (int y = 0; y < 6; ++y) for (int x = 0; x < 4; ++x) CHECK(pixel(x, 24 + y) == bottom_left[y][x]);
    const int top_right[3][6] = { { 193, 193, 193, 193, 193, 113 }, { 193, 193, 193, 193, 113, 113 }, { 153, 153, 153, 153, 113, 113 } };
    for (int y = 0; y < 3; ++y) for (int x = 0; x < 6; ++x) CHECK(pixel(34 + x, y) == top_right[y][x]);

    // Buttons under 8 px: a narrower border that stays inside, still without overlap
    for (int w = 1; w < 8; ++w)
        for (int h = 1; h < 8; ++h) {
            screen.assign(SIZE * SIZE, EMPTY);
            draw_button_border(context, OFFSET, OFFSET, w, h, std::min({ 4, w / 2, h / 2 }), 153, false);
            for (int y = 0; y < SIZE; ++y) for (int x = 0; x < SIZE; ++x)
                CHECK(pixel(x, y) == EMPTY || (x >= OFFSET && x < OFFSET + w && y >= OFFSET && y < OFFSET + h));
        }
    std::cout << "PASS: Button border as in the Pool Maker preview\n";
}
'''
with tempfile.TemporaryDirectory(prefix="isovt-button-border-") as directory:
    cpp = Path(directory) / "test.cpp"
    cpp.write_text(prefix + border + test)
    executable = Path(directory) / "test"
    subprocess.run([os.environ.get("CXX", "c++"), "-std=c++20", "-Wall", "-Wextra", str(cpp), "-o", str(executable)], check=True)
    subprocess.run([str(executable)], check=True)
