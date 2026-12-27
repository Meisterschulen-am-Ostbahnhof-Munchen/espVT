"""Test how objects of another working set are drawn (External Object Pointer, ISO 11783-6 4.6.11.6).

Slices the drawing helpers and plan_partial_redraw() from main/vt_scene_renderer.cpp and runs them on
the host. The stub of the VT server says which reference is valid; the rules are tested in AgIsoStack++.
"""
from pathlib import Path
import os
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
source = (root / "main/vt_scene_renderer.cpp").read_text()


def part(begin, end, after=0):
    start = source.index(begin, after)
    return source[start:source.index(end, start)]


state = part("std::uint32_t rect_key(", "std::set<std::pair<std::uint64_t, std::uint16_t>> shown_external_objects")
context = part("struct RenderContext\n{", "std::uint16_t to_rgb565(")
lookup = part("std::shared_ptr<isobus::VTObject> find_object(", "std::uint16_t colour_attribute(")
drawing = part("class ExternalOwnerScope\n", "void render_object_content(")
keys = part("struct KeyReference\n", "void render_soft_keys(")
plan = part("const ObjectTree *external_owner_tree(", "std::uint16_t soft_key_mask_of(")

prefix = r'''
#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace isobus {
enum class VirtualTerminalObjectType { DataMask, SoftKeyMask, Container, Key, OutputString, ObjectPointer, ExternalReferenceNAME, ExternalObjectPointer };
constexpr std::uint16_t NULL_OBJECT_ID = 0xFFFF;
struct VTObject {
    VTObject(std::uint16_t id, VirtualTerminalObjectType type) : id(id), type(type) {}
    virtual ~VTObject() = default;
    std::uint16_t get_id() const { return id; }
    VirtualTerminalObjectType get_object_type() const { return type; }
    std::size_t get_number_macros() const { return macros; }
    std::uint16_t get_number_children() const { return static_cast<std::uint16_t>(children.size()); }
    std::uint16_t get_child_id(std::uint16_t index) const { return children[index]; }
    std::uint16_t id;
    VirtualTerminalObjectType type;
    std::size_t macros = 0;
    std::vector<std::uint16_t> children;
};
struct ObjectPointer : VTObject {
    ObjectPointer(std::uint16_t id, std::uint16_t value) : VTObject(id, VirtualTerminalObjectType::ObjectPointer), value(value) {}
    std::uint16_t get_value() const { return value; }
    std::uint16_t value;
};
struct ExternalReferenceNAME : VTObject {
    ExternalReferenceNAME(std::uint16_t id, std::uint64_t name) : VTObject(id, VirtualTerminalObjectType::ExternalReferenceNAME), name(name) {}
    std::uint64_t get_name() const { return name; }
    std::uint64_t name;
};
struct ExternalObjectPointer : VTObject {
    ExternalObjectPointer(std::uint16_t id, std::uint16_t fallback, std::uint16_t reference, std::uint16_t external) :
      VTObject(id, VirtualTerminalObjectType::ExternalObjectPointer), fallback(fallback), reference(reference), external(external) {}
    std::uint16_t get_default_object_id() const { return fallback; }
    std::uint16_t get_external_reference_name_id() const { return reference; }
    std::uint16_t get_external_object_id() const { return external; }
    std::uint16_t fallback, reference, external;
};
struct NAME { std::uint64_t value; std::uint64_t get_full_name() const { return value; } };
struct ControlFunction {
    NAME name;
    std::uint8_t address;
    NAME get_NAME() const { return name; }
    std::uint8_t get_address() const { return address; }
};
struct VirtualTerminalServerManagedWorkingSet {
    std::shared_ptr<ControlFunction> control_function;
    std::map<std::uint16_t, std::shared_ptr<VTObject>> tree;
    std::shared_ptr<ControlFunction> get_control_function() const { return control_function; }
    const std::map<std::uint16_t, std::shared_ptr<VTObject>> &get_object_tree() const { return tree; }
};
using WS = std::shared_ptr<VirtualTerminalServerManagedWorkingSet>;
constexpr std::uint16_t DEFINITION = 700;
bool reference_valid = true;
struct VirtualTerminalServer {
    struct ExternalObject { WS workingSet; std::shared_ptr<VTObject> object; std::uint16_t definitionObjectID = NULL_OBJECT_ID; };
    static bool get_external_object(const WS &user, const ExternalObjectPointer &pointer, VirtualTerminalObjectType parent,
                                    const std::vector<WS> &sets, ExternalObject &external) {
        const auto reference = std::static_pointer_cast<ExternalReferenceNAME>(user->tree.at(pointer.reference));
        for (const auto &set : sets) {
            const auto found = set->tree.find(pointer.external);
            if (reference_valid && (set->control_function->name.value == reference->name) && (found != set->tree.end()) &&
                ((parent == VirtualTerminalObjectType::SoftKeyMask) == (found->second->type == VirtualTerminalObjectType::Key))) {
                external = { set, found->second, DEFINITION };
                return true;
            }
        }
        return false;
    }
};
}
using isobus::NULL_OBJECT_ID;
using isobus::WS;
using Type = isobus::VirtualTerminalObjectType;
using ObjectTree = std::map<std::uint16_t, std::shared_ptr<isobus::VTObject>>;
struct ScreenRect {};
namespace lcd_panel {
struct Rect { int x, y, width, height; };
bool supports_partial_present() { return true; }
int frame_generation() { return 0; }
}
namespace board { constexpr int LCD_WIDTH = 1280, LCD_HEIGHT = 800; }
namespace vt_view { bool is_touch_failed() { return false; } }
namespace vt_scene_renderer { constexpr std::uint8_t DISPLAYED_WORKING_SET = 0xFF; bool is_input_editor_open() { return false; } }
constexpr std::size_t MAX_PARTIAL_RECTS = 8;
constexpr long MAX_PARTIAL_AREA_PERCENT = 60;
struct { bool show_diagnostics = false; } terminal_settings;
struct { const void *working_set = nullptr; std::uint16_t data_mask = 0, soft_key_mask = 0; std::size_t object_count = 0; int frame_generation = 0; bool valid = false; } last_scene;
std::mutex change_mutex;
std::set<std::pair<std::uint8_t, std::uint16_t>> changed_objects, advanced_animations;
bool full_redraw_requested = false, repeat_last_update_requested = false, flash_redraw_requested = false, static_drawing = false;
std::map<std::uint32_t, std::vector<lcd_panel::Rect>> flash_rects;
std::vector<lcd_panel::Rect> last_partial_rects;
std::vector<WS> frame_object_owners;
const isobus::VirtualTerminalServerManagedWorkingSet *frame_main_working_set = nullptr;
std::atomic<std::uint16_t> pressed_object_id{ 0xFFFF };
std::atomic<std::uint64_t> pressed_working_set_name{ 0 };
std::uint64_t working_set_name(const WS &set) { return set ? set->control_function->name.value : 0; }
'''

middle = r'''
struct Drawn { std::uint64_t owner; std::uint16_t id; std::uint16_t parent; bool names_owner; std::uint32_t rect_owner; int clip_right; };
std::vector<Drawn> drawn;
void render_external_object(RenderContext &, const std::shared_ptr<isobus::ExternalObjectPointer> &, int, int, int);
void render_object(RenderContext &context, const std::shared_ptr<isobus::VTObject> &object, int x, int y, int depth) {
    if (!object || (depth > 20)) return;
    if (object->type == Type::ExternalObjectPointer) {
        render_external_object(context, std::static_pointer_cast<isobus::ExternalObjectPointer>(object), x, y, depth);
        return;
    }
    drawn.push_back({ working_set_name(context.working_set), object->id, context.data_mask_id, context.user_layout, rect_owner, context.target_clip_right });
    object_rects[rect_key(rect_owner, object->id)].push_back({ x, y, 10, 10 });
    for (const auto child : object->children) render_object(context, find_object(context.object_tree, child), x, y, depth + 1);
}
'''

test = r'''
#define CHECK(condition) do { if (!(condition)) { std::cerr << "line " << __LINE__ << ": " #condition "\n"; std::exit(1); } } while (false)

template <typename T, typename... Args> void add(const WS &set, std::uint16_t id, Args... args) { set->tree[id] = std::make_shared<T>(id, args...); }

WS make(std::uint64_t name, std::uint8_t address) {
    auto set = std::make_shared<isobus::VirtualTerminalServerManagedWorkingSet>();
    set->control_function = std::make_shared<isobus::ControlFunction>(isobus::ControlFunction{ { name }, address });
    return set;
}

int main() {
    const auto user = make(0xA1, 0x81), owner = make(0xB2, 0x82), stranger = make(0xC3, 0x83);
    // The same object IDs in both pools
    add<isobus::VTObject>(user, 10, Type::OutputString);
    add<isobus::VTObject>(user, 11, Type::Key);
    add<isobus::ExternalReferenceNAME>(user, 20, 0xB2);
    add<isobus::ExternalObjectPointer>(user, 30, 10, 20, 12);
    add<isobus::ExternalObjectPointer>(user, 31, 11, 20, 11);
    add<isobus::ObjectPointer>(user, 32, 31);
    add<isobus::VTObject>(owner, 10, Type::OutputString);
    add<isobus::VTObject>(owner, 11, Type::Key);
    add<isobus::VTObject>(owner, 12, Type::Container);
    owner->tree[12]->children = { 10, 13 };
    add<isobus::VTObject>(owner, 13, Type::OutputString);
    add<isobus::ObjectPointer>(owner, 14, 10);
    frame_object_owners = { user, owner, stranger };
    frame_main_working_set = user.get();
    std::vector<ScreenRect> targets;
    RenderContext context = { .working_set = user, .object_tree = user->tree, .data_mask_id = 1000, .targets = targets };
    context.target_clip_right = 77;

    // The object and its children come from the owner, with the definition as parent
    render_object(context, user->tree[10], 100, 0, 0);
    render_object(context, user->tree[30], 300, 0, 0);
    CHECK(drawn.size() == 4);
    CHECK(drawn[0].owner == 0xA1 && drawn[0].parent == 1000 && !drawn[0].names_owner && drawn[0].rect_owner == 0);
    for (int index = 1; index < 4; ++index) {
        CHECK(drawn[index].owner == 0xB2 && drawn[index].parent == isobus::DEFINITION && drawn[index].names_owner);
        CHECK(drawn[index].rect_owner == 0x83 && drawn[index].clip_right == 77);
    }
    CHECK(rect_owner == 0);
    CHECK(external_addresses == std::set<std::uint8_t>{ 0x82 });
    CHECK((external_objects == std::set<std::pair<std::uint64_t, std::uint16_t>>{ { 0xB2, 12 } }));

    // Only the owner's Button or Key is shown pressed, not the own one with the same ID
    const isobus::VirtualTerminalServer::ExternalObject external{ owner, owner->tree[12], isobus::DEFINITION };
    const auto owner_context = external_context(context, external);
    pressed_object_id = 10;
    CHECK(is_pressed(context, 10) && !is_pressed(owner_context, 10));
    pressed_working_set_name = 0xB2;
    CHECK(!is_pressed(context, 10) && is_pressed(owner_context, 10));

    // Partial redraw keeps the objects of both pools apart
    last_scene.working_set = user.get();
    last_scene.object_count = user->tree.size();
    last_scene.valid = true;
    std::vector<lcd_panel::Rect> rects;
    const auto plan = [&](std::set<std::pair<std::uint8_t, std::uint16_t>> changes) {
        changed_objects = std::move(changes);
        rects.clear();
        return plan_partial_redraw(user, user->tree, 0, 0, rects);
    };
    CHECK(plan({ { 0x81, 10 } }) && rects.size() == 1 && rects[0].x == 99);
    CHECK(plan({ { 0x82, 10 } }) && rects.size() == 1 && rects[0].x == 299);
    CHECK(plan({ { 0x81, 10 }, { 0x82, 10 } }) && rects.size() == 2);
    CHECK(plan({ { 0x81, 10 }, { 0x83, 10 } }) && rects.size() == 1); // no pointer refers to 0x83
    CHECK(!plan({ { 0x81, 10 }, { 0x82, 14 } })); // an Object Pointer of the owner
    CHECK(!plan({ { 0x81, 10 }, { 0x82, 700 } })); // e.g. its definition: the reference can become valid
    CHECK(!plan({ { 0x81, 30 } }));
    advanced_animations = { { 0x82, 12 } };
    CHECK(plan({}) && rects.size() == 1 && rects[0].x == 299);

    // Keys: from the owner, directly or behind an own Object Pointer
    for (const std::uint16_t id : { 31, 32 }) {
        const auto key = find_key(context, id);
        CHECK(key.key == owner->tree[11]);
        draw_in_key_context(context, key, 1001, [&](RenderContext &key_context, std::uint16_t parent) {
            CHECK(key_context.working_set == owner && parent == isobus::DEFINITION && rect_owner == 0x83);
        });
    }
    const auto own_key = find_key(context, 11);
    CHECK(own_key.key == user->tree[11] && !own_key.external.object);
    draw_in_key_context(context, own_key, 1001, [&](RenderContext &key_context, std::uint16_t parent) {
        CHECK(&key_context == &context && parent == 1001 && rect_owner == 0);
    });
    CHECK(!find_key(context, 30).key); // no Key

    // Without a valid reference the default object of the own pool is shown, but
    // the owner's changes still count, as they can make the reference valid
    isobus::reference_valid = false;
    external_addresses.clear();
    external_objects.clear();
    drawn.clear();
    render_object(context, user->tree[30], 300, 0, 0);
    CHECK(drawn.size() == 1 && drawn[0].owner == 0xA1 && drawn[0].id == 10 && !drawn[0].names_owner);
    CHECK(external_objects.empty() && external_addresses.count(0x82) == 1);
    CHECK(find_key(context, 31).key == user->tree[11]);

    // Two working sets that show each other end at the depth limit
    isobus::reference_valid = true;
    add<isobus::ExternalReferenceNAME>(owner, 20, 0xA1);
    add<isobus::ExternalObjectPointer>(owner, 40, NULL_OBJECT_ID, 20, 50);
    owner->tree[12]->children = { 40 };
    add<isobus::VTObject>(user, 50, Type::Container);
    user->tree[50]->children = { 30 };
    drawn.clear();
    render_object(context, user->tree[50], 0, 0, 0);
    CHECK(drawn.size() > 2 && drawn.size() < 20 && drawn[2].owner == 0xA1 && drawn[2].rect_owner == 0);
    std::cout << "PASS: external objects\n";
    return 0;
}
'''

with tempfile.TemporaryDirectory(prefix="isovt-external-") as directory:
    cpp = Path(directory) / "test.cpp"
    cpp.write_text(prefix + state + context + lookup + middle + drawing + keys + plan + test)
    executable = Path(directory) / "test"
    subprocess.run([os.environ.get("CXX", "c++"), "-std=c++20", "-Wall", "-fsanitize=address,undefined", str(cpp), "-o", str(executable)], check=True)
    subprocess.run([str(executable)], check=True)
