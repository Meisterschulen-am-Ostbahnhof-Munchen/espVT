"""Test the screenshot file name parser from screen_capture.cpp on the host."""
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
source = (root / "main/screen_capture.cpp").read_text()
function = source[source.index("std::uint32_t parse_image_number("):source.index("\n// Next free image number")]
prefix = r'''
#include <cassert>
#include <cstdint>
#include <cstring>
#include <strings.h>
'''
test = r'''
int main() {
    assert(parse_image_number("IMG00001.BMP") == 1);
    assert(parse_image_number("IMG65535.BMP") == 65535);
    // FAT compares names without case: any case of an existing name counts
    assert(parse_image_number("img00042.bmp") == 42);
    assert(parse_image_number("Img00007.Bmp") == 7);
    assert(parse_image_number("iMG00009.BMP") == 9);
    // Other files never block or shift the numbering
    assert(parse_image_number("IMG70000.PNG") == 0);
    assert(parse_image_number("IMG00003.JPG") == 0);
    assert(parse_image_number("IMG00003.BMPX") == 0);
    assert(parse_image_number("IMG0003.BMP") == 0);
    assert(parse_image_number("IMG000003.BMP") == 0);
    assert(parse_image_number("IMG0A003.BMP") == 0);
    assert(parse_image_number("CAPTURE.TMP") == 0);
    assert(parse_image_number("") == 0);
    // Above the 16-bit image number: never written, cannot collide
    assert(parse_image_number("IMG65536.BMP") == 0);
    assert(parse_image_number("IMG99999.BMP") == 0);
}
'''
with tempfile.TemporaryDirectory(prefix="isovt-capture-names-test-") as directory:
    binary = str(Path(directory) / "test")
    subprocess.run(["c++", "-std=c++17", "-x", "c++", "-", "-o", binary],
                   input=prefix + function + test, text=True, check=True)
    subprocess.run([binary], check=True)
print("PASS: screenshot names, any case, BMP only, 16-bit limit")
