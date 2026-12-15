#pragma once

// Flashing of VT objects (ISO 11783-6 B.14.2 Font Attributes style bits 4-6,
// B.12 Picture Graphic option bit 1). The norm leaves flash style and rate to the
// VT design; espVT flashes with a 700 ms period and 50 % duty: 350 ms in the
// normal look, 350 ms in the flash look. A 1 s period aliased with the AEF IVA,
// which captures about once a second: every capture caught the same look (AEF
// 37771). With 700 ms, captures about 1 s apart alternate between the looks.
// Pure logic, also compiled by tools/test_vt_flash.cpp.

#include <cstdint>

namespace vt_flash
{
// Half of the flash period: each look lasts this long
constexpr std::int64_t HALF_PERIOD_US = 350000;

// Font Attributes style bits (Table B.46)
constexpr std::uint8_t STYLE_INVERTED = 0x10U;
constexpr std::uint8_t STYLE_FLASH_INVERTED = 0x20U;
constexpr std::uint8_t STYLE_FLASH_HIDDEN = 0x40U;

// The flash look at a time: false for the normal half of the period, true for the
// flashing half (inverted or hidden).
inline bool flash_phase_at(std::int64_t time_us)
{
    if (time_us < 0)
    {
        time_us = 0;
    }
    return ((time_us / HALF_PERIOD_US) % 2) != 0;
}

inline bool text_flashes(std::uint8_t style)
{
    return (style & (STYLE_FLASH_INVERTED | STYLE_FLASH_HIDDEN)) != 0U;
}

struct TextLook
{
    bool inverted = false; ///< Exchange background and pen colours
    bool hidden = false;   ///< Draw nothing, background included
};

// How a text drawn with this font style looks in a flash phase. Static drawing
// (Graphics Context Draw Text and Draw VT Object) ignores the flashing bits.
inline TextLook text_look(std::uint8_t style, bool flash_phase, bool static_drawing)
{
    const bool inverted = (style & STYLE_INVERTED) != 0U;
    if (static_drawing)
    {
        return { inverted, false };
    }
    // Bit 6 has priority over bit 5: hidden, or the styles of bits 0-4
    if ((style & STYLE_FLASH_HIDDEN) != 0U)
    {
        return { inverted, flash_phase };
    }
    // Bit 5: inverted, or the styles of bits 0-3 (not inverted)
    if ((style & STYLE_FLASH_INVERTED) != 0U)
    {
        return { flash_phase, false };
    }
    return { inverted, false };
}

// A flashing Picture Graphic is hidden in the flash phase; Draw VT Object draws
// it regardless of its flashing state.
inline bool graphic_hidden(bool flashing, bool flash_phase, bool static_drawing)
{
    return flashing && flash_phase && !static_drawing;
}
} // namespace vt_flash
