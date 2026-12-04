#pragma once

// Pure model of the on-screen text keyboard: which character each key types on
// which page, the Shift state, page switching and whether a character can be
// stored in the edited field's encoding. No ESP-IDF or AgIsoStack++
// dependencies, so the host test tools/test_text_keyboard.py compiles it.
//
// Pages work like a phone keyboard: lowercase letters, two symbol pages and
// "extra" letter pages chosen by the field's code page (Western accents for
// ISO 8859-1/-15, Polish/Czech/Hungarian for -2, Baltic for -4, Greek for -7,
// Cyrillic for -5; all of them for a WideString). Keys are code points; the
// renderer greys out keys whose character the field's encoding cannot hold.

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>

#include "text_edit_model.hpp"

namespace text_keyboard
{
enum class Charset : std::uint8_t
{
    Latin1,   ///< ISO 8859-1
    Latin9,   ///< ISO 8859-15
    Latin2,   ///< ISO 8859-2
    Latin4,   ///< ISO 8859-4
    Cyrillic, ///< ISO 8859-5
    Greek,    ///< ISO 8859-7
    Unicode,  ///< WideString (edited as UTF-8)
};

enum class Shift : std::uint8_t
{
    Off,
    Once,   ///< Uppercase for the next letter only
    Locked, ///< Caps Lock
};

constexpr std::uint8_t PAGE_LETTERS = 0;
constexpr std::uint8_t PAGE_SYMBOLS = 1;
constexpr std::uint8_t PAGE_MORE_SYMBOLS = 2;
constexpr std::uint8_t PAGE_EXTRA = 3; ///< First extra letter page; PAGE_EXTRA + i is the i-th

struct State
{
    std::uint8_t page = PAGE_LETTERS;
    Shift shift = Shift::Off;
};

enum class KeyKind : std::uint8_t
{
    Empty,
    Character,
    Shift,
    Page, ///< Switches to `page`
};

struct Key
{
    KeyKind kind = KeyKind::Empty;
    std::uint16_t codepoint = 0; ///< Character keys: the lowercase character
    std::uint8_t page = 0;       ///< Page keys: the target page
};

// Key slots of rows 1 to 3 below the digits row. Row 2 has a function key at
// both ends on the letter pages (Shift left, page key right).
constexpr std::size_t ROW1_KEYS = 10;
constexpr std::size_t ROW2_KEYS = 11;
constexpr std::size_t ROW3_KEYS = 7;
constexpr std::size_t KEY_COUNT = ROW1_KEYS + ROW2_KEYS + ROW3_KEYS;
using Keys = std::array<Key, KEY_COUNT>;

// --- Case ---

inline std::uint16_t to_upper(std::uint16_t c)
{
    if ((c >= 'a') && (c <= 'z'))
    {
        return static_cast<std::uint16_t>(c - 0x20);
    }
    if ((c >= 0xE0) && (c <= 0xFE) && (c != 0xF7))
    {
        return static_cast<std::uint16_t>(c - 0x20);
    }
    if (c == 0xFF)
    {
        return 0x178; // y diaeresis
    }
    // Latin Extended-A: pairs, uppercase first. 0x138, 0x149 and 0x17F have no uppercase.
    if (((c >= 0x100) && (c <= 0x137)) || ((c >= 0x14A) && (c <= 0x177)))
    {
        return (c & 1U) ? static_cast<std::uint16_t>(c - 1) : c;
    }
    if (((c >= 0x139) && (c <= 0x148)) || ((c >= 0x179) && (c <= 0x17E)))
    {
        return (c & 1U) ? c : static_cast<std::uint16_t>(c - 1);
    }
    // Greek (final sigma, U+0390 and U+03B0 have no uppercase)
    if ((c >= 0x3B1) && (c <= 0x3CB) && (c != 0x3C2))
    {
        return static_cast<std::uint16_t>(c - 0x20);
    }
    switch (c)
    {
        case 0x3AC: return 0x386;
        case 0x3AD: return 0x388;
        case 0x3AE: return 0x389;
        case 0x3AF: return 0x38A;
        case 0x3CC: return 0x38C;
        case 0x3CD: return 0x38E;
        case 0x3CE: return 0x38F;
        default: break;
    }
    // Cyrillic
    if ((c >= 0x430) && (c <= 0x44F))
    {
        return static_cast<std::uint16_t>(c - 0x20);
    }
    if ((c >= 0x450) && (c <= 0x45F))
    {
        return static_cast<std::uint16_t>(c - 0x50);
    }
    return c;
}

inline bool has_case(std::uint16_t c)
{
    return to_upper(c) != c;
}

// --- Shift and pages ---

// Off -> Once -> Locked -> Off: two quick taps lock the case, like a phone.
inline void press_shift(State &state)
{
    state.shift = (state.shift == Shift::Off) ? Shift::Once : (state.shift == Shift::Once) ? Shift::Locked : Shift::Off;
}

// The character a key types in the current state. One-shot Shift ends after a
// letter; digits, space and symbols leave it on.
inline std::uint16_t type_character(State &state, std::uint16_t codepoint)
{
    if ((state.shift == Shift::Off) || !has_case(codepoint))
    {
        return codepoint;
    }
    if (state.shift == Shift::Once)
    {
        state.shift = Shift::Off;
    }
    return to_upper(codepoint);
}

// The character a key shows (and types) in the current state.
inline std::uint16_t shown_character(const State &state, std::uint16_t codepoint)
{
    return (state.shift == Shift::Off) ? codepoint : to_upper(codepoint);
}

// Extra letter sets: row 1 (10), row 2 (9, between Shift and the page key), row 3 (7).
using ExtraSet = std::array<std::uint16_t, ROW1_KEYS + (ROW2_KEYS - 2) + ROW3_KEYS>;

// ä ö ü ß é è ê ë à â / ç î ï ô û ù ñ á í / ó ú å æ ø œ ÿ
constexpr ExtraSet WESTERN = { 0xE4, 0xF6, 0xFC, 0xDF, 0xE9, 0xE8, 0xEA, 0xEB, 0xE0, 0xE2,
                               0xE7, 0xEE, 0xEF, 0xF4, 0xFB, 0xF9, 0xF1, 0xE1, 0xED,
                               0xF3, 0xFA, 0xE5, 0xE6, 0xF8, 0x153, 0xFF };
// ą ć ę ł ń ó ś ź ż ä / ö ü ß á é í ú ő ű / č ď ě ň ř š ž
constexpr ExtraSet CENTRAL = { 0x105, 0x107, 0x119, 0x142, 0x144, 0xF3, 0x15B, 0x17A, 0x17C, 0xE4,
                               0xF6, 0xFC, 0xDF, 0xE1, 0xE9, 0xED, 0xFA, 0x151, 0x171,
                               0x10D, 0x10F, 0x11B, 0x148, 0x159, 0x161, 0x17E };
// ą č ę ė į š ų ū ž ä / ö ü õ ā ē ī ģ ķ ļ / ņ ō ŗ ß å æ ø
constexpr ExtraSet BALTIC = { 0x105, 0x10D, 0x119, 0x117, 0x12F, 0x161, 0x173, 0x16B, 0x17E, 0xE4,
                              0xF6, 0xFC, 0xF5, 0x101, 0x113, 0x12B, 0x123, 0x137, 0x13C,
                              0x146, 0x14D, 0x157, 0xDF, 0xE5, 0xE6, 0xF8 };
// α ... ω, final sigma, then the accented vowels
constexpr ExtraSet GREEK = { 0x3B1, 0x3B2, 0x3B3, 0x3B4, 0x3B5, 0x3B6, 0x3B7, 0x3B8, 0x3B9, 0x3BA,
                             0x3BB, 0x3BC, 0x3BD, 0x3BE, 0x3BF, 0x3C0, 0x3C1, 0x3C3, 0x3C4,
                             0x3C5, 0x3C6, 0x3C7, 0x3C8, 0x3C9, 0x3C2, 0x3AC };
constexpr ExtraSet GREEK_ACCENTED = { 0x3AD, 0x3AE, 0x3AF, 0x3CC, 0x3CD, 0x3CE, 0x3CA, 0x3CB, 0x390, 0x3B0 };
// а ... я in alphabetical order, then Ukrainian, Belarusian and Serbian/Macedonian letters
constexpr ExtraSet CYRILLIC = { 0x430, 0x431, 0x432, 0x433, 0x434, 0x435, 0x451, 0x436, 0x437, 0x438,
                                0x439, 0x43A, 0x43B, 0x43C, 0x43D, 0x43E, 0x43F, 0x440, 0x441,
                                0x442, 0x443, 0x444, 0x445, 0x446, 0x447, 0x448 };
constexpr ExtraSet CYRILLIC_MORE = { 0x449, 0x44A, 0x44B, 0x44C, 0x44D, 0x44E, 0x44F, 0x456, 0x457, 0x454,
                                     0x45E, 0x452, 0x458, 0x459, 0x45A, 0x45B, 0x45F, 0x453, 0x45C,
                                     0x455 };

inline std::size_t extra_page_count(Charset charset)
{
    switch (charset)
    {
        case Charset::Greek:
        case Charset::Cyrillic:
            return 2;
        case Charset::Unicode:
            return 7;
        default:
            return 1;
    }
}

inline const ExtraSet &extra_set(Charset charset, std::size_t index)
{
    switch (charset)
    {
        case Charset::Latin2: return CENTRAL;
        case Charset::Latin4: return BALTIC;
        case Charset::Greek: return (index == 0) ? GREEK : GREEK_ACCENTED;
        case Charset::Cyrillic: return (index == 0) ? CYRILLIC : CYRILLIC_MORE;
        case Charset::Unicode:
        {
            static constexpr const ExtraSet *SETS[] = { &WESTERN, &CENTRAL, &BALTIC, &GREEK, &GREEK_ACCENTED, &CYRILLIC, &CYRILLIC_MORE };
            return *SETS[(index < 7) ? index : 0];
        }
        default: return WESTERN;
    }
}

inline std::size_t page_count(Charset charset)
{
    return PAGE_EXTRA + extra_page_count(charset);
}

inline bool is_letter_page(std::uint8_t page)
{
    return (page == PAGE_LETTERS) || (page >= PAGE_EXTRA);
}

inline void switch_page(State &state, std::uint8_t page, Charset charset)
{
    state.page = (page < page_count(charset)) ? page : PAGE_LETTERS;
}

// Page key at the bottom left: symbols from a letter page, letters from a symbol page.
inline Key bottom_page_key(std::uint8_t page)
{
    return { KeyKind::Page, 0, is_letter_page(page) ? PAGE_SYMBOLS : PAGE_LETTERS };
}

inline Keys page_keys(std::uint8_t page, Charset charset)
{
    Keys keys{};
    auto character = [](std::uint16_t codepoint) {
        return Key{ (codepoint != 0) ? KeyKind::Character : KeyKind::Empty, codepoint, 0 };
    };
    auto fill = [&](const char16_t *row1, const char16_t *row2, const char16_t *row3) {
        for (std::size_t index = 0; index < ROW1_KEYS; ++index)
        {
            keys[index] = character(row1[index]);
        }
        for (std::size_t index = 0; index < ROW2_KEYS; ++index)
        {
            keys[ROW1_KEYS + index] = character(row2[index]);
        }
        for (std::size_t index = 0; index < ROW3_KEYS; ++index)
        {
            keys[ROW1_KEYS + ROW2_KEYS + index] = character(row3[index]);
        }
    };
    constexpr std::size_t ROW2_FIRST = ROW1_KEYS;
    constexpr std::size_t ROW2_LAST = ROW1_KEYS + ROW2_KEYS - 1;
    if (page == PAGE_SYMBOLS)
    {
        fill(u".,-_/:;!?'", u" \"()@#%&*+=", u"<>[]$\\|");
        keys[ROW2_FIRST] = { KeyKind::Page, 0, PAGE_MORE_SYMBOLS };
        return keys;
    }
    if (page == PAGE_MORE_SYMBOLS)
    {
        fill(u"{}^`~€£¥¢§",
             u" °µ²³±×÷¬¦©",
             u"¡¿«»®¶·");
        keys[ROW2_FIRST] = { KeyKind::Page, 0, PAGE_SYMBOLS };
        return keys;
    }
    std::size_t next_page = PAGE_EXTRA;
    if ((page >= PAGE_EXTRA) && (page < page_count(charset)))
    {
        const auto &set = extra_set(charset, page - PAGE_EXTRA);
        for (std::size_t index = 0; index < ROW1_KEYS; ++index)
        {
            keys[index] = character(set[index]);
        }
        for (std::size_t index = 0; index < ROW2_KEYS - 2; ++index)
        {
            keys[ROW2_FIRST + 1 + index] = character(set[ROW1_KEYS + index]);
        }
        for (std::size_t index = 0; index < ROW3_KEYS; ++index)
        {
            keys[ROW2_LAST + 1 + index] = character(set[ROW1_KEYS + ROW2_KEYS - 2 + index]);
        }
        next_page = (page + 1U < page_count(charset)) ? page + 1U : PAGE_LETTERS;
    }
    else
    {
        fill(u"qwertyuiop", u" asdfghjkl ", u"zxcvbnm");
    }
    keys[ROW2_FIRST] = { KeyKind::Shift, 0, 0 };
    keys[ROW2_LAST] = { KeyKind::Page, 0, static_cast<std::uint8_t>(next_page) };
    return keys;
}

// Label of a page key, UTF-8: "?123", "#+=", "abc", or the first three letters
// of an extra page.
inline std::string page_label(std::uint8_t target, Charset charset)
{
    if (target == PAGE_SYMBOLS)
    {
        return "?123";
    }
    if (target == PAGE_MORE_SYMBOLS)
    {
        return "#+=";
    }
    if ((target < PAGE_EXTRA) || (target >= page_count(charset)))
    {
        return "abc";
    }
    std::string label;
    const auto &set = extra_set(charset, target - PAGE_EXTRA);
    for (std::size_t index = 0; index < 3; ++index)
    {
        text_edit::append_utf8(label, set[index]);
    }
    return label;
}

// --- Encoding ---

// Bytes of one character in the field's encoding, empty when the encoding has
// no such character. `decode` maps a code page byte to its code point (as
// lcd_panel::decode_iso8859 does for the field's ISO 8859 part); a WideString
// field takes any code point and is edited as UTF-8.
template <typename Decode>
std::string encode(std::uint16_t codepoint, Charset charset, Decode decode)
{
    std::string bytes;
    if ((codepoint < 0x20U) || (codepoint == 0x7FU) || ((codepoint >= 0xD800U) && (codepoint < 0xE000U)))
    {
        return bytes;
    }
    if (charset == Charset::Unicode)
    {
        text_edit::append_utf8(bytes, codepoint);
        return bytes;
    }
    for (unsigned value = 0x20U; value <= 0xFFU; ++value)
    {
        if ((value >= 0x7FU) && (value < 0xA0U))
        {
            continue;
        }
        if (decode(static_cast<std::uint8_t>(value)) == codepoint)
        {
            bytes.push_back(static_cast<char>(value));
            break;
        }
    }
    return bytes;
}
}
