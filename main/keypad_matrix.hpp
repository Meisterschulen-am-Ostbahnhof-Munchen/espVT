#pragma once

#include <array>
#include <cstdint>

// Key numbers and debouncing of the 12 key matrix of keypad V3, without any
// hardware access (tools/test_keypad.py runs it on the host).
namespace keypad
{
constexpr int OUTPUT_COUNT = 3;
constexpr int INPUT_COUNT = 4;

// F1-F6 is the outer column, F7-F12 the inner one next to the display, both
// top down.
constexpr std::uint8_t KEY_NUMBERS[OUTPUT_COUNT][INPUT_COUNT] = {
    { 7, 1, 8, 2 },
    { 9, 3, 10, 4 },
    { 11, 5, 12, 6 },
};

// A key changes its state after this many equal scans in a row
class Debouncer
{
public:
    explicit Debouncer(int equal_scans) : required(equal_scans) {}

    // Returns true when the debounced state changed
    bool update(int output, int input, bool level)
    {
        Key &key = keys[output][input];
        if (level != key.raw)
        {
            key.raw = level;
            key.equal = 0;
        }
        if (key.raw == key.pressed)
        {
            return false;
        }
        if (++key.equal < required)
        {
            return false;
        }
        key.pressed = key.raw;
        return true;
    }

private:
    struct Key
    {
        bool raw = false;
        bool pressed = false;
        int equal = 0;
    };
    std::array<std::array<Key, INPUT_COUNT>, OUTPUT_COUNT> keys{};
    int required;
};
}
