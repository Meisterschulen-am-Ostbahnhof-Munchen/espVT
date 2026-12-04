"""Test the User-Layout model (main/user_layout_model.hpp) on the host.

Window Cell geometry and fit checks, Key Cell allocation, the operator's
mapping with its NVS format and the size changes of ISO 11783-6 4.7.16, and the
packing and coalescing of VT On User-Layout Hide/Show messages (H.20).
The header has no ESP-IDF dependencies, so it is compiled as it is.
Run with Python 3 and a host C++17 compiler. No ESP hardware is needed.
"""
from pathlib import Path
import os
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]

test = r'''
#include "user_layout_model.hpp"
#include <cassert>
#include <cstdio>

using namespace user_layout;

static Entry window(std::uint64_t name, std::uint16_t id, int cell, int width, int height)
{
    Entry entry;
    entry.kind = Kind::Window;
    entry.name = name;
    entry.object_id = id;
    entry.cell = static_cast<std::uint8_t>(cell);
    entry.width = static_cast<std::uint8_t>(width);
    entry.height = static_cast<std::uint8_t>(height);
    return entry;
}

static Entry key_group(std::uint64_t name, std::uint16_t id, int cell, int keys)
{
    Entry entry = window(name, id, cell, keys, 1);
    entry.kind = Kind::KeyGroup;
    return entry;
}

static void geometry()
{
    // 4.7.5 rounds down; 4.7.6 example: 200 x 200 gives 100 x 33.
    assert(window_cell_size(200, 200).width == 100 && window_cell_size(200, 200).height == 33);
    assert(window_cell_size(480, 480).width == 240 && window_cell_size(480, 480).height == 80);
    assert(window_cell_size(600, 600).width == 300 && window_cell_size(600, 600).height == 100);
    assert(window_cell_column(5) == 1 && window_cell_row(5) == 2 && window_cell_index(1, 2) == 5);

    assert(window_fits(0, 2, 6));   // the whole grid
    assert(!window_fits(1, 2, 1));  // right column, two wide
    assert(window_fits(10, 1, 1));
    assert(!window_fits(10, 1, 2)); // last row, two high
    assert(!window_fits(0, 0, 1) && !window_fits(0, 1, 0));
    assert(!window_fits(0, 3, 1) && !window_fits(0, 1, 7));
    assert(!window_fits(12, 1, 1) && !window_fits(-1, 1, 1));

    assert(key_group_fits(11, 1) && !key_group_fits(11, 2));
    assert(key_group_fits(8, 4) && !key_group_fits(9, 4));
    assert(!key_group_fits(0, 0) && !key_group_fits(0, 5));

    assert((covered_cells(window(1, 1, 2, 2, 2)) == std::vector<int>{ 2, 3, 4, 5 }));
    assert((covered_cells(window(1, 1, 7, 1, 3)) == std::vector<int>{ 7, 9, 11 }));
    assert((covered_cells(key_group(1, 1, 4, 3)) == std::vector<int>{ 4, 5, 6 }));
    assert(covered_cells(window(1, 1, 1, 2, 1)).empty());
}

static void mapping()
{
    Mapping map;
    assert(map.place(window(1, 10, 0, 1, 1)));
    assert(map.place(window(1, 11, 1, 1, 2)));
    assert(!map.place(window(1, 12, 11, 1, 2))); // does not fit: nothing changes
    assert(map.entries().size() == 2);
    assert(map.at(Kind::Window, 3) && (map.at(Kind::Window, 3)->object_id == 11));
    assert(!map.at(Kind::KeyGroup, 0));

    // A 2 x 1 Window Mask at cell 0 replaces both objects it covers.
    assert(map.place(window(2, 20, 0, 2, 1)));
    assert(map.entries().size() == 1 && map.at(Kind::Window, 1)->object_id == 20);
    // The same object placed elsewhere moves.
    assert(map.place(window(2, 20, 4, 2, 1)));
    assert(map.entries().size() == 1 && !map.at(Kind::Window, 0));

    // Key Groups and Window Masks don't interfere.
    assert(map.place(key_group(2, 30, 4, 2)));
    assert(map.entries().size() == 2);
    assert(map.place(key_group(3, 31, 5, 1)));
    assert(map.entries().size() == 2 && map.at(Kind::KeyGroup, 5)->object_id == 31 && !map.at(Kind::KeyGroup, 4));

    assert(map.clear_cell(Kind::Window, 5));
    assert(!map.clear_cell(Kind::Window, 5));
    assert(map.entries().size() == 1);
}

static void resize()
{
    // 4.7.16 Table 7
    Mapping map;
    map.place(window(1, 10, 0, 2, 2));
    map.place(window(1, 11, 6, 1, 1));
    assert(map.resize(Kind::Window, 1, 10, 2, 2) == ResizeResult::Unchanged);
    assert(map.resize(Kind::Window, 1, 10, 1, 1) == ResizeResult::Resized); // smaller: frees cells
    assert(!map.at(Kind::Window, 3) && map.at(Kind::Window, 0)->width == 1);
    assert(map.resize(Kind::Window, 1, 10, 1, 3) == ResizeResult::Resized); // larger into empty cells
    assert(map.at(Kind::Window, 4) && map.at(Kind::Window, 4)->object_id == 10);
    assert(map.resize(Kind::Window, 1, 10, 1, 4) == ResizeResult::Removed); // cell 6 is taken
    assert(!map.at(Kind::Window, 0) && map.at(Kind::Window, 6));
    assert(map.resize(Kind::Window, 1, 11, 1, 6) == ResizeResult::Removed); // leaves the grid
    assert(map.entries().empty());

    map.place(key_group(1, 30, 0, 1));
    map.place(key_group(1, 31, 2, 1));
    assert(map.resize(Kind::KeyGroup, 1, 30, 2, 1) == ResizeResult::Resized);
    assert(map.resize(Kind::KeyGroup, 1, 30, 3, 1) == ResizeResult::Removed);
    assert(map.at(Kind::KeyGroup, 2) && !map.at(Kind::KeyGroup, 0));
    assert(map.resize(Kind::KeyGroup, 9, 99, 1, 1) == ResizeResult::Unchanged); // not mapped
}

static void storage()
{
    Mapping map;
    map.place(window(0x8000123456789ABCULL, 0x1234, 3, 1, 2));
    map.place(key_group(0xA00000000000001ULL, 65534, 11, 1));
    const auto data = map.serialize();
    assert(data.size() == 1 + 2 * Mapping::ENTRY_BYTES && data[0] == Mapping::FORMAT_VERSION);
    Mapping restored;
    assert(restored.deserialize(data));
    assert(restored.entries() == map.entries());

    auto bad = data;
    bad[0] = 99;
    assert(!restored.deserialize(bad) && restored.entries().empty());
    bad = data;
    bad.pop_back();
    assert(!restored.deserialize(bad) && restored.entries().empty());
    // Entries that don't fit (or of an unknown kind) are dropped.
    bad = data;
    bad[1 + 12] = 2; // width 2 at cell 3
    bad[1 + Mapping::ENTRY_BYTES] = 7;
    assert(restored.deserialize(bad) && restored.entries().empty());
}

static void packing()
{
    using Bytes = std::array<std::uint8_t, 8>;
    assert((pack_hide_show(0x1234, true) == Bytes{ 0x09, 0x34, 0x12, 1, 0xFF, 0xFF, 0, 0xFF }));
    assert((pack_hide_show(0x1234, false, 0x00AB, true) == Bytes{ 0x09, 0x34, 0x12, 0, 0xAB, 0x00, 1, 0xFF }));
    // NULL second object: its state bit is 0 (H.20).
    assert((pack_hide_show(7, true, NULL_ID, true) == Bytes{ 0x09, 7, 0, 1, 0xFF, 0xFF, 0, 0xFF }));
}

static void tracker()
{
    VisibilityTracker visibility;
    assert(visibility.poll(0).empty());

    // Opening: three objects of two working sets.
    visibility.set_visible({ { 1, 10 }, { 1, 11 }, { 2, 20 } });
    auto messages = visibility.poll(1000);
    assert(messages.size() == 2);
    assert(messages[0].name == 1 && (messages[0].data == pack_hide_show(10, true, 11, true)));
    assert(messages[1].name == 2 && (messages[1].data == pack_hide_show(20, true)));
    assert(visibility.poll(1001).empty());

    // Blank within the interval: coalesced until 200 ms after the last report.
    visibility.set_visible({ { 1, 10 }, { 2, 20 } });
    assert(visibility.poll(1100).empty());
    messages = visibility.poll(1200);
    assert(messages.size() == 1 && (messages[0].data == pack_hide_show(11, false)));

    // A change undone before it is due sends nothing.
    visibility.set_visible({ { 1, 10 }, { 1, 11 }, { 2, 20 } });
    assert(visibility.poll(1300).empty());
    visibility.set_visible({ { 1, 10 }, { 2, 20 } });
    assert(visibility.poll(1450).empty());

    // A working set that is gone gets nothing.
    visibility.forget(2);
    visibility.set_visible({ { 1, 10 } });
    assert(visibility.poll(2000).empty());

    // Closing: everything hidden.
    visibility.set_visible({});
    messages = visibility.poll(2100);
    assert(messages.size() == 1 && (messages[0].data == pack_hide_show(10, false)));
    assert(!visibility.reported_shown(1, 10));

    // Flapping every 10 ms for 1 s: at most 5 reports per object (H.20).
    VisibilityTracker flapping;
    int reports = 0;
    for (std::uint32_t now = 5000; now < 6000; now += 10)
    {
        if (((now / 10) % 2) == 0)
        {
            flapping.set_visible({ { 3, 30 } });
        }
        else
        {
            flapping.set_visible({});
        }
        reports += static_cast<int>(flapping.poll(now).size());
    }
    assert(reports >= 1 && reports <= 5);

    // A message that could not be sent is sent again after the rate limit,
    // for both objects in it, and only until it went out.
    VisibilityTracker retry;
    retry.set_visible({ { 4, 40 }, { 4, 41 } });
    messages = retry.poll(7000);
    assert(messages.size() == 1 && (messages[0].data == pack_hide_show(40, true, 41, true)));
    retry.send_failed(messages[0]);
    assert(!retry.reported_shown(4, 40) && !retry.reported_shown(4, 41));
    assert(retry.poll(7100).empty());
    messages = retry.poll(7200);
    assert(messages.size() == 1 && (messages[0].data == pack_hide_show(40, true, 41, true)));
    assert(retry.reported_shown(4, 40) && retry.reported_shown(4, 41));
    assert(retry.poll(7400).empty());
    // A failed hide is repeated as well
    retry.set_visible({ { 4, 41 } });
    messages = retry.poll(7500);
    assert(messages.size() == 1 && (messages[0].data == pack_hide_show(40, false)));
    retry.send_failed(messages[0]);
    assert(retry.reported_shown(4, 40));
    messages = retry.poll(7700);
    assert(messages.size() == 1 && (messages[0].data == pack_hide_show(40, false)));
    assert(!retry.reported_shown(4, 40));
}

int main()
{
    geometry();
    mapping();
    resize();
    storage();
    packing();
    tracker();
    std::puts("PASS: user layout geometry, fit, key cells, mapping, Table 7, NVS format, H.20");
    return 0;
}
'''

with tempfile.TemporaryDirectory(prefix="isovt-user-layout-test-") as directory:
    binary = str(Path(directory) / "test")
    subprocess.run([os.environ.get("CXX", "c++"), "-std=c++17", "-Wall", "-Wextra", "-Werror",
                    "-I", str(root / "main"), "-x", "c++", "-", "-o", binary],
                   input=test, text=True, check=True)
    subprocess.run([binary], check=True)
