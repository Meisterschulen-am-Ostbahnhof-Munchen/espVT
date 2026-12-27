"""Test the blending of non-opaque colours (ISO 11783-6 4.6.13) with the real code.

Compiles main/lcd_panel.cpp against stub board, LCD and FreeRTOS headers, and
adds from main/vt_scene_renderer.cpp, by string anchors:
- colour() and its alpha passes ("// What colour() returns while an object"
  up to "std::uint16_t contrasting_text_colour(");
- draw_blended() ("// Draws an object's content; with non-opaque colours" up to
  the definition of render_object()).

It checks that an object blends once although its parts overlap, that an object
taller than the layer blends without seams, also when only one of its bands
holds the non-opaque colour, that clip and touch targets are kept, and that
nothing outside the clip changes.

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


passes = between("// What colour() returns while an object", "std::uint16_t contrasting_text_colour(")
blended = between("// Draws an object's content; with non-opaque colours", "void render_object(RenderContext &context,")

headers = {
    "board_pins.hpp": """#pragma once
namespace board { constexpr int LCD_WIDTH = 64, LCD_HEIGHT = 40, UI_X = 0, UI_Y = 0, UI_SCREEN_WIDTH = 64,
UI_SCREEN_HEIGHT = 40, UI_SCALE_NUMERATOR = 1, UI_SCALE_DENOMINATOR = 1; }
""",
    "esp_err.h": """#pragma once
using esp_err_t = int;
constexpr int ESP_OK = 0, ESP_ERR_NO_MEM = 1, ESP_ERR_INVALID_STATE = 2, ESP_ERR_INVALID_ARG = 3, ESP_ERR_TIMEOUT = 4;
inline const char *esp_err_to_name(int) { return ""; }
""",
    "esp_check.h": """#pragma once
#include "esp_err.h"
#define ESP_RETURN_ON_ERROR(x, ...) do { const int error = (x); if (error != 0) return error; } while (0)
""",
    "esp_heap_caps.h": """#pragma once
#include <cstdlib>
constexpr int MALLOC_CAP_SPIRAM = 1;
inline void *heap_caps_malloc(std::size_t size, int) { return std::malloc(size); }
""",
    "esp_log.h": "#pragma once\n#define ESP_LOGE(...) (void)TAG\n#define ESP_LOGW(...) (void)TAG\n#define ESP_LOGI(...) (void)TAG\n",
    "esp_timer.h": "#pragma once\n#include <cstdint>\ninline std::int64_t esp_timer_get_time() { return 0; }\n",
    "freertos/FreeRTOS.h": "#pragma once\n#define pdMS_TO_TICKS(x) (x)\n#define pdTRUE 1\n",
    "freertos/task.h": "#pragma once\ninline void vTaskDelay(int) {}\n",
    "freertos/semphr.h": """#pragma once
using SemaphoreHandle_t = int *;
inline int semaphore = 0;
inline SemaphoreHandle_t xSemaphoreCreateMutex() { return &semaphore; }
inline int xSemaphoreTake(SemaphoreHandle_t, int) { return 1; }
inline void xSemaphoreGive(SemaphoreHandle_t) {}
""",
}

test = r"""
#include "vt_font.hpp"
#include "lcd_backend.hpp"
#include "board_pins.hpp"
#include "alpha_layer_model.hpp"
#include "lcd_panel.hpp"
#include <algorithm>
#include <cassert>
#include <cstdio>
#include <functional>
#include <map>
#include <memory>
#include <vector>

std::vector<std::uint16_t> buffer(board::LCD_WIDTH * board::LCD_HEIGHT);
namespace lcd_backend
{
esp_err_t init() { return ESP_OK; }
std::uint16_t *draw_buffer() { return buffer.data(); }
esp_err_t present() { return ESP_OK; }
bool supports_partial_present() { return true; }
esp_err_t present_rect(int, int, int, int) { return ESP_OK; }
}
namespace vt_font
{
const Glyph *get(std::uint16_t, int, int, bool) { return nullptr; }
float proportional_advance(std::uint16_t) { return 0.5F; }
int proportional_pad(int) { return 0; }
const Glyph *get_proportional(std::uint16_t, int, int, bool) { return nullptr; }
}

struct Entry { float r, g, b, a; };
struct WorkingSet
{
    std::map<int, Entry> colours;
    Entry get_colour(std::uint8_t index) const
    {
        const auto found = colours.find(index);
        return found == colours.end() ? Entry{ 0, 0, 0, 1 } : found->second;
    }
};
namespace isobus
{
struct VTObject
{
    int width, height;
    std::function<void()> draw;
    int get_width() const { return width; }
    int get_height() const { return height; }
};
}
struct RenderContext
{
    std::shared_ptr<WorkingSet> working_set;
    std::vector<int> targets;
    int has_alpha = -1;
};
bool static_drawing = false;
std::uint16_t to_rgb565(const Entry &entry)
{
    return alpha_layer::pack(static_cast<unsigned>(entry.r * 31 + 0.5F), static_cast<unsigned>(entry.g * 63 + 0.5F),
                             static_cast<unsigned>(entry.b * 31 + 0.5F));
}
"""

middle = r"""
bool disabled_hatch_pending = false;
int hatches = 0;
void draw_disabled_hatch(int, int, int, int)
{
    if (alpha_pass != AlphaPass::None) { disabled_hatch_pending = true; return; }
    ++hatches;
}
void render_object_content(RenderContext &context, const std::shared_ptr<isobus::VTObject> &object, int, int, int)
{
    context.targets.push_back(1);
    object->draw();
}
"""

main = r"""
constexpr std::uint8_t WHITE = 1, BLACK = 2, GREY_HALF = 3, CLEAR = 4;
std::uint16_t at(int x, int y) { return buffer[static_cast<std::size_t>(y * board::LCD_WIDTH + x)]; }

int main()
{
    assert(lcd_panel::init() == ESP_OK);
    RenderContext context;
    context.working_set = std::make_shared<WorkingSet>();
    context.working_set->colours = { { WHITE, { 1, 1, 1, 1 } }, { BLACK, { 0, 0, 0, 1 } },
                                     { GREY_HALF, { 0.5F, 0.5F, 0.5F, 0.5F } }, { CLEAR, { 1, 0, 0, 0 } } };
    assert(has_alpha_colours(context));
    const std::uint16_t half_on_white = colour_over(context, GREY_HALF, 0xFFFF);
    const std::uint16_t half_on_black = colour_over(context, GREY_HALF, 0x0000);
    assert((half_on_white != 0xFFFF) && (half_on_black != 0x0000) && (half_on_white > half_on_black));

    const auto start = [&]() {
        assert(lcd_panel::begin_frame() == ESP_OK);
        lcd_panel::fill(0xFFFF);
        lcd_panel::fill_rect(0, 0, 32, 40, 0x0000); // Left half black, right half white
        context.targets.clear();
    };
    const auto show = [&](int x, int y, int width, int height, std::function<void()> draw) {
        const auto object = std::make_shared<isobus::VTObject>(isobus::VTObject{ width, height, std::move(draw) });
        const auto outer = lcd_panel::get_clip_rect();
        lcd_panel::intersect_clip_rect(x, y, width, height);
        const auto own = lcd_panel::get_clip_rect();
        const std::size_t targets = context.targets.size();
        draw_blended(context, object, x, y, 0, own);
        const auto after = lcd_panel::get_clip_rect();
        assert((after.x == own.x) && (after.y == own.y) && (after.width == own.width) && (after.height == own.height));
        lcd_panel::restore_clip_rect(outer);
        assert((alpha_pass == AlphaPass::None) && (context.targets.size() == targets + 1));
    };

    // Overlapping parts, taller than the layer (10 rows): blended once, no seams
    start();
    show(20, 3, 24, 33, [&]() {
        lcd_panel::fill_rect(0, 0, 64, 40, colour(context, GREY_HALF));
        lcd_panel::fill_rect(24, 5, 16, 20, colour(context, GREY_HALF));
        draw_disabled_hatch(0, 0, 0, 0);
    });
    assert(hatches == 1);
    for (int y = 0; y < 40; ++y)
        for (int x = 0; x < 64; ++x)
        {
            const bool inside = (x >= 20) && (x < 44) && (y >= 3) && (y < 36);
            assert(at(x, y) == ((x < 32) ? (inside ? half_on_black : 0x0000) : (inside ? half_on_white : 0xFFFF)));
        }
    lcd_panel::present();

    // Only the first band uses the non-opaque colour, the others are opaque
    start();
    show(0, 0, 64, 40, [&]() {
        if (lcd_panel::get_clip_rect().y < 10)
            lcd_panel::fill_rect(0, 0, 64, 10, colour(context, GREY_HALF));
        lcd_panel::fill_rect(0, 10, 64, 15, colour(context, WHITE));
    });
    assert((at(5, 5) == half_on_black) && (at(40, 9) == half_on_white));
    assert((at(5, 10) == 0xFFFF) && (at(5, 24) == 0xFFFF) && (at(5, 25) == 0x0000));
    lcd_panel::present();

    // An opaque part over a non-opaque one hides it; a transparent one over an
    // opaque one shows what lies below the object
    start();
    show(0, 0, 64, 8, [&]() {
        lcd_panel::fill_rect(0, 0, 64, 8, colour(context, GREY_HALF));
        lcd_panel::fill_rect(0, 0, 64, 4, colour(context, WHITE));
        lcd_panel::fill_rect(0, 0, 64, 2, colour(context, CLEAR));
        lcd_panel::fill_rect(0, 7, 64, 1, fixed_colour(0xFFFF));
    });
    assert((at(5, 1) == 0x0000) && (at(5, 3) == 0xFFFF) && (at(5, 5) == half_on_black) && (at(5, 7) == 0xFFFF));
    lcd_panel::present();

    // Text drawn after its own background blends with it, not with what is below
    start();
    show(0, 0, 64, 8, [&]() { lcd_panel::fill_rect(0, 0, 64, 8, colour(context, WHITE)); });
    show(0, 0, 64, 8, [&]() { lcd_panel::fill_rect(0, 0, 64, 4, colour(context, GREY_HALF)); });
    assert((at(5, 1) == half_on_white) && (at(5, 5) == 0xFFFF) && (at(5, 9) == 0x0000));
    lcd_panel::present();

    // Opaque only, at a view scale, and with a partial redraw around it
    start();
    lcd_panel::set_frame_clip(lcd_panel::Rect{ 30, 4, 10, 6 });
    lcd_panel::set_view_transform(2, 0, 5, 3);
    show(0, 0, 30, 20, [&]() { lcd_panel::fill_rect(0, 0, 30, 20, colour(context, GREY_HALF)); });
    lcd_panel::clear_frame_clip();
    for (int y = 0; y < 40; ++y)
        for (int x = 0; x < 64; ++x)
        {
            const bool inside = (x >= 30) && (x < 40) && (y >= 4) && (y < 10);
            assert(at(x, y) == ((x < 32) ? (inside ? half_on_black : 0x0000) : (inside ? half_on_white : 0xFFFF)));
        }
    lcd_panel::reset_view_transform();
    show(0, 0, 64, 40, [&]() { lcd_panel::fill_rect(0, 0, 64, 40, colour(context, WHITE)); });
    assert((at(0, 0) == 0xFFFF) && (at(63, 39) == 0xFFFF));

    // blend_rect: one area, no layer
    lcd_panel::blend_rect(0, 0, 8, 8, 0x0000, 128);
    assert((at(0, 0) != 0xFFFF) && (at(0, 0) != 0x0000) && (at(8, 8) == 0xFFFF));
    lcd_panel::present();
    std::puts("PASS: non-opaque colours blend once per object, across bands, clips and scales");
}
"""

with tempfile.TemporaryDirectory(prefix="isovt-alpha-test-") as directory:
    # Copies, so that the quoted includes find the stub headers first
    for name, text in headers.items():
        path = Path(directory) / name
        path.parent.mkdir(exist_ok=True)
        path.write_text(text)
    (Path(directory) / "lcd_panel.cpp").write_text((root / "main/lcd_panel.cpp").read_text())
    (Path(directory) / "test.cpp").write_text(test + passes + middle + blended + main)
    binary = str(Path(directory) / "test")
    subprocess.run([os.environ.get("CXX", "c++"), "-std=c++20", "-Wall", "-g", "-fsanitize=address,undefined",
                    "-I", directory, "-I", str(root / "main"),
                    str(Path(directory) / "lcd_panel.cpp"), str(Path(directory) / "test.cpp"), "-o", binary],
                   check=True)
    subprocess.run([binary], check=True)
