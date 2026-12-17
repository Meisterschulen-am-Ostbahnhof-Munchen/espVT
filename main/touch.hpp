#pragma once

#include <cstdint>

#include "esp_err.h"
#include "sdkconfig.h"

// Touch controller of the selected board. Touches are delivered in LCD
// coordinates to isovt::on_touch_pressed()/on_touch_released().
namespace touch
{
// The touch task runs a pressed object's macros through the VT server
// (isovt::on_touch_pressed()/on_touch_released() -> process_macro()). A macro
// command such as Change Active Mask runs
// VirtualTerminalServer::process_connection_dependent_messages(), whose stack
// frame alone is about 7 KB, so 4 KB overflowed. Nested macros take about
// 1 KB per level (VT server built at -Os) and the server refuses one when less
// than 6 KB are left; AEF ISO11783-06-013 nests 9 from one key press, so the
// P4, which has the internal RAM, gets the same 24 KB as the CAN threads.
#if CONFIG_IDF_TARGET_ESP32P4
constexpr std::uint32_t TASK_STACK_SIZE = 24576;
#else
constexpr std::uint32_t TASK_STACK_SIZE = 16384;
#endif

esp_err_t start();
bool is_ready();
}
