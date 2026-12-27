#pragma once

#include <algorithm>
#include <cstdint>

// Geometry and pixel maths of the Scaled Graphic object (ISO 11783-6 B.28,
// Table B.76). No ESP-IDF or stack dependencies, so that
// tools/test_scaled_graphic.cpp runs on the host.
namespace scaled_graphic
{
struct Placement
{
    int x = 0; ///< Relative to the top left corner of the object
    int y = 0;
    int width = 0;
    int height = 0;
};

// Where a source_width x source_height graphic is drawn in the field given by
// the object's width and height. The graphic can be larger than the field.
// scale_type is the attribute byte: bits 0-2 scaling, 3-4 horizontal and 5-6
// vertical justification (0 left/top, 1 middle, 2 right/bottom).
inline Placement place(std::uint8_t scale_type, int field_width, int field_height, int source_width, int source_height)
{
    Placement result;
    if ((source_width <= 0) || (source_height <= 0) || (field_width <= 0) || (field_height <= 0))
    {
        return result;
    }
    const auto scaled = [](int value, int numerator, int denominator) {
        return static_cast<int>(std::clamp<std::int64_t>(
            (static_cast<std::int64_t>(value) * numerator + denominator / 2) / denominator, 1, 0xFFFF));
    };
    const auto to_width = [&]() {
        result.width = field_width;
        result.height = scaled(source_height, field_width, source_width);
    };
    const auto to_height = [&]() {
        result.height = field_height;
        result.width = scaled(source_width, field_height, source_height);
    };
    switch (scale_type & 0x07U)
    {
        case 1:
            to_width();
            break;
        case 2:
            to_height();
            break;
        case 3:
            result.width = field_width;
            result.height = field_height;
            break;
        case 4: // The largest graphic that fits
            if (static_cast<std::int64_t>(source_width) * field_height >= static_cast<std::int64_t>(source_height) * field_width)
            {
                to_width();
                result.height = std::min(result.height, field_height);
            }
            else
            {
                to_height();
                result.width = std::min(result.width, field_width);
            }
            break;
        default:
            result.width = source_width;
            result.height = source_height;
            break;
    }
    const auto justify = [](unsigned value, int free_space) {
        return (value == 1U) ? free_space / 2 : ((value == 2U) ? free_space : 0);
    };
    result.x = justify((scale_type >> 3U) & 0x03U, field_width - result.width);
    result.y = justify((scale_type >> 5U) & 0x03U, field_height - result.height);
    return result;
}

// Source pixels [first, last) shown by target pixel index of target_count: the
// nearest one when the graphic is enlarged, all it covers when it is reduced.
inline void source_span(int index, int target_count, int source_count, int &first, int &last)
{
    if (source_count <= target_count)
    {
        first = static_cast<int>((2LL * index + 1) * source_count / (2LL * target_count));
        last = first + 1;
        return;
    }
    first = static_cast<int>(static_cast<std::int64_t>(index) * source_count / target_count);
    last = std::max(first + 1, static_cast<int>(static_cast<std::int64_t>(index + 1) * source_count / target_count));
}

// Mean of source pixels, weighted by their alpha. Pixels are R, G, B, A bytes
// in memory (little endian 0xAABBGGRR).
inline std::uint32_t average(const std::uint32_t *pixels, int stride, int x0, int x1, int y0, int y1)
{
    if ((x1 - x0 == 1) && (y1 - y0 == 1))
    {
        return pixels[static_cast<std::int64_t>(y0) * stride + x0];
    }
    std::uint64_t red = 0;
    std::uint64_t green = 0;
    std::uint64_t blue = 0;
    std::uint64_t alpha = 0;
    for (int y = y0; y < y1; ++y)
    {
        const std::uint32_t *row = pixels + static_cast<std::int64_t>(y) * stride;
        for (int x = x0; x < x1; ++x)
        {
            const std::uint32_t pixel = row[x];
            const std::uint32_t weight = pixel >> 24U;
            red += (pixel & 0xFFU) * weight;
            green += ((pixel >> 8U) & 0xFFU) * weight;
            blue += ((pixel >> 16U) & 0xFFU) * weight;
            alpha += weight;
        }
    }
    if (alpha == 0)
    {
        return 0;
    }
    const std::uint64_t count = static_cast<std::uint64_t>(x1 - x0) * static_cast<std::uint64_t>(y1 - y0);
    const auto mean = [alpha](std::uint64_t sum) { return static_cast<std::uint32_t>((sum + alpha / 2) / alpha); };
    return mean(red) | (mean(green) << 8U) | (mean(blue) << 16U) |
           (static_cast<std::uint32_t>((alpha + count / 2) / count) << 24U);
}

// Pixel over an RGB565 background: source * alpha + background * (1 - alpha) (4.6.13)
inline std::uint16_t blend(std::uint16_t background, std::uint32_t pixel)
{
    const std::uint32_t alpha = pixel >> 24U;
    if (alpha == 0)
    {
        return background;
    }
    const auto channel = [alpha](std::uint32_t source, std::uint32_t destination, std::uint32_t maximum) {
        // Both in steps of 1 / (255 * 255), rounded once
        const std::uint32_t sum = source * maximum * alpha + destination * 255U * (255U - alpha);
        return (sum + 255U * 255U / 2U) / (255U * 255U);
    };
    return static_cast<std::uint16_t>((channel(pixel & 0xFFU, (background >> 11U) & 0x1FU, 31U) << 11U) |
                                      (channel((pixel >> 8U) & 0xFFU, (background >> 5U) & 0x3FU, 63U) << 5U) |
                                      channel((pixel >> 16U) & 0xFFU, background & 0x1FU, 31U));
}
}
