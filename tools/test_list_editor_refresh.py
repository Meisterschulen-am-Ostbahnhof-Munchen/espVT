"""Test that the open list editor takes over changed list items (Change List Item, ISO 11783-6 F.42).

Slices update_input_editor_list() from main/vt_scene_renderer.cpp and runs it on the host.
"""
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
source = (root / "main/vt_scene_renderer.cpp").read_text()
function = source[source.index("void update_input_editor_list("):source.index("bool is_input_editor_open()")]
prefix = r'''
#include <algorithm>
#include <cassert>
#include <cstdint>
#include <mutex>
#include <string>
#include <vector>
enum class InputEditorKind { None, Number, Text, List };
struct EditorListItem { std::string label; std::uint16_t object_id = 0xFFFF; };
struct InputEditorState
{
    bool open = false;
    InputEditorKind kind = InputEditorKind::None;
    std::uint16_t object_id = 0xFFFF;
    std::vector<EditorListItem> list_items;
    std::uint16_t selected_index = 0;
    std::uint64_t working_set_name = 0;
};
std::mutex input_editor_mutex;
InputEditorState input_editor;
'''
test = r'''
int main() {
    input_editor.open = true;
    input_editor.kind = InputEditorKind::List;
    input_editor.object_id = 10;
    input_editor.working_set_name = 0x83;
    input_editor.list_items = { { "A", 0xFFFF }, { "B", 0xFFFF }, { "C", 0xFFFF } };
    input_editor.selected_index = 2;

    // Another object or working set: unchanged
    update_input_editor_list(0x83, 11, { { "X", 0xFFFF } });
    update_input_editor_list(0x84, 10, { { "X", 0xFFFF } });
    assert(input_editor.list_items.size() == 3 && input_editor.list_items[0].label == "A");

    // Item 0 set to the NULL object: the editor shows the new items, the selection stays
    update_input_editor_list(0x83, 10, { { "POZYCJA 1", 0xFFFF }, { "B", 0xFFFF }, { "C", 0xFFFF } });
    assert(input_editor.list_items[0].label == "POZYCJA 1");
    assert(input_editor.selected_index == 2);

    // Fewer items: the selection is clamped
    update_input_editor_list(0x83, 10, { { "A", 0xFFFF } });
    assert(input_editor.list_items.size() == 1 && input_editor.selected_index == 0);

    // A closed editor or another kind of editor is not touched
    input_editor.kind = InputEditorKind::Number;
    update_input_editor_list(0x83, 10, {});
    assert(input_editor.list_items.size() == 1);
    input_editor.kind = InputEditorKind::List;
    input_editor.open = false;
    update_input_editor_list(0x83, 10, {});
    assert(input_editor.list_items.size() == 1);
}
'''
with tempfile.TemporaryDirectory(prefix="isovt-list-editor-test-") as directory:
    binary = str(Path(directory) / "test")
    subprocess.run(["c++", "-std=c++17", "-x", "c++", "-", "-o", binary],
                   input=prefix + function + test, text=True, check=True)
    subprocess.run([binary], check=True)
print("PASS: list editor takes changed items of its own list, keeps the selection, ignores other editors")
