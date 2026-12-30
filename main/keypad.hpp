#pragma once

#include <cstdint>

#include "esp_err.h"
#include "keypad_lights.hpp"

// Keypad V3: 12 physical soft keys with LEDs beside the display of the JC8012 board
namespace keypad
{
esp_err_t start();
esp_err_t start_leds(); ///< Called by start()
std::uint16_t pressed_keys(); ///< Bit 0 for F1 to bit 11 for F12

// Test pattern while the keypad page of the menu is open
void set_light_test(LightTest test);
LightTest light_test();
int light_test_step();
}
