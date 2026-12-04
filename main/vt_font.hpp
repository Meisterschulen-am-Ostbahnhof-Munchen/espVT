#pragma once

#include <cstdint>

// Roboto Mono (fixed font sizes) and Roboto (proportional fonts) rasterized at
// runtime for any character cell size.
namespace vt_font
{
struct Glyph
{
    std::uint16_t width;
    std::uint16_t height;
    const std::uint8_t *alpha; // width * height coverage values, 0..255
    std::int16_t left;         // cell start relative to the pen, <= 0 with a margin
};

// Returns the glyph filling a width x height cell, or nullptr when the font has
// no glyph for the codepoint. The result stays valid until the next call.
// Italic shears the glyph and widens the cell by a margin on both sides.
const Glyph *get(std::uint16_t codepoint, int width, int height, bool italic = false);

// Proportional fonts: advance of the codepoint in Roboto as a fraction of the
// cell height (the same cell as get(): 0.92 em above, 0.23 em below the
// baseline), or a negative value when Roboto has no glyph for it.
float proportional_advance(std::uint16_t codepoint);
// Largest margin on both sides of a proportional glyph's advance, in pixels.
int proportional_pad(int height);
// Proportional glyph scaled so its advance is advance_width pixels. The cell
// starts at glyph.left relative to the pen.
const Glyph *get_proportional(std::uint16_t codepoint, int advance_width, int height, bool italic = false);
}
