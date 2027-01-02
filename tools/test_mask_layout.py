"""Test the choice of data mask and soft key designator sizes without hardware.

800 x 800 must exist on the 800 px high LCD only. Run with Python 3 and a host
C++ compiler.
"""
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
program = r"""
#include "mask_layout.hpp"
#include <cstdio>
using namespace mask_layout;
// JC8012P4A1C, 1280 x 800
static_assert(next_data_mask_size(480, 800) == 600);
static_assert(next_data_mask_size(600, 800) == 800);
static_assert(next_data_mask_size(800, 800) == 480);
static_assert(valid_data_mask_size(800, 800) == 800);
// Waveshare, 1024 x 600: no 800, not even from a stored setting
static_assert(next_data_mask_size(480, 600) == 600);
static_assert(next_data_mask_size(600, 600) == 480);
static_assert(!is_data_mask_size(800, 600));
static_assert(valid_data_mask_size(800, 600) == 480);
static_assert(valid_data_mask_size(0, 800) == 480 && valid_data_mask_size(500, 800) == 480);

static_assert(displayed_mask_height(480, 800, false) == 800 && displayed_mask_height(480, 800, true) == 480);
static_assert(displayed_mask_height(600, 800, true) == 600 && displayed_mask_height(800, 800, true) == 800);
static_assert(can_be_unscaled(480, 600) && !can_be_unscaled(600, 600) && !can_be_unscaled(800, 800));

static_assert(soft_key_designator_size(480, SoftKeySize::Small) == 60);
static_assert(soft_key_designator_size(480, SoftKeySize::Bordered) == 72);
static_assert(soft_key_designator_size(480, SoftKeySize::Full) == 80);
static_assert(soft_key_designator_size(600, SoftKeySize::Small) == 75);
static_assert(soft_key_designator_size(600, SoftKeySize::Bordered) == 92);
static_assert(soft_key_designator_size(600, SoftKeySize::Full) == 100);
static_assert(soft_key_designator_size(800, SoftKeySize::Small) == 100);
static_assert(soft_key_designator_size(800, SoftKeySize::Bordered) == 125);
static_assert(soft_key_designator_size(800, SoftKeySize::Full) == 133);
// Boxes stay on the LCD, off the mask, and apart from each other
constexpr bool boxes_fit(int mask_left, int mask_height, int lcd_width, int lcd_height)
{
    for (int index = 0; index < WIDGET_BOXES; ++index)
    {
        const Box box = widget_box(index, mask_left, mask_height, 83, lcd_width, lcd_height);
        const int right = box.x + box.width, bottom = box.y + box.height;
        if ((box.width < 200) || (box.height < 100) || (box.x < 83) || (box.y < 0) || (right > lcd_width) ||
            (bottom > lcd_height) || ((right > mask_left) && (box.y < mask_height)))
        {
            return false;
        }
        for (int other = 0; other < index; ++other)
        {
            const Box second = widget_box(other, mask_left, mask_height, 83, lcd_width, lcd_height);
            if ((box.x < second.x + second.width) && (second.x < right) && (box.y < second.y + second.height) && (second.y < bottom))
            {
                return false;
            }
        }
    }
    return true;
}
static_assert(boxes_fit(562, 480, 1280, 800)); // JC8012P4A1C, 480
static_assert(boxes_fit(383, 600, 1280, 800)); // JC8012P4A1C, 600
static_assert(boxes_fit(300, 480, 1024, 600)); // Waveshare, 480
int main() { std::puts("Mask layout tests passed"); }
"""
with tempfile.TemporaryDirectory() as directory:
    path = Path(directory) / "test.cpp"
    path.write_text(program)
    subprocess.run(["c++", "-std=c++17", "-Wall", "-Wextra", "-Werror", "-I", str(root / "main"), str(path), "-o", directory + "/test"], check=True)
    subprocess.run([directory + "/test"], check=True)
