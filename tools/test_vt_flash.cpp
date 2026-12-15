// Host test for the flash logic in main/vt_flash.hpp:
//   c++ -std=c++17 -Imain tools/test_vt_flash.cpp -o /tmp/flash && /tmp/flash
#include "vt_flash.hpp"

#include <cstdio>
#include <cstdlib>
#include <initializer_list>

namespace
{
int failures = 0;

void check(bool condition, const char *what)
{
    if (!condition)
    {
        std::printf("FAIL: %s\n", what);
        ++failures;
    }
}

bool same(vt_flash::TextLook look, bool inverted, bool hidden)
{
    return (look.inverted == inverted) && (look.hidden == hidden);
}
} // namespace

int main()
{
    using namespace vt_flash;

    // 700 ms period, 50 % duty
    check(!flash_phase_at(0), "phase normal at 0 ms");
    check(!flash_phase_at(349999), "phase normal at 349.999 ms");
    check(flash_phase_at(350000), "phase flash at 350 ms");
    check(flash_phase_at(699999), "phase flash at 699.999 ms");
    check(!flash_phase_at(700000), "phase normal at 700 ms");
    check(flash_phase_at(1050000), "phase flash at 1050 ms");
    check(!flash_phase_at(-5), "negative time is the normal phase");
    int flash_halves = 0;
    for (std::int64_t t = 0; t < 7000000; t += 50000)
    {
        flash_halves += flash_phase_at(t) ? 1 : 0;
    }
    check(flash_halves == 70, "50 % duty over 7 s");
    // AEF 37771: captures about 1.03 s apart must not all show the same look
    for (std::int64_t start = 0; start < 700000; start += 10000)
    {
        int shown = 0;
        for (int capture = 0; capture < 4; ++capture)
        {
            shown += flash_phase_at(start + capture * 1030000) ? 1 : 0;
        }
        check((shown > 0) && (shown < 4), "four captures 1.03 s apart show both looks");
    }

    // Which styles flash
    check(!text_flashes(0x00), "normal does not flash");
    check(!text_flashes(0x9F), "bold..inverted, proportional do not flash");
    check(text_flashes(0x20), "bit 5 flashes");
    check(text_flashes(0x40), "bit 6 flashes");
    check(text_flashes(0x60), "bits 5 and 6 flash");

    // No flash bits: bit 4 alone inverts in both phases
    check(same(text_look(0x00, false, false), false, false), "plain, normal phase");
    check(same(text_look(0x00, true, false), false, false), "plain, flash phase");
    check(same(text_look(0x10, false, false), true, false), "inverted, normal phase");
    check(same(text_look(0x10, true, false), true, false), "inverted, flash phase");

    // Bit 5: inverted vs bits 0-3
    check(same(text_look(0x20, false, false), false, false), "bit 5, normal phase");
    check(same(text_look(0x20, true, false), true, false), "bit 5, flash phase inverted");
    check(same(text_look(0x30, false, false), false, false), "bits 4+5, normal phase uses bits 0-3 only");
    check(same(text_look(0x30, true, false), true, false), "bits 4+5, flash phase inverted");

    // Bit 6: hidden vs bits 0-4
    check(same(text_look(0x40, false, false), false, false), "bit 6, normal phase");
    check(same(text_look(0x40, true, false), false, true), "bit 6, flash phase hidden");
    check(same(text_look(0x50, false, false), true, false), "bits 4+6, normal phase keeps inversion");
    check(same(text_look(0x50, true, false), true, true), "bits 4+6, flash phase hidden");

    // Bit 6 has priority over bit 5
    check(same(text_look(0x60, false, false), false, false), "bits 5+6, normal phase");
    check(same(text_look(0x60, true, false), false, true), "bits 5+6, flash phase hidden, not inverted");
    check(same(text_look(0x70, false, false), true, false), "bits 4+5+6, normal phase uses bits 0-4");

    // Static drawing (Graphics Context) ignores the flash bits in either phase
    for (const bool phase : { false, true })
    {
        check(same(text_look(0x20, phase, true), false, false), "static, bit 5");
        check(same(text_look(0x40, phase, true), false, false), "static, bit 6");
        check(same(text_look(0x70, phase, true), true, false), "static, bits 4+5+6 keep inversion");
    }

    // Picture Graphic
    check(!graphic_hidden(false, true, false), "non-flashing picture is shown");
    check(!graphic_hidden(true, false, false), "flashing picture shown in the normal phase");
    check(graphic_hidden(true, true, false), "flashing picture hidden in the flash phase");
    check(!graphic_hidden(true, true, true), "Draw VT Object draws a flashing picture");

    if (failures != 0)
    {
        std::printf("%d failure(s)\n", failures);
        return EXIT_FAILURE;
    }
    std::printf("vt_flash: all checks passed\n");
    return EXIT_SUCCESS;
}
