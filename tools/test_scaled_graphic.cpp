// Host test: c++ -std=c++17 -Imain tools/test_scaled_graphic.cpp -o /tmp/t && /tmp/t
#undef NDEBUG
#include "scaled_graphic_model.hpp"

#include <cassert>
#include <cstdio>
#include <vector>

using namespace scaled_graphic;

static void expect(const Placement &p, int x, int y, int width, int height)
{
    assert((p.x == x) && (p.y == y) && (p.width == width) && (p.height == height));
}

int main()
{
    // A 40 x 20 graphic in a 100 x 100 field, top left
    expect(place(0, 100, 100, 40, 20), 0, 0, 40, 20);
    expect(place(1, 100, 100, 40, 20), 0, 0, 100, 50);
    expect(place(2, 100, 100, 40, 20), 0, 0, 200, 100); // Wider than the field
    expect(place(3, 100, 100, 40, 20), 0, 0, 100, 100);
    expect(place(4, 100, 100, 40, 20), 0, 0, 100, 50);
    expect(place(4, 100, 100, 20, 40), 0, 0, 50, 100);
    // Middle and right / bottom
    expect(place(0x08 | 0x20, 100, 100, 40, 20), 30, 40, 40, 20);
    expect(place(0x10 | 0x40, 100, 100, 40, 20), 60, 80, 40, 20);
    expect(place(4 | 0x40, 100, 100, 40, 20), 0, 50, 100, 50);
    expect(place(2 | 0x08, 100, 100, 40, 20), -50, 0, 200, 100);
    // Nothing to show, and extreme aspect ratios keep one pixel
    expect(place(3, 0, 100, 40, 20), 0, 0, 0, 0);
    expect(place(3, 100, 100, 0, 0), 0, 0, 0, 0);
    expect(place(4, 10, 10, 1000, 1), 0, 0, 10, 1);

    // Every source pixel is used, in order, when enlarging and when reducing
    for (int target = 1; target <= 40; ++target)
    {
        for (int source = 1; source <= 40; ++source)
        {
            int previous = 0;
            for (int index = 0; index < target; ++index)
            {
                int first = 0;
                int last = 0;
                source_span(index, target, source, first, last);
                assert((first >= 0) && (first < last) && (last <= source));
                assert((source > target) ? (first == previous) : (first == previous || first == previous - 1));
                previous = last;
            }
            assert(previous == source);
        }
    }

    // A transparent pixel does not darken the mean of its neighbour
    const std::vector<std::uint32_t> pixels = { 0xFF0000FFU, 0x00000000U };
    assert(average(pixels.data(), 2, 0, 2, 0, 1) == 0x800000FFU);

    // Opaque, transparent, and the example of 4.6.13: 50 % grey on white and on black
    assert(blend(0x1234, 0xFF0000FFU) == 0xF800);
    assert(blend(0x1234, 0x000000FFU) == 0x1234);
    const auto close = [](std::uint16_t value, int expected) {
        const int red = ((value >> 11U) & 0x1FU) * 255 / 31;
        const int green = ((value >> 5U) & 0x3FU) * 255 / 63;
        const int blue = (value & 0x1FU) * 255 / 31;
        const auto near = [expected](int channel) { return (channel > expected - 9) && (channel < expected + 9); };
        return near(red) && near(green) && near(blue);
    };
    assert(close(blend(0xFFFF, 0x80808080U), 191));
    assert(close(blend(0x0000, 0x80808080U), 64));
    std::puts("PASS: scaled graphic placement, scaling and alpha");
}
