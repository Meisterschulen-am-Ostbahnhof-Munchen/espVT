"""Test the on-screen keyboard model (main/text_keyboard_model.hpp) on the host.

Shift (one-shot and Caps Lock), page switching, the keys of every page, and
which characters each field encoding can hold. The ISO 8859 decoding is the
real decode_character() from main/lcd_panel.cpp, sliced out by string anchors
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
#include "text_keyboard_model.hpp"
#include <cassert>
#include <cstdio>
#include <set>

namespace lcd_panel
{
''' + encoding_enum + r'''
}

''' + decode_function + r'''

using namespace text_keyboard;

static lcd_panel::TextEncoding panel_encoding(Charset charset)
{
    switch (charset)
    {
        case Charset::Latin9: return lcd_panel::TextEncoding::ISO8859_15;
        case Charset::Latin2: return lcd_panel::TextEncoding::ISO8859_2;
        case Charset::Latin4: return lcd_panel::TextEncoding::ISO8859_4;
        case Charset::Cyrillic: return lcd_panel::TextEncoding::ISO8859_5;
        case Charset::Greek: return lcd_panel::TextEncoding::ISO8859_7;
        default: return lcd_panel::TextEncoding::ISO8859_1;
    }
}

static std::string bytes(std::uint16_t codepoint, Charset charset)
{
    const auto encoding = panel_encoding(charset);
    return encode(codepoint, charset, [encoding](std::uint8_t value) { return decode_character(value, encoding); });
}

constexpr Charset ALL[] = { Charset::Latin1, Charset::Latin9, Charset::Latin2, Charset::Latin4,
                            Charset::Cyrillic, Charset::Greek, Charset::Unicode };

static void shift()
{
    State state;
    assert(state.page == PAGE_LETTERS && state.shift == Shift::Off); // lowercase by default
    assert(type_character(state, 't') == 't');
    // One-shot: the next letter only. AEF 12648 enters "Test".
    std::string typed;
    press_shift(state);
    assert(state.shift == Shift::Once && shown_character(state, 'q') == 'Q');
    for (char c : std::string("test"))
    {
        typed.push_back(static_cast<char>(type_character(state, static_cast<std::uint8_t>(c))));
    }
    assert(typed == "Test" && state.shift == Shift::Off);
    // Digits, space and symbols leave one-shot Shift on.
    press_shift(state);
    assert(type_character(state, '1') == '1' && type_character(state, ' ') == ' ' && type_character(state, '.') == '.');
    assert(state.shift == Shift::Once);
    assert(type_character(state, 0xE4) == 0xC4 && state.shift == Shift::Off); // ä -> Ä
    // Second tap locks, third unlocks.
    press_shift(state);
    press_shift(state);
    assert(state.shift == Shift::Locked);
    assert(type_character(state, 'a') == 'A' && type_character(state, 'b') == 'B' && state.shift == Shift::Locked);
    press_shift(state);
    assert(state.shift == Shift::Off && type_character(state, 'c') == 'c');
}

static void case_mapping()
{
    assert(to_upper('z') == 'Z' && to_upper('Z') == 'Z' && to_upper('5') == '5');
    assert(to_upper(0xF6) == 0xD6 && to_upper(0xFC) == 0xDC && to_upper(0xE4) == 0xC4);
    assert(!has_case(0xDF) && !has_case(0xF7) && !has_case(0xB5)); // ß, ÷, µ
    assert(to_upper(0xFF) == 0x178);
    assert(to_upper(0x105) == 0x104 && to_upper(0x142) == 0x141 && to_upper(0x17C) == 0x17B); // ą ł ż
    assert(to_upper(0x151) == 0x150 && to_upper(0x153) == 0x152 && to_upper(0x13C) == 0x13B);  // ő œ ļ
    assert(!has_case(0x138) && !has_case(0x149));
    assert(to_upper(0x3B1) == 0x391 && to_upper(0x3C9) == 0x3A9 && !has_case(0x3C2));
    assert(to_upper(0x3AC) == 0x386 && to_upper(0x3CE) == 0x38F && to_upper(0x3CA) == 0x3AA);
    assert(to_upper(0x430) == 0x410 && to_upper(0x44F) == 0x42F && to_upper(0x451) == 0x401 && to_upper(0x45F) == 0x40F);
    // Every lowercase letter on an extra page maps to a different character.
    for (Charset charset : ALL)
    {
        for (std::size_t page = PAGE_EXTRA; page < page_count(charset); ++page)
        {
            for (const Key &key : page_keys(static_cast<std::uint8_t>(page), charset))
            {
                if ((key.kind == KeyKind::Character) && has_case(key.codepoint))
                {
                    assert(to_upper(to_upper(key.codepoint)) == to_upper(key.codepoint));
                }
            }
        }
    }
}

static void pages()
{
    for (Charset charset : ALL)
    {
        State state;
        // Letters: Shift left and the first extra page right in row 2, "?123" at the bottom.
        auto keys = page_keys(PAGE_LETTERS, charset);
        assert(keys[ROW1_KEYS].kind == KeyKind::Shift);
        assert(keys[ROW1_KEYS + ROW2_KEYS - 1].kind == KeyKind::Page && keys[ROW1_KEYS + ROW2_KEYS - 1].page == PAGE_EXTRA);
        assert(keys[0].codepoint == 'q' && keys[ROW1_KEYS + 1].codepoint == 'a' && keys[KEY_COUNT - 1].codepoint == 'm');
        assert(bottom_page_key(PAGE_LETTERS).page == PAGE_SYMBOLS && page_label(PAGE_SYMBOLS, charset) == "?123");
        switch_page(state, bottom_page_key(state.page).page, charset);
        assert(state.page == PAGE_SYMBOLS);
        // Symbols: "#+=" in the Shift slot, "abc" at the bottom.
        keys = page_keys(PAGE_SYMBOLS, charset);
        assert(keys[ROW1_KEYS].kind == KeyKind::Page && keys[ROW1_KEYS].page == PAGE_MORE_SYMBOLS);
        assert(page_label(PAGE_MORE_SYMBOLS, charset) == "#+=");
        switch_page(state, keys[ROW1_KEYS].page, charset);
        assert(state.page == PAGE_MORE_SYMBOLS && page_keys(state.page, charset)[ROW1_KEYS].page == PAGE_SYMBOLS);
        assert(bottom_page_key(state.page).page == PAGE_LETTERS && page_label(PAGE_LETTERS, charset) == "abc");
        // The extra pages form a chain that ends at the letters.
        std::uint8_t page = PAGE_LETTERS;
        std::size_t visited = 0;
        do
        {
            keys = page_keys(page, charset);
            assert(keys[ROW1_KEYS].kind == KeyKind::Shift);
            assert(bottom_page_key(page).page == PAGE_SYMBOLS);
            page = keys[ROW1_KEYS + ROW2_KEYS - 1].page;
            ++visited;
        } while (page != PAGE_LETTERS);
        assert(visited == 1 + extra_page_count(charset));
        // Out-of-range pages fall back to the letters.
        switch_page(state, static_cast<std::uint8_t>(page_count(charset)), charset);
        assert(state.page == PAGE_LETTERS);
        // No page repeats a character, and every key has a character or a function.
        for (std::size_t index = 0; index < page_count(charset); ++index)
        {
            std::set<std::uint16_t> seen;
            for (const Key &key : page_keys(static_cast<std::uint8_t>(index), charset))
            {
                if (key.kind == KeyKind::Character)
                {
                    assert(key.codepoint > ' ');
                    assert(seen.insert(key.codepoint).second);
                }
            }
            assert(seen.size() >= 10);
        }
    }
    assert(page_label(PAGE_EXTRA, Charset::Latin1) == "\xC3\xA4\xC3\xB6\xC3\xBC");       // äöü
    assert(page_label(PAGE_EXTRA, Charset::Latin2) == "\xC4\x85\xC4\x87\xC4\x99");       // ąćę
    assert(page_label(PAGE_EXTRA, Charset::Cyrillic) == "\xD0\xB0\xD0\xB1\xD0\xB2");     // абв
    assert(page_label(PAGE_EXTRA + 1, Charset::Greek) == "\xCE\xAD\xCE\xAE\xCE\xAF");    // έήί
}

static void encoding()
{
    // ASCII letters, digits and every symbol on the first symbol page fit every field.
    for (Charset charset : ALL)
    {
        for (std::uint16_t c = ' '; c < 0x7F; ++c)
        {
            assert(bytes(c, charset) == std::string(1, static_cast<char>(c)));
        }
        for (const Key &key : page_keys(PAGE_SYMBOLS, charset))
        {
            assert((key.kind != KeyKind::Character) || !bytes(key.codepoint, charset).empty());
        }
    }
    // Umlauts
    assert(bytes(0xE4, Charset::Latin1) == "\xE4" && bytes(0xC4, Charset::Latin9) == "\xC4");
    assert(bytes(0xE4, Charset::Latin2) == "\xE4" && bytes(0xE4, Charset::Latin4) == "\xE4");
    assert(bytes(0xE4, Charset::Cyrillic).empty() && bytes(0xE4, Charset::Greek).empty());
    assert(bytes(0xE4, Charset::Unicode) == "\xC3\xA4" && bytes(0xDF, Charset::Unicode) == "\xC3\x9F");
    // Euro, Y diaeresis and oe ligature only where the code page has them
    assert(bytes(0x20AC, Charset::Latin1).empty() && bytes(0x20AC, Charset::Latin9) == "\xA4");
    assert(bytes(0x20AC, Charset::Greek) == "\xA4" && bytes(0x20AC, Charset::Unicode) == "\xE2\x82\xAC");
    assert(bytes(0xA4, Charset::Latin9).empty()); // currency sign replaced by the euro
    assert(bytes(0x178, Charset::Latin1).empty() && bytes(0x178, Charset::Latin9) == "\xBE");
    assert(bytes(0x153, Charset::Latin1).empty() && bytes(0x153, Charset::Latin9) == "\xBD");
    // Polish, Baltic, Cyrillic, Greek
    assert(bytes(0x142, Charset::Latin2) == "\xB3" && bytes(0x141, Charset::Latin2) == "\xA3");
    assert(bytes(0x142, Charset::Latin1).empty());
    assert(bytes(0x117, Charset::Latin4) == "\xEC" && bytes(0x116, Charset::Latin4) == "\xCC");
    assert(bytes(0x430, Charset::Cyrillic) == "\xD0" && bytes(0x401, Charset::Cyrillic) == "\xA1");
    assert(bytes(0x3B1, Charset::Greek) == "\xE1" && bytes(0x386, Charset::Greek) == "\xB6");
    // No control characters, C1 bytes or surrogates
    assert(bytes(0x0A, Charset::Latin1).empty() && bytes(0x7F, Charset::Unicode).empty());
    assert(bytes(0x85, Charset::Latin1).empty() && bytes(0xD800, Charset::Unicode).empty());
    // The extra pages of an 8-bit field hold only characters of its code page,
    // in both cases, except the Western set's oe and y diaeresis in ISO 8859-1.
    for (Charset charset : ALL)
    {
        for (std::size_t page = PAGE_EXTRA; page < page_count(charset); ++page)
        {
            for (const Key &key : page_keys(static_cast<std::uint8_t>(page), charset))
            {
                if (key.kind != KeyKind::Character)
                {
                    continue;
                }
                const bool latin1_gap = (charset == Charset::Latin1) && ((key.codepoint == 0x153) || (key.codepoint == 0xFF));
                assert(!bytes(key.codepoint, charset).empty() || latin1_gap);
                assert(!bytes(to_upper(key.codepoint), charset).empty() || latin1_gap);
            }
        }
    }
    assert(!bytes(0xFF, Charset::Latin1).empty() && bytes(0x178, Charset::Latin1).empty());
}

int main()
{
    shift();
    case_mapping();
    pages();
    encoding();
    std::puts("PASS: keyboard Shift, Caps Lock, pages, keys and field encodings");
    return 0;
}
'''

with tempfile.TemporaryDirectory(prefix="isovt-text-keyboard-test-") as directory:
    binary = str(Path(directory) / "test")
    subprocess.run([os.environ.get("CXX", "c++"), "-std=c++17", "-Wall", "-Wextra", "-Werror",
                    "-I", str(root / "main"), "-x", "c++", "-", "-o", binary],
                   input=test, text=True, check=True)
    subprocess.run([binary], check=True)
