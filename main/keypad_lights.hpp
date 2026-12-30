#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>

// Colours and data frame of the LEDs of keypad V3, without any hardware access
// (tools/test_keypad.py runs it on the host). The chain is 12 key LEDs (WL-ICLED
// 2121, 48 bit) and the centre strip of 6 side view LEDs (24 bit).
namespace keypad
{
constexpr int KEY_COUNT = 12;
constexpr int STRIP_COUNT = 6;
constexpr int LIGHT_COUNT = KEY_COUNT + STRIP_COUNT;

struct Colour
{
    std::uint8_t red = 0;
    std::uint8_t green = 0;
    std::uint8_t blue = 0;
    bool operator==(const Colour &) const = default;
};
constexpr Colour WHITE{ 255, 255, 255 };

struct Lights
{
    std::array<Colour, KEY_COUNT> keys{}; ///< F1 to F12
    std::array<Colour, STRIP_COUNT> strip{}; ///< Top down
    bool operator==(const Lights &) const = default;
};

enum class LightTest : std::uint8_t
{
    Off,
    Red,
    Green,
    Blue,
    White,
    Chase,
};

// The background colour of a soft key as light. White, grey and black stay
// dark, so only coloured keys stand out.
constexpr Colour soft_key_light(std::uint16_t rgb565)
{
    const int red = ((rgb565 >> 11) & 0x1F) * 255 / 31;
    const int green = ((rgb565 >> 5) & 0x3F) * 255 / 63;
    const int blue = (rgb565 & 0x1F) * 255 / 31;
    constexpr int MINIMUM_COLOURFULNESS = 48; // one step of the VT web colours is 51
    if (std::max({ red, green, blue }) - std::min({ red, green, blue }) < MINIMUM_COLOURFULNESS)
    {
        return {};
    }
    // The eye and the display are not linear, an LED is (gamma 2)
    const auto linear = [](int value) { return static_cast<std::uint8_t>((value * value + 127) / 255); };
    return { linear(red), linear(green), linear(blue) };
}

// step counts up for the running light: F1 to F12, then the strip
constexpr Lights test_lights(LightTest test, int step)
{
    Lights lights;
    const auto fill = [&lights](Colour colour) {
        lights.keys.fill(colour);
        lights.strip.fill(colour);
    };
    switch (test)
    {
        case LightTest::Red:
            fill({ 255, 0, 0 });
            break;
        case LightTest::Green:
            fill({ 0, 255, 0 });
            break;
        case LightTest::Blue:
            fill({ 0, 0, 255 });
            break;
        case LightTest::White:
            fill(WHITE);
            break;
        case LightTest::Chase:
        {
            const int index = step % LIGHT_COUNT;
            (index < KEY_COUNT ? lights.keys[index] : lights.strip[index - KEY_COUNT]) = WHITE;
            break;
        }
        default:
            break;
    }
    return lights;
}

// What the LEDs show while the keypad page of the menu is open: the test, a held
// key white, and without a test the backlight as set
constexpr Lights page_lights(LightTest test, int step, std::uint16_t pressed_keys)
{
    auto lights = test_lights(test, step);
    if (test == LightTest::Off)
    {
        lights.strip.fill(WHITE);
    }
    for (int key = 0; key < KEY_COUNT; ++key)
    {
        if ((pressed_keys & (1U << key)) != 0)
        {
            lights.keys[key] = WHITE;
        }
    }
    return lights;
}

// Data bytes of one frame. Brightness is 0 to 100 %. 100 % is the limit of the
// keypad V3 test app; connector J2 and its wires are not rated for more yet.
constexpr int KEY_BYTES = KEY_COUNT * 6;
constexpr int STRIP_BYTES = STRIP_COUNT * 3;
constexpr int KEY_PWM_LIMIT = 256; // of 4095
constexpr int KEY_GAIN = 1; // of 15
constexpr int STRIP_LIMIT = 16; // of 255

constexpr int scaled(int value, int brightness, int limit)
{
    const int result = (value * brightness * limit + 12750) / 25500;
    // A colour that is on does not vanish at a low brightness
    return ((result == 0) && (value >= 128) && (brightness > 0)) ? 1 : result;
}

constexpr std::array<std::uint8_t, KEY_BYTES> key_bytes(const Lights &lights, int brightness)
{
    std::array<std::uint8_t, KEY_BYTES> bytes{};
    std::size_t position = 0;
    for (int index = 0; index < KEY_COUNT; ++index)
    {
        // The chain runs F7 to F12, then back from F6 to F1
        const auto &colour = lights.keys[index < 6 ? index + 6 : 11 - index];
        for (const int value : { colour.red, colour.green, colour.blue })
        {
            const int word = (KEY_GAIN << 12) | scaled(value, brightness, KEY_PWM_LIMIT);
            bytes[position++] = static_cast<std::uint8_t>(word >> 8);
            bytes[position++] = static_cast<std::uint8_t>(word & 0xFF);
        }
    }
    return bytes;
}

constexpr std::array<std::uint8_t, STRIP_BYTES> strip_bytes(const Lights &lights, int brightness)
{
    std::array<std::uint8_t, STRIP_BYTES> bytes{};
    std::size_t position = 0;
    for (const auto &colour : lights.strip)
    {
        for (const int value : { colour.green, colour.red, colour.blue })
        {
            bytes[position++] = static_cast<std::uint8_t>(scaled(value, brightness, STRIP_LIMIT));
        }
    }
    return bytes;
}
}
