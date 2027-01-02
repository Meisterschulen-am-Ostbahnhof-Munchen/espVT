#pragma once

// The data mask and soft key designator sizes the operator can choose. Free of
// ESP-IDF, so tools/test_mask_layout.py tests it on the host.

#include <cstdint>

namespace mask_layout
{
constexpr std::uint16_t DATA_MASK_SIZES[] = { 480, 600, 800 };
constexpr std::uint16_t DEFAULT_DATA_MASK_SIZE = 480;
constexpr int SOFT_KEY_ROWS = 6;
// Kept free on each side of a Bordered designator, like the border of a Button
constexpr int SOFT_KEY_BORDER = 4;

// Stored in NVS: do not renumber
enum class SoftKeySize : std::uint8_t
{
    Small = 0, ///< 1/8 of the data mask (60 at 480), scaled up to the key
    Bordered = 1, ///< The key without a border of 4 pixels (72 at 480), in the scale of the data mask
    Full = 2, ///< The whole key (80 at 480), in the scale of the data mask
    Count
};

// A data mask larger than the LCD is high would have to be scaled down, so it
// is not offered: 800 exists on the 1280x800 LCD only, where it is 1:1.
constexpr bool is_data_mask_size(int size, int lcd_height)
{
    for (const int candidate : DATA_MASK_SIZES)
    {
        if (candidate == size)
        {
            return size <= lcd_height;
        }
    }
    return false;
}

constexpr std::uint16_t valid_data_mask_size(int size, int lcd_height)
{
    return is_data_mask_size(size, lcd_height) ? static_cast<std::uint16_t>(size) : DEFAULT_DATA_MASK_SIZE;
}

constexpr std::uint16_t next_data_mask_size(int size, int lcd_height)
{
    for (const int candidate : DATA_MASK_SIZES)
    {
        if ((candidate > size) && is_data_mask_size(candidate, lcd_height))
        {
            return static_cast<std::uint16_t>(candidate);
        }
    }
    return DEFAULT_DATA_MASK_SIZE;
}

// Unscaled: the mask is drawn 1:1 in the top right corner instead of filling
// the height of the LCD. Only the drawing changes, not the reported size.
constexpr bool can_be_unscaled(int data_mask_size, int lcd_height)
{
    return data_mask_size < lcd_height;
}

constexpr int displayed_mask_height(int data_mask_size, int lcd_height, bool unscaled)
{
    return (unscaled && can_be_unscaled(data_mask_size, lcd_height)) ? data_mask_size : lcd_height;
}

struct Box
{
    int x;
    int y;
    int width;
    int height;
};

constexpr int WIDGET_BOXES = 3;
constexpr int WIDGET_GAP = 6;

// The places for widgets around an unscaled mask, in LCD pixels: 0 left of the
// mask, 1 and 2 below it. The strip with the MENU button stays free.
constexpr Box widget_box(int index, int mask_left, int mask_height, int strip_width, int lcd_width, int lcd_height)
{
    const int bottom_y = mask_height + WIDGET_GAP;
    const int bottom_height = lcd_height - bottom_y - WIDGET_GAP;
    const int bottom_width = (lcd_width - strip_width - 2 * WIDGET_GAP) / 2;
    switch (index)
    {
        case 0:
            return { strip_width, WIDGET_GAP, mask_left - strip_width - WIDGET_GAP, mask_height - WIDGET_GAP };
        case 1:
            return { strip_width, bottom_y, bottom_width, bottom_height };
        default:
            return { strip_width + bottom_width + WIDGET_GAP, bottom_y, bottom_width, bottom_height };
    }
}

constexpr int soft_key_cell_size(int data_mask_size)
{
    return data_mask_size / SOFT_KEY_ROWS;
}

constexpr int soft_key_designator_size(int data_mask_size, SoftKeySize size)
{
    switch (size)
    {
        case SoftKeySize::Full:
            return soft_key_cell_size(data_mask_size);
        case SoftKeySize::Bordered:
            return soft_key_cell_size(data_mask_size) - 2 * SOFT_KEY_BORDER;
        default:
            return data_mask_size / 8;
    }
}
} // namespace mask_layout
