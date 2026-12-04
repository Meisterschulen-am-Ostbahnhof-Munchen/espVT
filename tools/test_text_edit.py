"""Test the on-screen editor model (main/text_edit_model.hpp) on the host.

Insert and backspace at the cursor, cursor moves over UTF-8 multi-byte
characters, the Input Number rules, tap-to-boundary mapping of the edit field,
scrolling so the cursor stays visible, and the WideString (UTF-16 LE) round trip.
The header has no ESP-IDF dependencies, so it is compiled as it is.
Run with Python 3 and a host C++17 compiler. No ESP hardware is needed.
"""
from pathlib import Path
import os
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]

test = r'''
#include "text_edit_model.hpp"
#include <cassert>
#include <cstdio>

using namespace text_edit;

static Buffer make(const std::string &text, Encoding encoding = Encoding::SingleByte)
{
    Buffer buffer;
    buffer.text = text;
    buffer.encoding = encoding;
    move_end(buffer);
    return buffer;
}

static void editing()
{
    Buffer buffer = make("abc");
    assert(buffer.cursor == 3);
    // Insert in the middle.
    set_cursor(buffer, 1);
    assert(insert(buffer, "X", 32) && buffer.text == "aXbc" && buffer.cursor == 2);
    // Backspace in the middle removes the character before the cursor.
    assert(backspace(buffer) && buffer.text == "abc" && buffer.cursor == 1);
    // Backspace at the start does nothing.
    move_home(buffer);
    assert(!backspace(buffer) && buffer.text == "abc" && buffer.cursor == 0);
    // Insert at the start.
    assert(insert(buffer, "0", 32) && buffer.text == "0abc" && buffer.cursor == 1);
    // Backspace at the end.
    move_end(buffer);
    assert(backspace(buffer) && buffer.text == "0ab" && buffer.cursor == 3);
    // Insert at the end.
    assert(insert(buffer, "Z", 32) && buffer.text == "0abZ" && buffer.cursor == 4);
    // Maximum length counts characters.
    assert(!insert(buffer, "Q", 4) && buffer.text == "0abZ");
    // Moves stop at both ends.
    move_right(buffer);
    assert(buffer.cursor == 4);
    move_home(buffer);
    move_left(buffer);
    assert(buffer.cursor == 0);
    set_cursor(buffer, 99);
    assert(buffer.cursor == 4);
    clear(buffer);
    assert(buffer.text.empty() && buffer.cursor == 0 && buffer.scroll == 0);
    // 8-bit code page: every byte is a character, also bytes >= 0x80.
    Buffer latin = make("\xE4\xF6\xFC");
    assert(length(latin) == 3);
    latin.cursor = 2;
    assert(backspace(latin) && latin.text == "\xE4\xFC");
}

static void utf8()
{
    // "aäb€c😀" = 1 + 2 + 1 + 3 + 1 + 4 bytes, 6 characters.
    const std::string text = "a\xC3\xA4" "b\xE2\x82\xAC" "c\xF0\x9F\x98\x80";
    Buffer buffer = make(text, Encoding::Utf8);
    assert(length(buffer) == 6 && buffer.cursor == 6);
    assert(byte_offset(text, Encoding::Utf8, 0) == 0);
    assert(byte_offset(text, Encoding::Utf8, 2) == 3);
    assert(byte_offset(text, Encoding::Utf8, 4) == 7);
    assert(byte_offset(text, Encoding::Utf8, 5) == 8);
    assert(byte_offset(text, Encoding::Utf8, 6) == text.size());
    // Left over the 4-byte emoji, then insert before it.
    move_left(buffer);
    assert(buffer.cursor == 5);
    assert(insert(buffer, "X", 32));
    assert(buffer.text == "a\xC3\xA4" "b\xE2\x82\xAC" "cX\xF0\x9F\x98\x80");
    // Backspace removes the whole 3-byte euro sign, never part of it.
    set_cursor(buffer, 4);
    assert(backspace(buffer));
    assert(buffer.text == "a\xC3\xA4" "bcX\xF0\x9F\x98\x80" && buffer.cursor == 3);
    // Right over the 2-byte a-umlaut: insert lands after the whole sequence.
    move_home(buffer);
    move_right(buffer);
    move_right(buffer);
    assert(insert(buffer, "-", 32));
    assert(buffer.text == "a\xC3\xA4-bcX\xF0\x9F\x98\x80");
    // Backspace at the start and at the end.
    move_home(buffer);
    assert(!backspace(buffer));
    move_end(buffer);
    assert(backspace(buffer) && buffer.text == "a\xC3\xA4-bcX");
    assert(slice(buffer.text, Encoding::Utf8, 1, 2) == "\xC3\xA4-");
    // Every cursor position is on a character boundary.
    for (std::size_t cursor = 0; cursor <= length(buffer); ++cursor)
    {
        const std::size_t offset = byte_offset(buffer.text, Encoding::Utf8, cursor);
        assert(offset == buffer.text.size() || !is_continuation(buffer.text[offset]));
    }
}

static void number()
{
    Buffer buffer = make("12");
    assert(insert_number_character(buffer, '5', 24) && buffer.text == "125");
    assert(!insert_number_character(buffer, 'A', 24));
    // '-' only at the start, once.
    assert(!insert_number_character(buffer, '-', 24));
    move_home(buffer);
    assert(insert_number_character(buffer, '-', 24) && buffer.text == "-125");
    move_home(buffer);
    assert(!insert_number_character(buffer, '-', 24));
    assert(!insert_number_character(buffer, '7', 24)); // nothing before the '-'
    // One decimal symbol, inserted in the middle.
    set_cursor(buffer, 2);
    assert(insert_number_character(buffer, ',', 24) && buffer.text == "-1,25");
    move_end(buffer);
    assert(!insert_number_character(buffer, '.', 24));
    set_cursor(buffer, 3);
    assert(backspace(buffer) && buffer.text == "-125");
    assert(insert_number_character(buffer, '.', 24) && buffer.text == "-1.25");
    assert(!insert_number_character(buffer, '9', 5));
}

static void scrolling()
{
    constexpr std::size_t columns = 5;
    // Short text: never scrolls.
    assert(scroll_for_cursor(3, 0, columns, 3) == 0);
    // Cursor at the end of a long text: the last characters are shown, the
    // cursor sits on the boundary after the last visible character.
    assert(scroll_for_cursor(12, 0, columns, 12) == 7);
    // Moving left inside the visible part keeps the scroll.
    assert(scroll_for_cursor(9, 7, columns, 12) == 7);
    assert(scroll_for_cursor(7, 7, columns, 12) == 7);
    // Past the left edge: the cursor becomes the first boundary.
    assert(scroll_for_cursor(6, 7, columns, 12) == 6);
    assert(scroll_for_cursor(0, 7, columns, 12) == 0);
    // Past the right edge.
    assert(scroll_for_cursor(8, 0, columns, 12) == 3);
    // After deleting, the field does not scroll past the text end.
    assert(scroll_for_cursor(6, 7, columns, 8) == 3);

    Buffer buffer = make("");
    for (char character = 'a'; character <= 'p'; ++character)
    {
        assert(insert(buffer, std::string(1, character), 32));
        keep_cursor_visible(buffer, columns);
        assert(buffer.cursor >= buffer.scroll && buffer.cursor <= buffer.scroll + columns);
    }
    assert(buffer.scroll == 11);
    move_home(buffer);
    keep_cursor_visible(buffer, columns);
    assert(buffer.scroll == 0);
    for (int step = 0; step < 16; ++step)
    {
        move_right(buffer);
        keep_cursor_visible(buffer, columns);
        assert(buffer.cursor >= buffer.scroll && buffer.cursor <= buffer.scroll + columns);
    }
    assert(buffer.scroll == 11);
}

static std::size_t tap(const std::vector<TapZone> &zones, int x)
{
    for (const auto &zone : zones)
    {
        if ((x >= zone.x) && (x < zone.x + zone.width))
        {
            return zone.index;
        }
    }
    return 9999;
}

static void tapping()
{
    // Field 100..400, text from 116, cells 18 wide.
    constexpr int field_x = 100;
    constexpr int field_width = 300;
    constexpr int text_x = 116;
    constexpr int cell = 18;
    auto zones = tap_zones(field_x, field_width, text_x, cell, 0, 15, 3);
    // Zones cover the whole field without gaps or overlaps.
    int next = field_x;
    for (const auto &zone : zones)
    {
        assert(zone.x == next && zone.width > 0);
        next = zone.x + zone.width;
    }
    assert(next == field_x + field_width);
    assert(tap(zones, field_x) == 0);      // left padding
    assert(tap(zones, text_x + 8) == 0);   // left half of the first character
    assert(tap(zones, text_x + 9) == 1);   // right half of the first character
    assert(tap(zones, text_x + 18 + 3) == 1);
    assert(tap(zones, text_x + 36 + 12) == 3);
    assert(tap(zones, field_x + field_width - 1) == 3); // behind the text: end
    // Empty text: the whole field is boundary 0.
    zones = tap_zones(field_x, field_width, text_x, cell, 0, 15, 0);
    assert(zones.size() == 1 && zones[0].index == 0 && zones[0].width == field_width);
    // Scrolled text: indices start at the first visible character.
    zones = tap_zones(field_x, field_width, text_x, cell, 10, 15, 40);
    assert(tap(zones, field_x) == 10);
    assert(tap(zones, text_x + 2 * cell + 10) == 13);
    assert(tap(zones, field_x + field_width - 1) == 25);
    next = field_x;
    for (const auto &zone : zones)
    {
        assert(zone.x == next);
        next = zone.x + zone.width;
    }
    assert(next == field_x + field_width);
}

static void wide_string()
{
    // FF FE 'A' U+0105 U+20AC U+1F600 (surrogates) ' ' ' '
    const std::string wide("\xFF\xFE" "A\0" "\x05\x01" "\xAC\x20" "\x3D\xD8\x00\xDE" " \0 \0", 16);
    const std::string utf8 = utf16_le_to_utf8(wide);
    assert(utf8 == "A\xC4\x85\xE2\x82\xAC\xF0\x9F\x98\x80");
    assert(length(utf8, Encoding::Utf8) == 4);
    assert(utf8_to_utf16_le(utf8, wide.size()) == wide);
    // Shorter text is padded with spaces to the same size.
    const std::string padded = utf8_to_utf16_le("A", 8);
    assert(padded == std::string("\xFF\xFE" "A\0 \0 \0", 8));
    // A surrogate pair that does not fit is dropped whole.
    const std::string cut = utf8_to_utf16_le("A\xF0\x9F\x98\x80", 6);
    assert(cut == std::string("\xFF\xFE" "A\0 \0", 6));
    // Unpaired surrogate and malformed UTF-8 become U+FFFD.
    assert(utf16_le_to_utf8(std::string("\xFF\xFE\x00\xD8", 4)) == "\xEF\xBF\xBD");
    assert(utf8_to_utf16_le("\x80", 4) == std::string("\xFF\xFE\xFD\xFF", 4));
    // NUL ends the text.
    assert(utf16_le_to_utf8(std::string("\xFF\xFE" "B\0\0\0C\0", 8)) == "B");
}

int main()
{
    editing();
    utf8();
    number();
    scrolling();
    tapping();
    wide_string();
    std::puts("PASS: text editor cursor, UTF-8 moves, number rules, scrolling, tap zones, WideString");
    return 0;
}
'''

with tempfile.TemporaryDirectory(prefix="isovt-text-edit-test-") as directory:
    binary = str(Path(directory) / "test")
    subprocess.run([os.environ.get("CXX", "c++"), "-std=c++17", "-Wall", "-Wextra", "-Werror",
                    "-I", str(root / "main"), "-x", "c++", "-", "-o", binary],
                   input=test, text=True, check=True)
    subprocess.run([binary], check=True)
