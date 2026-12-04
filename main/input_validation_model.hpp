#pragma once

// Pure model of Input String validation (ISO 11783-6 B.8.3, B.14.5, B.14.6):
// which characters the operator may enter into an Input String that
// references an Input Attributes or Extended Input Attributes object. No
// ESP-IDF or AgIsoStack++ dependencies, so the host test
// tools/test_input_validation.py compiles it.
//
// - Input Attributes list 8-bit character codes in the field's code page. A
//   key's character is compared with the listed codes after decoding them
//   with the field's code page (as lcd_panel::decode_iso8859 does).
// - Extended Input Attributes list ranges of code points per code plane.
// - Validation type 0 lists the valid characters, type 1 the invalid ones.
// - Input Attributes validate only an 8-bit value and Extended Input
//   Attributes only a WideString value (B.8.3 Input attributes); for any other
//   pairing nothing is validated.
//
// The VT only stops the operator from entering invalid characters (B.14.5,
// B.14.6). Characters already in the value (from the object pool or a Change
// String Value command) were not entered by the operator: they stay and are
// sent back on OK unless the operator deletes them.

#include <cstdint>
#include <string>
#include <vector>

namespace input_validation
{
enum class Kind : std::uint8_t
{
    None,     ///< No validation: no reference, or the attributes do not match the value type
    EightBit, ///< Input Attributes: `listed_codes` in the field's code page
    Wide,     ///< Extended Input Attributes: `ranges` of code points
};

struct Range
{
    std::uint32_t first = 0; ///< First code point, code plane in bits 16 and up
    std::uint32_t last = 0;  ///< Last code point, inclusive
};

struct Rules
{
    Kind kind = Kind::None;
    bool listed_are_valid = true; ///< Validation type 0; false for type 1 (invalid characters are listed)
    std::string listed_codes;     ///< EightBit: the validation string, 8-bit codes
    std::vector<Range> ranges;    ///< Wide: the character ranges of all code planes
};

// Rules of an Input String whose input attributes reference is an Input
// Attributes object (`extended` false) or an Extended Input Attributes object
// (`extended` true). Kind::None when the attributes and the value are not both
// 8-bit or both WideString (B.8.3).
inline Rules make_rules(bool extended, bool value_is_wide, bool listed_are_valid)
{
    Rules rules;
    if (extended == value_is_wide)
    {
        rules.kind = extended ? Kind::Wide : Kind::EightBit;
        rules.listed_are_valid = listed_are_valid;
    }
    return rules;
}

// Adds a range of characters of one code plane (Extended Input Attributes).
inline void add_range(Rules &rules, std::uint8_t code_plane, std::uint16_t first, std::uint16_t last)
{
    const std::uint32_t plane = static_cast<std::uint32_t>(code_plane) << 16;
    if (first > last)
    {
        const std::uint16_t swap = first;
        first = last;
        last = swap;
    }
    rules.ranges.push_back({ plane | first, plane | last });
}

// Whether the operator may enter `codepoint`. `decode` maps an 8-bit code of
// the field's code page to its code point; it is only used for Input
// Attributes.
template <typename Decode>
bool allows(const Rules &rules, std::uint32_t codepoint, Decode decode)
{
    bool listed = false;
    switch (rules.kind)
    {
        case Kind::None:
            return true;
        case Kind::EightBit:
            for (const char code : rules.listed_codes)
            {
                if (static_cast<std::uint32_t>(decode(static_cast<std::uint8_t>(code))) == codepoint)
                {
                    listed = true;
                    break;
                }
            }
            break;
        case Kind::Wide:
            for (const auto &range : rules.ranges)
            {
                if ((codepoint >= range.first) && (codepoint <= range.last))
                {
                    listed = true;
                    break;
                }
            }
            break;
    }
    return listed == rules.listed_are_valid;
}
}
