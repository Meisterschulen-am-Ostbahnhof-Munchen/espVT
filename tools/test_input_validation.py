"""Test Input String validation (main/input_validation_model.hpp) on the host.

Input Attributes (8-bit validation string in the field's code page) and
Extended Input Attributes (code point ranges per code plane), both validation
types, the 8-bit/WideString pairing rule, the keys the text keyboard greys
out, and the AEF 60863 case: invalid 0-9 and A-F, initial value "ABCABC", the
operator deletes it and enters "test". The ISO 8859 decoding is the real
decode_character() from main/lcd_panel.cpp, sliced out by string anchors
(from `std::uint16_t decode_character(` to `int transform_x(`), with the
TextEncoding enum from main/lcd_panel.hpp.
Run with Python 3 and a host C++17 compiler. No ESP hardware is needed.
"""
from pathlib import Path
import os
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]


def between(text, start, end):
    first = text.index(start)
    return text[first:text.index(end, first)]


panel_header = (root / "main" / "lcd_panel.hpp").read_text()
panel_source = (root / "main" / "lcd_panel.cpp").read_text()
encoding_enum = between(panel_header, "enum class TextEncoding", "};") + "};"
decode_function = between(panel_source, "std::uint16_t decode_character(", "int transform_x(")

test = r'''
#include "input_validation_model.hpp"
#include "text_edit_model.hpp"
#include "text_keyboard_model.hpp"
#include <cassert>
#include <cstdio>

namespace lcd_panel
{
''' + encoding_enum + r'''
}

''' + decode_function + r'''

using namespace input_validation;
using text_keyboard::Charset;

static lcd_panel::TextEncoding panel_encoding(Charset charset)
{
    switch (charset)
    {
        case Charset::Latin2: return lcd_panel::TextEncoding::ISO8859_2;
        case Charset::Greek: return lcd_panel::TextEncoding::ISO8859_7;
        default: return lcd_panel::TextEncoding::ISO8859_1;
    }
}

// What the editor does for a key (editor_accepts() in vt_scene_renderer.cpp):
// the field's encoding must hold the character and the rules must allow it.
static bool accepts(const Rules &rules, std::uint16_t codepoint, Charset charset)
{
    const auto encoding = panel_encoding(charset);
    const auto decode = [encoding](std::uint8_t value) { return decode_character(value, encoding); };
    return !text_keyboard::encode(codepoint, charset, decode).empty() && allows(rules, codepoint, decode);
}

static bool accepts_all(const Rules &rules, const char *text, Charset charset)
{
    for (const char *c = text; *c != '\0'; ++c)
    {
        if (!accepts(rules, static_cast<std::uint8_t>(*c), charset))
        {
            return false;
        }
    }
    return true;
}

static bool accepts_none(const Rules &rules, const char *text, Charset charset)
{
    for (const char *c = text; *c != '\0'; ++c)
    {
        if (accepts(rules, static_cast<std::uint8_t>(*c), charset))
        {
            return false;
        }
    }
    return true;
}

// Extended Input Attributes 0x0115 of AEF 60863: 15 01 26 01 01 00 02 30 00 39 00 41 00 46 00
static Rules aef_60863_rules()
{
    Rules rules = make_rules(true, true, false);
    add_range(rules, 0, 0x0030, 0x0039);
    add_range(rules, 0, 0x0041, 0x0046);
    return rules;
}

static void no_validation()
{
    const Rules none;
    assert(none.kind == Kind::None);
    assert(accepts_all(none, "test 123ABC", Charset::Unicode));
    // B.8.3: only matching pairs validate
    assert(make_rules(false, false, true).kind == Kind::EightBit);
    assert(make_rules(true, true, true).kind == Kind::Wide);
    assert(make_rules(false, true, true).kind == Kind::None);
    assert(make_rules(true, false, true).kind == Kind::None);
    Rules mismatch = make_rules(true, false, true); // EIA on an 8-bit value
    add_range(mismatch, 0, 'a', 'a');
    assert(accepts_all(mismatch, "xyz", Charset::Latin1));
}

static void input_attributes()
{
    // Type 0: only digits
    Rules digits = make_rules(false, false, true);
    digits.listed_codes = "0123456789";
    assert(accepts_all(digits, "0123456789", Charset::Latin1));
    assert(accepts_none(digits, "aA ,.-", Charset::Latin1));
    // Type 1: no vowels
    Rules no_vowels = make_rules(false, false, false);
    no_vowels.listed_codes = "aeiouAEIOU";
    assert(accepts_all(no_vowels, "bcd 123 XYZ", Charset::Latin1));
    assert(accepts_none(no_vowels, "aeiouAEIOU", Charset::Latin1));
    // The validation string is in the field's code page: 0xB1 is a-ogonek in
    // ISO 8859-2 and the plus-minus sign in ISO 8859-1
    Rules ogonek = make_rules(false, false, true);
    ogonek.listed_codes = "\xB1";
    assert(accepts(ogonek, 0x105, Charset::Latin2));
    assert(!accepts(ogonek, 0xB1, Charset::Latin2));
    assert(accepts(ogonek, 0xB1, Charset::Latin1));
    assert(!accepts(ogonek, 0x105, Charset::Latin1));
    // Greek alpha is 0xE1 in ISO 8859-7, a-acute in ISO 8859-1
    Rules alpha = make_rules(false, false, false);
    alpha.listed_codes = "\xE1";
    assert(!accepts(alpha, 0x3B1, Charset::Greek) && accepts(alpha, 0x3B2, Charset::Greek));
    assert(!accepts(alpha, 0xE1, Charset::Latin1) && accepts(alpha, 0xE2, Charset::Latin1));
    // Empty validation string: type 0 allows nothing, type 1 everything
    assert(accepts_none(make_rules(false, false, true), "a1 ", Charset::Latin1));
    assert(accepts_all(make_rules(false, false, false), "a1 ", Charset::Latin1));
}

static void extended_input_attributes()
{
    const Rules rules = aef_60863_rules();
    assert(rules.kind == Kind::Wide && !rules.listed_are_valid && rules.ranges.size() == 2);
    assert(accepts_all(rules, "test", Charset::Unicode));
    assert(accepts_none(rules, "0123456789ABCDEF", Charset::Unicode));
    assert(accepts_all(rules, "GXYZabcdef/: @", Charset::Unicode));
    assert(accepts(rules, 0xE4, Charset::Unicode) && accepts(rules, 0x3B1, Charset::Unicode));

    // Example of B.14.6: type 0, 0x41-0x4F and 0x61-0x6F in plane 0, 0xAB12-0xAB1F in plane 1
    Rules example = make_rules(true, true, true);
    add_range(example, 0, 0x41, 0x4F);
    add_range(example, 0, 0x6F, 0x61); // given backwards
    add_range(example, 1, 0xAB12, 0xAB1F);
    assert(accepts_all(example, "ABOabo", Charset::Unicode));
    assert(accepts_none(example, "PZpz09 ", Charset::Unicode));
    assert(allows(example, 0x1AB12, [](std::uint8_t) { return 0; }));
    assert(!allows(example, 0xAB12, [](std::uint8_t) { return 0; }));
}

static void keyboard_keys()
{
    // AEF 60863: every digit, and A-F with Shift, is greyed out; the
    // lowercase letters and the accent pages are not.
    const Rules rules = aef_60863_rules();
    for (char digit = '0'; digit <= '9'; ++digit)
    {
        assert(!accepts(rules, static_cast<std::uint16_t>(digit), Charset::Unicode));
    }
    text_keyboard::State state;
    const auto letters = text_keyboard::page_keys(text_keyboard::PAGE_LETTERS, Charset::Unicode);
    std::size_t greyed_lower = 0;
    std::size_t greyed_upper = 0;
    for (const auto &key : letters)
    {
        if (key.kind != text_keyboard::KeyKind::Character)
        {
            continue;
        }
        greyed_lower += accepts(rules, text_keyboard::shown_character(state, key.codepoint), Charset::Unicode) ? 0 : 1;
        text_keyboard::State shifted;
        text_keyboard::press_shift(shifted);
        greyed_upper += accepts(rules, text_keyboard::shown_character(shifted, key.codepoint), Charset::Unicode) ? 0 : 1;
    }
    assert(greyed_lower == 0 && greyed_upper == 6); // A B C D E F
    for (std::uint8_t page = text_keyboard::PAGE_SYMBOLS; page < text_keyboard::page_count(Charset::Unicode); ++page)
    {
        for (const auto &key : text_keyboard::page_keys(page, Charset::Unicode))
        {
            assert((key.kind != text_keyboard::KeyKind::Character) || accepts(rules, key.codepoint, Charset::Unicode));
        }
    }

    // Type 0 "only digits" in a Latin-1 field: every key of every page except the digits is greyed out
    Rules digits = make_rules(false, false, true);
    digits.listed_codes = "0123456789";
    for (std::uint8_t page = 0; page < text_keyboard::page_count(Charset::Latin1); ++page)
    {
        for (const auto &key : text_keyboard::page_keys(page, Charset::Latin1))
        {
            assert((key.kind != text_keyboard::KeyKind::Character) || !accepts(digits, key.codepoint, Charset::Latin1));
        }
    }
    assert(!accepts(digits, ' ', Charset::Latin1));
}

static void existing_characters_are_kept()
{
    // AEF 60863: the initial value "ABCABC" holds characters the operator may
    // not enter. They stay in the editor; the operator deletes them and types
    // "test", and the invalid keys do nothing.
    const Rules rules = aef_60863_rules();
    text_edit::Buffer buffer;
    buffer.encoding = text_edit::Encoding::Utf8;
    buffer.text = "ABCABC";
    text_edit::move_end(buffer);
    const auto type = [&](const char *text) {
        for (const char *c = text; *c != '\0'; ++c)
        {
            const auto codepoint = static_cast<std::uint16_t>(static_cast<std::uint8_t>(*c));
            if (accepts(rules, codepoint, Charset::Unicode))
            {
                std::string bytes;
                text_edit::append_utf8(bytes, codepoint);
                text_edit::insert(buffer, bytes, 32);
            }
        }
    };
    type("123");
    assert(buffer.text == "ABCABC"); // rejected keys change nothing
    while (text_edit::backspace(buffer))
    {
    }
    type("t1eAsFt");
    assert(buffer.text == "test");
    assert(text_edit::utf8_to_utf16_le(buffer.text, 14) == std::string("\xFF\xFE" "t\0e\0s\0t\0 \0 \0", 14));
}

int main()
{
    no_validation();
    input_attributes();
    extended_input_attributes();
    keyboard_keys();
    existing_characters_are_kept();
    std::puts("PASS: Input Attributes and Extended Input Attributes validation of Input Strings");
    return 0;
}
'''

with tempfile.TemporaryDirectory(prefix="isovt-input-validation-test-") as directory:
    binary = str(Path(directory) / "test")
    subprocess.run([os.environ.get("CXX", "c++"), "-std=c++17", "-Wall", "-Wextra", "-Werror",
                    "-I", str(root / "main"), "-x", "c++", "-", "-o", binary],
                   input=test, text=True, check=True)
    subprocess.run([binary], check=True)
