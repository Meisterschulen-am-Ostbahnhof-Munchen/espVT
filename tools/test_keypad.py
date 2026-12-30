"""Test keypad V3: key numbers, debouncing, and that touch and keypad share one press.

Uses main/keypad_matrix.hpp and slices the press functions from main/isobus_terminal_server.cpp.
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
    std::cout << "PASS: keypad keys, debouncing and the shared press\n";
}
'''
with tempfile.TemporaryDirectory(prefix="isovt-keypad-") as directory:
    cpp = Path(directory) / "test.cpp"
    cpp.write_text(code)
    executable = Path(directory) / "test"
    subprocess.run([os.environ.get("CXX", "c++"), "-std=c++20", "-Wall", "-I", str(root / "main"), str(cpp), "-o", str(executable)], check=True)
    subprocess.run([str(executable)], check=True)
