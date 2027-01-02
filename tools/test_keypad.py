"""Test keypad V3: key numbers, debouncing, LED colours and frame, and that touch and keypad share one press.

Uses main/keypad_matrix.hpp and main/keypad_lights.hpp and slices the press functions from main/isobus_terminal_server.cpp.
"""
from pathlib import Path
import os
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
server = (root / "main/isobus_terminal_server.cpp").read_text()
source = server[server.index("// There is one press at a time"):]
source = source[:source.index("#endif")].rstrip().removesuffix("}")  # end of the anonymous namespace
wrappers = server[server.index("bool on_touch_pressed("):]
end_touch = wrappers.index("static void end_touch()")
wrappers = wrappers[:end_touch] + wrappers[wrappers.index("void on_touch_released()"):]
wrappers = wrappers[:wrappers.rindex("}")]  # end of namespace isovt

code = r'''
#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <set>
#include <string>
#include "keypad_lights.hpp"
#include "keypad_matrix.hpp"
#define ISOVT_ENABLE_AGISOSTACK 1
#define CHECK(condition) do { if (!(condition)) { std::cerr << "line " << __LINE__ << ": " #condition "\n"; std::exit(1); } } while (false)
std::string calls;
bool alert = false;
namespace isobus { struct VirtualTerminalBase { enum class KeyActivationCode { ButtonUnlatchedOrReleased }; }; }
namespace vt_view { bool is_alert_open() { return alert; } }
namespace vt_scene_renderer {
enum class HitKind { None, Button, SoftKey, Terminal };
enum class TerminalAction { None, ToggleMenu, SoftKeyPagePrevious, SoftKeyPageNext };
struct HitTarget { HitKind kind = HitKind::None; TerminalAction terminal_action = TerminalAction::None; };
HitTarget shown;
HitTarget hit_test(std::uint16_t, std::uint16_t) { return shown; }
bool soft_key_position(int slot, std::uint16_t &x, std::uint16_t &y) { x = static_cast<std::uint16_t>(slot); y = 0; return slot >= 0 && slot < 12; }
}
bool press_at(std::uint16_t x, std::uint16_t) { calls += "P" + std::to_string(x) + " "; return true; }
void check_key_press(bool, std::uint16_t, std::uint16_t) { calls += "M "; }
bool abort_lost_pointing_touch(bool, std::uint16_t, std::uint16_t) { return false; }
void end_touch() { calls += "T "; }
void finish_key_press(isobus::VirtualTerminalBase::KeyActivationCode) { calls += "K "; }
''' + source + wrappers + r'''
std::string take() { auto result = calls; calls.clear(); return result; }
int main() {
    using namespace vt_scene_renderer;
    // Every key once; outer column on the inputs 1 and 3
    std::set<int> numbers;
    for (const auto &row : keypad::KEY_NUMBERS) {
        for (const int number : row) numbers.insert(number);
        CHECK(row[1] <= 6 && row[3] <= 6 && row[0] == row[1] + 6 && row[2] == row[3] + 6);
    }
    CHECK(numbers.size() == 12 && *numbers.begin() == 1 && *numbers.rbegin() == 12);

    // Three equal scans in a row; a bounce starts again; keys are independent
    keypad::Debouncer keys(3);
    CHECK(!keys.update(0, 0, true) && !keys.update(0, 0, true));
    CHECK(!keys.update(0, 0, false) && !keys.update(0, 0, true) && !keys.update(0, 0, true));
    CHECK(keys.update(0, 0, true) && !keys.update(0, 0, true));
    CHECK(!keys.update(2, 3, true) && !keys.update(2, 3, true) && keys.update(2, 3, true));
    CHECK(!keys.update(0, 0, false) && !keys.update(0, 0, true) && !keys.update(0, 0, false) && !keys.update(0, 0, false));
    CHECK(keys.update(0, 0, false));
    keypad::Debouncer direct(1);
    CHECK(direct.update(1, 1, true) && direct.update(1, 1, false));

    // A key presses and releases its place; a second key is ignored meanwhile
    shown = { HitKind::SoftKey };
    on_soft_key_pressed(7);
    on_soft_key_pressed(1);
    on_soft_key_released(1);
    CHECK(take() == "P6 ");
    // So is the touch, also its moves and its release
    CHECK(on_touch_pressed(100, 100));
    on_touch_moved(101, 100);
    on_touch_released();
    CHECK(take().empty());
    on_soft_key_released(7);
    CHECK(take() == "K ");
    on_touch_moved(101, 100);
    on_touch_released();
    on_soft_key_released(7);
    CHECK(take().empty());

    // The other way round
    on_touch_pressed(100, 100);
    on_soft_key_pressed(3);
    on_soft_key_released(3);
    on_touch_moved(101, 100);
    on_touch_released();
    CHECK(take() == "P100 M T ");

    // Page keys work; menus, Buttons, empty places and a covering alert do not
    shown = { HitKind::Terminal, TerminalAction::SoftKeyPageNext };
    on_soft_key_pressed(12);
    on_soft_key_released(12);
    CHECK(take() == "P11 K ");
    for (const HitTarget other : { HitTarget{ HitKind::Terminal, TerminalAction::ToggleMenu }, HitTarget{ HitKind::Button }, HitTarget{} }) {
        shown = other;
        on_soft_key_pressed(2);
        on_soft_key_released(2);
    }
    shown = { HitKind::SoftKey };
    on_soft_key_pressed(0);
    on_soft_key_pressed(13);
    alert = true;
    on_soft_key_pressed(2);
    on_soft_key_released(2);
    CHECK(take().empty());
    alert = false;
    on_soft_key_pressed(2);
    on_soft_key_released(2);
    CHECK(take() == "P1 K ");

    // White, grey and black soft keys stay dark, coloured ones light up in their colour
    using namespace keypad;
    for (const int dark : { 0xFFFF, 0x0000, 0xC618, 0x8410, 0x7BEF, 0x31A6 }) CHECK(soft_key_light(static_cast<std::uint16_t>(dark)) == Colour{});
    CHECK((soft_key_light(0xF800) == Colour{ 255, 0, 0 }) && (soft_key_light(0x07E0) == Colour{ 0, 255, 0 }));
    CHECK((soft_key_light(0x001F) == Colour{ 0, 0, 255 }) && (soft_key_light(0xFFE0) == Colour{ 255, 255, 0 }));
    const auto dark_green = soft_key_light(0x0400); // VT colour 2
    CHECK(dark_green.green > 0 && dark_green.green < 128 && dark_green.red == 0 && dark_green.blue == 0);

    // Chain order F7-F12, F6-F1; key LEDs 16 bit R G B, strip 8 bit G R B
    Lights lights;
    lights.keys[6] = { 255, 0, 0 };  // F7
    lights.keys[5] = { 0, 255, 0 };  // F6
    lights.keys[0] = { 0, 0, 255 };  // F1
    lights.strip[0] = { 255, 0, 0 };
    const auto bytes = key_bytes(lights, 100);
    CHECK(bytes[0] == 0x11 && bytes[1] == 0x00 && bytes[2] == 0x10 && bytes[3] == 0x00);
    CHECK(bytes[6 * 6 + 2] == 0x11 && bytes[11 * 6 + 4] == 0x11 && bytes[6 * 6] == 0x10);
    const auto strip = strip_bytes(lights, 100);
    CHECK(strip[0] == 0 && strip[1] == STRIP_LIMIT && strip[2] == 0 && strip[4] == 0);
    CHECK(strip_bytes(lights, 0)[1] == 0 && strip_bytes(lights, 10)[1] == 2 && key_bytes(lights, 0)[0] == 0x10);
    for (int brightness = 0; brightness <= 100; brightness += 10) {
        const auto white = key_bytes(test_lights(LightTest::White, 0), brightness);
        CHECK(((white[0] << 8) | white[1]) - 0x1000 <= KEY_PWM_LIMIT);
    }

    // The running light visits every LED once
    int lit = 0;
    for (int step = 0; step < LIGHT_COUNT; ++step) {
        const auto chase = test_lights(LightTest::Chase, step);
        for (const auto &light : chase.keys) lit += light == WHITE;
        for (const auto &light : chase.strip) lit += light == WHITE;
        CHECK(lit == step + 1);
    }
    CHECK(page_lights(LightTest::Off, 0, 1U << 2).keys[2] == WHITE && page_lights(LightTest::Off, 0, 0).keys[2] == Colour{});
    CHECK(page_lights(LightTest::Off, 0, 0).strip[5] == WHITE && (page_lights(LightTest::Red, 0, 0).strip[5] == Colour{ 255, 0, 0 }));
    std::cout << "PASS: keypad keys, debouncing, LED frame and the shared press\n";
}
'''
with tempfile.TemporaryDirectory(prefix="isovt-keypad-") as directory:
    cpp = Path(directory) / "test.cpp"
    cpp.write_text(code)
    executable = Path(directory) / "test"
    subprocess.run([os.environ.get("CXX", "c++"), "-std=c++20", "-Wall", "-I", str(root / "main"), str(cpp), "-o", str(executable)], check=True)
    subprocess.run([str(executable)], check=True)
