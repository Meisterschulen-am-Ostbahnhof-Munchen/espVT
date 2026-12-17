"""Test lcd_panel::hatch_rect() (hatching of disabled fields) on the host."""
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
source = (root / "main/lcd_panel.cpp").read_text()
function = source[source.index("void hatch_rect("):source.index("\nvoid draw_text(int x, int y, int scale")]
prefix = r'''
#include <algorithm>
#include <cassert>
#include <cstdint>
#include <set>
#include <utility>
namespace board { constexpr int LCD_WIDTH = 1280; constexpr int LCD_HEIGHT = 800; }
struct Rect { int x, y, width, height; };
struct ViewTransform {
    int scale_numerator = 1, scale_denominator = 1;
    int area_scale_numerator = 1, area_scale_denominator = 1;
    int clip_x = 0, clip_y = 0, clip_width = board::LCD_WIDTH, clip_height = board::LCD_HEIGHT;
} view_transform;
bool frame_in_progress = true;
bool is_ready() { return true; }
int scaled(int v) { return v * view_transform.scale_numerator / view_transform.scale_denominator; }
Rect to_lcd_rect(int x, int y, int w, int h) { return Rect{ scaled(x), scaled(y), scaled(x + w) - scaled(x), scaled(y + h) - scaled(y) }; }
std::set<std::pair<int, int>> pixels;
long calls = 0;
void write_pixel(int x, int y, std::uint16_t) {
    ++calls;
    const auto &v = view_transform;
    if ((x < v.clip_x) || (x >= v.clip_x + v.clip_width) || (y < v.clip_y) || (y >= v.clip_y + v.clip_height) ||
        (x < 0) || (x >= board::LCD_WIDTH) || (y < 0) || (y >= board::LCD_HEIGHT)) return;
    pixels.insert({ x, y });
}
void hatch_rect(int x, int y, int width, int height, int spacing, std::uint16_t color);
void set_clip(int x, int y, int w, int h) { view_transform.clip_x = x; view_transform.clip_y = y; view_transform.clip_width = w; view_transform.clip_height = h; }
std::set<std::pair<int, int>> hatch(int x, int y, int w, int h) { pixels.clear(); calls = 0; hatch_rect(x, y, w, h, 6, 0x8410); return pixels; }
std::set<std::pair<int, int>> inside(const std::set<std::pair<int, int>> &all, int x, int y, int w, int h) {
    std::set<std::pair<int, int>> result;
    for (auto p : all) if (p.first >= x && p.first < x + w && p.second >= y && p.second < y + h) result.insert(p);
    return result;
}
'''
test = r'''
int main() {
    // Unscaled: one pixel per line, lines 6 px apart, anchored to the corner
    auto full = hatch(10, 20, 30, 20);
    for (int py = 0; py < board::LCD_HEIGHT; ++py)
        for (int px = 0; px < board::LCD_WIDTH; ++px) {
            const bool in = px >= 10 && px < 40 && py >= 20 && py < 40 && ((px - 10 + py - 20 + 1) % 6 == 0);
            assert(in == (full.count({ px, py }) == 1));
        }
    // Clipping never moves the lines
    set_clip(17, 25, 10, 9);
    assert(hatch(10, 20, 30, 20) == inside(full, 17, 25, 10, 9));
    set_clip(0, 0, board::LCD_WIDTH, board::LCD_HEIGHT);

    // Scaled 5/4: 2 px lines 8 px apart; a clip still cuts the same pattern
    view_transform.scale_numerator = 5; view_transform.scale_denominator = 4;
    auto scaled_full = hatch(8, 8, 120, 80);
    assert(!scaled_full.empty());
    for (int cx = 10; cx < 30; ++cx) {
        set_clip(cx, 15 + cx, 37, 23);
        assert(hatch(8, 8, 120, 80) == inside(scaled_full, cx, 15 + cx, 37, 23));
    }
    set_clip(0, 0, board::LCD_WIDTH, board::LCD_HEIGHT);
    // The 2 px band of a line never reaches past the right edge of the
    // rectangle, also when the clip is larger (8x8 becomes 10x10 px)
    for (int size = 1; size < 40; ++size) {
        const Rect r = to_lcd_rect(8, 8, size, size);
        for (auto p : hatch(8, 8, size, size))
            assert(p.first >= r.x && p.first < r.x + r.width && p.second >= r.y && p.second < r.y + r.height);
    }
    view_transform.scale_numerator = 1; view_transform.scale_denominator = 1;

    // A 12432 px tall field scrolled in a 353 px container: only the visible
    // part is visited (the old diagonals walked ~26 million points)
    set_clip(100, 100, 400, 353);
    hatch(100, -6000, 400, 12432);
    assert(calls <= (400 * 353) / 6 + 2 * 353);
    for (auto p : pixels) assert(p.first >= 100 && p.first < 500 && p.second >= 100 && p.second < 453);

    // Empty or fully clipped rectangles draw nothing
    set_clip(0, 0, 0, 0);
    assert(hatch(0, 0, 50, 50).empty() && calls == 0);
    set_clip(0, 0, board::LCD_WIDTH, board::LCD_HEIGHT);
    assert(hatch(0, 0, 0, 50).empty() && calls == 0);
}
'''
with tempfile.TemporaryDirectory(prefix="isovt-hatch-test-") as directory:
    binary = str(Path(directory) / "test")
    subprocess.run(["c++", "-std=c++17", "-x", "c++", "-", "-o", binary],
                   input=prefix + function + test, text=True, check=True)
    subprocess.run([binary], check=True)
print("PASS: hatch pattern, clip-invariant at 1:1 and 5:4, cost bounded by the visible area")
