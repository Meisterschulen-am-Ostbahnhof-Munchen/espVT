// Host test: c++ -std=c++17 -Imain tools/test_alpha_layer.cpp -o /tmp/t && /tmp/t
#undef NDEBUG
#include "alpha_layer_model.hpp"

#include <cassert>
#include <cstdio>
#include <cstdlib>

using namespace alpha_layer;

static int red8(std::uint16_t value) { return ((value >> 11) & 0x1F) * 255 / 31; }
static int green8(std::uint16_t value) { return ((value >> 5) & 0x3F) * 255 / 63; }

static std::uint16_t over(std::uint16_t background, std::uint8_t grey, std::uint8_t alpha)
{
    return composite(background, weighted(grey, grey, grey, alpha), transmittance(alpha));
}

int main()
{
    // Example of 4.6.13: grey 128 with alpha 128 over white and over black
    assert(std::abs(red8(over(0xFFFF, 128, 128)) - 191) <= 8);
    assert(std::abs(green8(over(0xFFFF, 128, 128)) - 191) <= 4);
    assert(std::abs(red8(over(0x0000, 128, 128)) - 64) <= 8);
    assert(std::abs(green8(over(0x0000, 128, 128)) - 64) <= 4);

    for (unsigned background = 0; background <= 0xFFFF; background += 7)
    {
        const auto below = static_cast<std::uint16_t>(background);
        // Nothing drawn, and a fully transparent colour, keep the background
        assert(composite(below, EMPTY_COLOUR, EMPTY_TRANSMITTANCE) == below);
        assert(over(below, 200, 0) == below);
        // An opaque colour hides it
        assert(over(below, 255, 255) == 0xFFFF);
        assert(over(below, 0, 255) == 0x0000);
    }
    // Close to the exact value for every alpha, never past full scale
    for (int alpha = 0; alpha <= 255; ++alpha)
    {
        for (int grey = 0; grey <= 255; grey += 5)
        {
            for (int level = 0; level <= 63; ++level)
            {
                const auto below = pack(level / 2, level, level / 2);
                const auto result = over(below, static_cast<std::uint8_t>(grey), static_cast<std::uint8_t>(alpha));
                const double exact = (grey * alpha + (level * 255.0 / 63.0) * (255 - alpha)) / 255.0;
                assert(std::abs(((result >> 5) & 0x3F) * 255.0 / 63.0 - exact) <= 7.0);
            }
        }
    }
    std::puts("PASS");
    return 0;
}
