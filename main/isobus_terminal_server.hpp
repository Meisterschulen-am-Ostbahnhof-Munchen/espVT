#pragma once

#include <cstdint>

namespace isovt
{
void load_settings();
bool start_local_ui();
bool start();
void on_machine_inactive(std::uint64_t name, std::uint8_t address);
void request_aux_n_status_render();
// The address the VT has claimed, 0xFE (null address) while it has none
std::uint8_t terminal_address();
bool on_touch_pressed(std::uint16_t x, std::uint16_t y);
// The finger is still down, now at x, y
void on_touch_moved(std::uint16_t x, std::uint16_t y);
void on_touch_released();
// Physical soft keys, 1 to 12: 1-6 the outer column, 7-12 the one next to the
// display, both top down like the soft key places on the screen
void on_soft_key_pressed(int number);
void on_soft_key_released(int number);
}
