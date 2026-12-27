#pragma once

#include <cstdint>

// Pixel maths of objects with non-opaque colours (ISO 11783-6 4.6.13). No
// ESP-IDF or stack dependencies, so that tools/test_alpha_layer.cpp runs on
// the host.
//
// Such an object is drawn twice by the normal drawing functions, into two
// planes: once with every colour weighted by its alpha, on black, and once
// with the share of the background each colour lets through, on white. Both
// planes stay right where a shape covers another one of the same object and at
// anti-aliased edges, so the object blends with what lies below it only once.
namespace alpha_layer
{
constexpr std::uint16_t EMPTY_COLOUR = 0x0000; ///< Colour plane where nothing is drawn
constexpr std::uint16_t EMPTY_TRANSMITTANCE = 0xFFFF; ///< Transmittance plane where nothing is drawn

inline std::uint16_t pack(std::uint32_t red, std::uint32_t green, std::uint32_t blue)
{
    return static_cast<std::uint16_t>((red << 11U) | (green << 5U) | blue);
}

// 8-bit channels weighted by alpha, for the colour plane
inline std::uint16_t weighted(std::uint8_t red, std::uint8_t green, std::uint8_t blue, std::uint8_t alpha)
{
    const auto channel = [alpha](std::uint32_t value, std::uint32_t maximum) {
        return (value * alpha * maximum + 255U * 255U / 2U) / (255U * 255U);
    };
    return pack(channel(red, 31U), channel(green, 63U), channel(blue, 31U));
}

// Share of the background a colour lets through, for the transmittance plane
inline std::uint16_t transmittance(std::uint8_t alpha)
{
    const std::uint32_t share = 255U - alpha;
    return pack((share * 31U + 127U) / 255U, (share * 63U + 127U) / 255U, (share * 31U + 127U) / 255U);
}

// One pixel of both planes over the background
inline std::uint16_t composite(std::uint16_t background, std::uint16_t colour, std::uint16_t through)
{
    // The green channel has the most steps, so it gives the share for all three
    const std::uint32_t share = (through >> 5U) & 0x3FU;
    if (share == 0U)
    {
        return colour;
    }
    const auto channel = [share](std::uint32_t own, std::uint32_t below, std::uint32_t maximum) {
        const std::uint32_t sum = own + (below * share + 31U) / 63U;
        return sum > maximum ? maximum : sum;
    };
    return pack(channel((colour >> 11U) & 0x1FU, (background >> 11U) & 0x1FU, 31U),
                channel((colour >> 5U) & 0x3FU, (background >> 5U) & 0x3FU, 63U),
                channel(colour & 0x1FU, background & 0x1FU, 31U));
}
}
