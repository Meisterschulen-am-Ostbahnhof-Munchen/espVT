"""Test how the press of a Button or Key ends (ISO 11783-6 4.6.18): released, aborted by sliding off, erased.

Slices finish_key_press() and check_key_press() from main/isobus_terminal_server.cpp and is_target_at() from
main/vt_scene_renderer.cpp and runs them on the host.
"""
from pathlib import Path
import os
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
server = (root / "main/isobus_terminal_server.cpp").read_text()
renderer = (root / "main/vt_scene_renderer.cpp").read_text()
press = server[server.index("void finish_key_press("):]
press = press[:press.index("#endif")]
at = renderer[renderer.index("bool is_target_at("):renderer.index("bool is_menu_open()")]

prefix = r'''
#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <memory>
#include <mutex>
#include <vector>
#define ESP_LOGD(...)
namespace isobus {
constexpr std::uint16_t NULL_OBJECT_ID = 0xFFFF;
struct ControlFunction {};
struct VirtualTerminalServerManagedWorkingSet {
    std::shared_ptr<ControlFunction> get_control_function() { return std::make_shared<ControlFunction>(); }
};
struct VirtualTerminalBase { enum class VTVersion { Version6, Version7 }; enum class KeyActivationCode : std::uint8_t { ButtonUnlatchedOrReleased, ButtonPressedOrLatched, ButtonStillHeld, ButtonPressAborted }; };
enum class EventID { OnKeyRelease, OnKeyPressAborted };
}
using WS = std::shared_ptr<isobus::VirtualTerminalServerManagedWorkingSet>;
using Code = isobus::VirtualTerminalBase::KeyActivationCode;
namespace vt_scene_renderer {
enum class HitKind { None, Button, SoftKey, Input };
struct HitTarget { HitKind kind = HitKind::None; std::uint16_t object_id = 0xFFFF, parent_id = 0xFFFF; std::uint8_t key_code = 0; std::uint64_t working_set_name = 0; };
struct ScreenRect { int x, y, width, height; HitTarget target; };
std::mutex hit_targets_mutex;
std::vector<ScreenRect> hit_targets;
void set_pressed_object(std::uint16_t) {}
''' + at + r'''
}
namespace object_tree_lock { std::shared_ptr<int> find(const WS &, std::uint16_t) { return std::make_shared<int>(1); } }
std::vector<Code> sent;
int macros = 0, abort_macros = 0;
struct Server {
    isobus::VirtualTerminalBase::VTVersion version = isobus::VirtualTerminalBase::VTVersion::Version6;
    isobus::VirtualTerminalBase::VTVersion get_version() const { return version; }
    bool send_button_activation_message(Code code, int, int, int, std::shared_ptr<isobus::ControlFunction>) { sent.push_back(code); return true; }
    bool send_soft_key_activation_message(Code code, int, int, int, std::shared_ptr<isobus::ControlFunction>) { sent.push_back(code); return true; }
    void process_operator_macro(std::shared_ptr<int>, isobus::EventID event, WS) { ++(event == isobus::EventID::OnKeyRelease ? macros : abort_macros); }
};
auto terminal_server = std::make_shared<Server>();
std::mutex touch_mutex;
vt_scene_renderer::HitTarget pressed_target;
std::weak_ptr<isobus::VirtualTerminalServerManagedWorkingSet> pressed_working_set;
std::uint32_t last_key_held_timestamp_ms = 0;
std::uint16_t touch_x = 0, touch_y = 0;
void render_displayed_working_set(const WS &) {}
'''

test = r'''
#define CHECK(condition) do { if (!(condition)) { std::cerr << "line " << __LINE__ << ": " #condition "\n"; std::exit(1); } } while (false)
using namespace vt_scene_renderer;
int main() {
    const auto set = std::make_shared<isobus::VirtualTerminalServerManagedWorkingSet>();
    const HitTarget button{ HitKind::Button, 10, 1000, 1, 0 };
    const auto press_at = [&](int x) {
        hit_targets = { { 100, 100, 50, 50, button } };
        pressed_target = button; pressed_working_set = set; touch_x = x; touch_y = 120; sent.clear(); macros = 0; abort_macros = 0;
    };
    // Normal release; the second one sends nothing
    press_at(120);
    check_key_press(false, 0, 0);
    check_key_press(true, 121, 121);
    CHECK(sent.empty());
    finish_key_press(Code::ButtonUnlatchedOrReleased);
    finish_key_press(Code::ButtonUnlatchedOrReleased);
    CHECK(sent == std::vector<Code>{ Code::ButtonUnlatchedOrReleased } && macros == 1);

    // A little over the edge is still on it, further away aborts, without the release macro
    press_at(148);
    check_key_press(true, 155, 120);
    CHECK(sent.empty());
    check_key_press(true, 170, 120);
    CHECK(sent == std::vector<Code>{ Code::ButtonPressAborted } && macros == 0 && abort_macros == 1);
    check_key_press(true, 120, 120);
    finish_key_press(Code::ButtonUnlatchedOrReleased);
    CHECK(sent.size() == 1);

    // Erased, moved away, or on another mask while held: released
    press_at(120);
    hit_targets.clear();
    check_key_press(false, 0, 0);
    CHECK(sent == std::vector<Code>{ Code::ButtonUnlatchedOrReleased } && macros == 1);
    press_at(120);
    hit_targets[0].x = 400;
    check_key_press(true, 121, 120);
    CHECK(sent == std::vector<Code>{ Code::ButtonUnlatchedOrReleased });
    press_at(120);
    hit_targets[0].target.parent_id = 1001;
    check_key_press(false, 0, 0);
    CHECK(sent == std::vector<Code>{ Code::ButtonUnlatchedOrReleased });

    // From VT version 7 on, an erased one is aborted as well
    terminal_server->version = isobus::VirtualTerminalBase::VTVersion::Version7;
    press_at(120);
    hit_targets.clear();
    check_key_press(false, 0, 0);
    CHECK(sent == std::vector<Code>{ Code::ButtonPressAborted } && macros == 0 && abort_macros == 1);

    // Nothing held
    check_key_press(true, 500, 500);
    CHECK(sent.size() == 1);
    std::cout << "PASS: Button and Key presses end as released or aborted\n";
}
'''
with tempfile.TemporaryDirectory(prefix="isovt-key-press-") as directory:
    cpp = Path(directory) / "test.cpp"
    cpp.write_text(prefix + press + test)
    executable = Path(directory) / "test"
    subprocess.run([os.environ.get("CXX", "c++"), "-std=c++20", "-Wall", str(cpp), "-o", str(executable)], check=True)
    subprocess.run([str(executable)], check=True)
