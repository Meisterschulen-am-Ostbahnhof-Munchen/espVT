"""Test the single VT version setting without hardware.

Older releases stored two switches, "aux_o" (VT version 2) and "vt6". They must
become the version the terminal reported with them. Also checks that get_version()
maps each choice of the menu to its own version of the stack, and the UT
generation reported with it.
Run with Python 3 and a host C++ compiler.
"""
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
header = (root / "main/vt_scene_renderer.hpp").read_text()
settings = header[header.index("constexpr std::uint8_t FIRST_VT_VERSION"):header.index("struct TerminalSettings")]
server = (root / "main/isobus_terminal_server.cpp").read_text()
function = server[server.index("    VTVersion get_version() const override"):
                  server.index("    // ISO 11783-6 4.5.3: 12 physical soft key places")].replace(" const override", "")
generation = server[server.index("std::uint8_t universal_terminal_generation()"):
                    server.index("// ISO 11783-12 Product Identification fields")]

program = "#include <cassert>\n#include <cstdint>\n#include <cstdio>\n" + r"""
enum class VTVersion { Version2OrOlder, Version3, Version4, Version5, Version6, Version7 };
namespace vt_scene_renderer
{
""" + settings + r"""
std::uint8_t version = DEFAULT_VT_VERSION;
std::uint8_t running_vt_version() { return version; }
}
""" + function + generation + r"""
int main()
{
    using namespace vt_scene_renderer;
    assert(vt_version_from_old_settings(false, false) == 4);
    assert(vt_version_from_old_settings(false, true) == 6);
    assert(vt_version_from_old_settings(true, false) == 2);
    assert(vt_version_from_old_settings(true, true) == 2);
    assert(get_version() == VTVersion::Version4);
    for (version = FIRST_VT_VERSION; version <= LAST_VT_VERSION; ++version)
    {
        assert(static_cast<int>(get_version()) == version - 2);
        assert(universal_terminal_generation() == ((version == 2) ? 1 : (version == 7) ? 3 : 2));
    }
    std::puts("VT version setting tests passed");
}
"""
with tempfile.TemporaryDirectory() as directory:
    path = Path(directory) / "test.cpp"
    path.write_text(program)
    subprocess.run(["c++", "-std=c++17", "-Wall", "-Wextra", "-Werror", str(path), "-o", directory + "/test"], check=True)
    subprocess.run([directory + "/test"], check=True)
