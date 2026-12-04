"""Test the renderer's real text layout helpers without display hardware.

Covers ISO 11783-6 4.6.19.5 (auto wrap) and 4.6.19.6 (non-printing
characters) for 8-bit and WideString text.
"""
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
source = (root / "main/vt_scene_renderer.cpp").read_text()


def between(start, end):
    first = source.index(start)
    return source[first:source.index(end, first)]


layout = between("// Non-printing characters (ISO 11783-6", "std::uint8_t unicode_to_iso8859_2(")
decode = between("std::u16string unicode_text(", "std::string to_utf8(")

prefix = r'''
#include <algorithm>
#include <cassert>
#include <cstdint>
#include <string>
#include <type_traits>
#include <vector>
namespace lcd_panel {
enum class TextEncoding { ISO8859_1 };
// Like the firmware's code pages: the C1 controls have no glyph and show as '?'
std::uint16_t decode_iso8859(std::uint8_t value, TextEncoding) { return ((value >= 0x80) && (value < 0xA0)) ? '?' : value; }
}
'''

test = r'''
using Lines8 = std::vector<std::string>;
using Lines16 = std::vector<std::u16string>;

template <typename String>
std::vector<String> wrap(const String &text, float capacity, bool auto_wrap, bool wrap_on_hyphen)
{
    return wrap_text_lines(text, capacity, auto_wrap, wrap_on_hyphen, [](typename String::value_type) { return 1.0F; });
}

// Horizontal position of a row like draw_textual_object(): 0 left, 1 middle, 2 right
int row_x(const std::string &line, int width, int justification)
{
    const int text_width = static_cast<int>(line.size());
    return (justification == 0) ? 0 : (justification == 1) ? (width - text_width) / 2 : width - text_width;
}

void non_printing()
{
    // BS and the other scissors characters are skipped and take no space, so
    // all three justifications place "ABCDEF" like text without them
    for (const bool auto_wrap : { false, true })
    {
        assert((wrap(std::string("ABC\bDEF"), 10.0F, auto_wrap, false) == Lines8{ "ABCDEF" }));
        assert((wrap(std::u16string(u"ABC\bDEF"), 10.0F, auto_wrap, false) == Lines16{ u"ABCDEF" }));
    }
    const auto lines = wrap(std::string("ABC\bDEF"), 10.0F, false, false);
    assert(row_x(lines[0], 10, 0) == 0 && row_x(lines[0], 10, 1) == 2 && row_x(lines[0], 10, 2) == 4);
    assert((wrap(std::string("\x01" "A\x1B" "B\x7F" "C\x85" "D\x9F"), 10.0F, false, false) == Lines8{ "ABCD" }));
    // A BS does not occupy a cell when wrapping
    assert((wrap(std::string("AB\b\bCD EF"), 4.0F, true, false) == Lines8{ "ABCD", "EF" }));
    // CR and LF still end lines; LF CR is two
    assert((wrap(std::string("AB\r\nCD\n\rEF"), 10.0F, false, false) == Lines8{ "AB", "CD", "", "EF" }));
    // WideString format controls (zero width space, BOM) take no space
    assert((wrap(std::u16string(u"AB​C﻿D"), 10.0F, false, false) == Lines16{ u"ABCD" }));

    // Decoding drops them before layout: 8-bit C1 controls would otherwise turn into '?'
    assert(unicode_text(std::string("ABC\bDEF\x85" "G"), lcd_panel::TextEncoding::ISO8859_1) == u"ABCDEFG");
    const std::string wide("\xFF\xFE" "A\0\x08\0B\0\x0B\x20" "C\0\0\0X\0", 16);
    assert(unicode_text(wide, lcd_panel::TextEncoding::ISO8859_1) == u"ABC");
}

void soft_hyphen()
{
    // A soft hyphen is a break point whenever auto wrap is on, also without
    // wrap on hyphen, and shows as '-' only where the line breaks
    for (const bool wrap_on_hyphen : { false, true })
    {
        assert((wrap(std::string("1234\xAD" "5678"), 6.0F, true, wrap_on_hyphen) == Lines8{ "1234-", "5678" }));
        assert((wrap(std::u16string(u"1234­5678"), 6.0F, true, wrap_on_hyphen) == Lines16{ u"1234-", u"5678" }));
        assert((wrap(std::string("1234\xAD" "5678\xAD" "1234\xAD" "5678"), 10.0F, true, wrap_on_hyphen) ==
                Lines8{ "12345678-", "12345678" }));
    }
    // Invisible where the line does not break, and without auto wrap
    assert((wrap(std::string("1234\xAD" "5678"), 8.0F, true, false) == Lines8{ "12345678" }));
    assert((wrap(std::string("1234\xAD" "5678"), 4.0F, false, false) == Lines8{ "12345678" }));
    // The shown hyphen has to fit; otherwise the word is split at the row end
    assert((wrap(std::string("1234\xAD" "5678"), 4.0F, true, false) == Lines8{ "1234", "5678" }));
}

void hyphen_and_soft_hyphen()
{
    // Wrap on hyphen off: only the soft hyphen breaks
    assert((wrap(std::string("agri-cul\xAD" "ture"), 10.0F, true, false) == Lines8{ "agri-cul-", "ture" }));
    assert((wrap(std::u16string(u"agri-cul­ture"), 10.0F, true, false) == Lines16{ u"agri-cul-", u"ture" }));
    // No break point fits a 6-character row: the word is split at the row end
    assert((wrap(std::string("agri-cul\xAD" "ture"), 6.0F, true, false) == Lines8{ "agri-c", "ulture" }));
    // Wrap on hyphen on: the last fitting break point wins
    assert((wrap(std::string("agri-cul\xAD" "ture"), 10.0F, true, true) == Lines8{ "agri-cul-", "ture" }));
    assert((wrap(std::string("agri-cul\xAD" "ture"), 6.0F, true, true) == Lines8{ "agri-", "cul-", "ture" }));
    assert((wrap(std::u16string(u"agri-cul­ture"), 6.0F, true, true) == Lines16{ u"agri-", u"cul-", u"ture" }));
    // Without auto wrap the hyphen stays, the soft hyphen disappears
    assert((wrap(std::string("agri-cul\xAD" "ture"), 6.0F, false, true) == Lines8{ "agri-culture" }));
    // AEF UT3 test 40767 (IVA spec 21.2 "1b"): 12x16 font, width 7 characters, auto-wrap on, wrap on hyphen off
    assert((wrap(std::string("agriculture"), 7.0F, true, false) == Lines8{ "agricul", "ture" }));
    assert((wrap(std::string("agri-\xAD" "culture"), 7.0F, true, false) == Lines8{ "agri--", "culture" }));
    assert((wrap(std::string("agricu-\xAD" "lture"), 7.0F, true, false) == Lines8{ "agricu-", "lture" }));
    assert((wrap(std::string("agri\xAD" "-culture"), 7.0F, true, false) == Lines8{ "agri-", "-cultur", "e" }));
    assert((wrap(std::string("agricu\xAD" "-lture"), 7.0F, true, false) == Lines8{ "agricu-", "-lture" }));
    assert((wrap(std::string("agri-cu-ltu-re"), 7.0F, true, false) == Lines8{ "agri-cu", "-ltu-re" }));
    assert((wrap(std::string("agri\xAD" "cu\xAD" "ltu\xAD" "re"), 7.0F, true, false) == Lines8{ "agricu-", "lture" }));
}

void spaces()
{
    // Spaces at a break are dropped, leading spaces of the next row too
    assert((wrap(std::string("ab  cd ef"), 4.0F, true, false) == Lines8{ "ab", "cd", "ef" }));
    // NBSP is no break point
    assert((wrap(std::string("ab\xA0" "cd ef"), 5.0F, true, false) == Lines8{ "ab\xA0" "cd", "ef" }));
}

int main()
{
    non_printing();
    soft_hyphen();
    hyphen_and_soft_hyphen();
    spaces();
}
'''

with tempfile.TemporaryDirectory(prefix="isovt-text-wrap-test-") as directory:
    binary = str(Path(directory) / "test")
    subprocess.run(["c++", "-std=c++17", "-Wall", "-x", "c++", "-", "-o", binary],
                   input=prefix + layout + decode + test, text=True, check=True)
    subprocess.run([binary], check=True)
print("PASS: non-printing characters, soft hyphen, hyphen + soft hyphen, spaces (8-bit and WideString)")
