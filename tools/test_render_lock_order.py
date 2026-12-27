"""Exercise the real render-request function with concurrent CAN/touch callers.

Run with Python 3 and a host C++ compiler. No ESP hardware is needed.
"""

from pathlib import Path
import os
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
source = (root / "main/isobus_terminal_server.cpp").read_text()
start = source.index("bool render_working_set(", source.index("void working_set_render_task("))
function = source[start:source.index("std::uint32_t terminal_identity_number()", start)]

prefix = r"""
#include <atomic>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>
namespace isobus { struct VirtualTerminalServerManagedWorkingSet {}; }
using WS = std::shared_ptr<isobus::VirtualTerminalServerManagedWorkingSet>;
using List = std::vector<WS>;
namespace vt_scene_renderer { bool is_menu_open() { return true; } }
namespace user_layout { bool is_open() { return false; } }
namespace aux_n { void refresh_catalog(const WS &, const List &) {} }
std::mutex render_request_mutex;
std::recursive_mutex list_mutex;
std::atomic<bool> touch_requested_list{false};
thread_local bool touch_thread = false;
struct Server {
    List get_all_working_sets() {
        if (touch_thread) touch_requested_list.store(true);
        std::lock_guard<std::recursive_mutex> lock(list_mutex);
        return {};
    }
    WS get_ui_active_working_set() { return nullptr; } // the working set of the input is in front
    List get_renderable_working_sets() {
        std::lock_guard<std::recursive_mutex> lock(list_mutex);
        return {};
    }
} server;
Server *terminal_server = &server;
void *working_set_render_task_handle = &server;
WS pending_render_working_set;
List pending_render_working_sets, pending_auxiliary_working_sets;
std::atomic<int> notifications{0};
void xTaskNotifyGive(void *) { ++notifications; }
"""

suffix = r"""
int main() {
    auto ws = std::make_shared<isobus::VirtualTerminalServerManagedWorkingSet>();
    std::unique_lock<std::recursive_mutex> can_callback_lock(list_mutex);
    std::thread touch([&] { touch_thread = true; render_displayed_working_set(ws); });
    while (!touch_requested_list.load()) std::this_thread::yield();
    // CAN repaint callback is invoked with the working-set list locked.
    render_working_set(ws);
    can_callback_lock.unlock();
    touch.join();
    return notifications == 2 ? 0 : 1;
}
"""

with tempfile.TemporaryDirectory(prefix="isovt-lock-test-") as directory:
    directory = Path(directory)
    for name, body in [("fixed", function), ("old-order", function.replace(
        "    // CAN repaint callbacks", "    std::unique_lock<std::mutex> old_lock(render_request_mutex);\n    // CAN repaint callbacks"
    ).replace("        std::lock_guard<std::mutex> lock(render_request_mutex);", ""))]:
        cpp = directory / f"{name}.cpp"
        executable = directory / name
        cpp.write_text(prefix + body + suffix)
        subprocess.run([os.environ.get("CXX", "c++"), "-std=c++17", "-pthread",
                        str(cpp), "-o", str(executable)], check=True)
        try:
            subprocess.run([str(executable)], check=True, timeout=3)
        except subprocess.TimeoutExpired:
            if name == "fixed":
                raise AssertionError("Render request deadlocked")
            print("PASS: old lock order reproduces the deadlock")
        else:
            if name == "old-order":
                raise AssertionError("Negative control did not reproduce the deadlock")
            print("PASS: concurrent CAN repaint and touch render finish")

# Object tree locks (main/object_tree_lock.hpp): the CAN thread deletes a pool
# under the tree lock while it holds the working-set list lock; the render task
# holds several tree locks for a frame, also nested ones; the touch task looks
# objects up one at a time. Lock order: list lock, then tree locks.
stub_header = r"""
#pragma once
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
namespace isobus {
struct VTObject {};
class VirtualTerminalServerManagedWorkingSet {
public:
    std::unique_lock<std::mutex> lock_object_tree() { return std::unique_lock<std::mutex>(treeMutex); }
    std::shared_ptr<VTObject> get_object_by_id(std::uint16_t id) {
        const auto found = tree.find(id);
        return (found == tree.end()) ? nullptr : found->second;
    }
    std::shared_ptr<VTObject> get_working_set_object() { return get_object_by_id(0); }
    // As the server's clear_object_pool_data() and join_parsing_thread()
    void replace_pool() {
        const std::lock_guard<std::mutex> lock(treeMutex);
        tree.clear();
        for (std::uint16_t id = 0; id < 50; ++id) tree[id] = std::make_shared<VTObject>();
    }
    std::map<std::uint16_t, std::shared_ptr<VTObject>> tree;
private:
    std::mutex treeMutex;
};
}
"""

tree_test = r"""
#include "object_tree_lock.hpp"
#include <cstdlib>
#include <atomic>
#include <cstdio>
#include <thread>
#include <vector>
using WS = std::shared_ptr<isobus::VirtualTerminalServerManagedWorkingSet>;
std::recursive_mutex list_mutex;
std::mutex scene_mutex;
std::atomic<int> step{0};
void wait_for(int value) { while (step.load() < value) std::this_thread::yield(); }

int main() {
    std::vector<WS> sets{ std::make_shared<isobus::VirtualTerminalServerManagedWorkingSet>(),
                          std::make_shared<isobus::VirtualTerminalServerManagedWorkingSet>() };
    for (auto &ws : sets) ws->replace_pool();

    std::thread can([&] {
        for (int i = 0; i < 2000; ++i) {
            if (i == 0) wait_for(1);
            const std::lock_guard<std::recursive_mutex> update(list_mutex);
            if (i == 0) step = 2;
            sets[i % 2]->replace_pool();
        }
    });
    std::thread render([&] {
        for (int i = 0; i < 500; ++i) {
            object_tree_lock::Guard trees(sets[0]);
            trees.add_all(sets);
            if (i == 0) { step = 1; wait_for(2); }
            // A Graphics Context operation inside the frame locks its tree again
            const object_tree_lock::Guard nested(sets[1]);
            const std::lock_guard<std::mutex> scene(scene_mutex);
            if (!object_tree_lock::Guard::is_held(sets[0].get())) std::abort();
#ifdef WAIT_FOR_LIST_LOCK
            // Forbidden: the CAN thread holds the list lock and waits for this tree
            const std::lock_guard<std::recursive_mutex> list(list_mutex);
#endif
            std::size_t count = 0;
            for (const auto &entry : sets[0]->tree) count += entry.second ? 1 : 0;
            if (count != 50) std::abort();
        }
    });
    std::thread touch([&] {
        for (int i = 0; i < 2000; ++i) {
            if (!object_tree_lock::find(sets[i % 2], 7) || !object_tree_lock::working_set_object(sets[i % 2])) std::abort();
        }
        const std::lock_guard<std::recursive_mutex> list(list_mutex);
    });
    can.join();
    render.join();
    touch.join();
    return 0;
}
"""

with tempfile.TemporaryDirectory(prefix="isovt-tree-lock-test-") as directory:
    directory = Path(directory)
    stub_directory = directory / "isobus/isobus"
    stub_directory.mkdir(parents=True)
    (stub_directory / "isobus_virtual_terminal_server_managed_working_set.hpp").write_text(stub_header)
    cpp = directory / "tree_lock.cpp"
    cpp.write_text(tree_test)
    for name, defines in [("tree-locks", []), ("tree-locks-list-inside", ["-DWAIT_FOR_LIST_LOCK"])]:
        executable = directory / name
        subprocess.run([os.environ.get("CXX", "c++"), "-std=c++17", "-pthread", "-I", str(directory),
                        "-I", str(root / "main"), *defines, str(cpp), "-o", str(executable)], check=True)
        try:
            subprocess.run([str(executable)], check=True, timeout=10)
        except subprocess.TimeoutExpired:
            if name == "tree-locks":
                raise AssertionError("Object tree locks deadlocked")
            print("PASS: waiting for the list lock inside a tree lock reproduces the deadlock")
        else:
            if name == "tree-locks-list-inside":
                raise AssertionError("Negative control did not reproduce the deadlock")
            print("PASS: CAN pool deletion, render frame with nested tree locks and touch lookups finish")
