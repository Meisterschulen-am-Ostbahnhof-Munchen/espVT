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

static_assert(soft_key_designator_size(480, SoftKeySize::Small) == 60);
static_assert(soft_key_designator_size(480, SoftKeySize::Bordered) == 72);
static_assert(soft_key_designator_size(480, SoftKeySize::Full) == 80);
static_assert(soft_key_designator_size(600, SoftKeySize::Small) == 75);
static_assert(soft_key_designator_size(600, SoftKeySize::Bordered) == 92);
static_assert(soft_key_designator_size(600, SoftKeySize::Full) == 100);
static_assert(soft_key_designator_size(800, SoftKeySize::Small) == 100);
static_assert(soft_key_designator_size(800, SoftKeySize::Bordered) == 125);
static_assert(soft_key_designator_size(800, SoftKeySize::Full) == 133);
int main() { std::puts("Mask layout tests passed"); }
"""
with tempfile.TemporaryDirectory() as directory:
    path = Path(directory) / "test.cpp"
    path.write_text(program)
    subprocess.run(["c++", "-std=c++17", "-Wall", "-Wextra", "-Werror", "-I", str(root / "main"), str(path), "-o", directory + "/test"], check=True)
    subprocess.run([directory + "/test"], check=True)
