#pragma once

#include <cstdint>
#include <string>

#include "ui_text.hpp"

namespace vt_view
{
void init();
void set_status(ui_text::Id text);
void set_status(const ui_text::Text &text);
void set_bus_state(bool can_up, bool agisostack_up);
void set_can_diagnostics(const std::string &text);
void set_can_signal_diagnostics(const std::string &text);
void set_gnss_status(const ui_text::Text &text);
void set_section_control_status(const std::string &text);
void set_object_pool_download_progress(bool active, std::uint8_t percent);
void on_machine_ecu_state(std::uint64_t name, std::uint8_t address, bool online);
void on_object_pool_loaded(std::uint64_t client_name, std::size_t bytes);
void on_repaint_requested(std::uint64_t client_name);
void on_active_mask_changed(std::uint64_t client_name, std::uint16_t previous_mask, std::uint16_t active_mask);
void on_soft_key_mask_changed(std::uint64_t client_name, std::uint16_t previous_mask, std::uint16_t active_mask);
void on_focus_changed(std::uint64_t client_name, std::uint16_t object_id, bool input_open);
void on_aux_n_input_device(std::uint64_t device_name, std::uint16_t model_identification_code);
void on_aux_n_assignment_result(std::uint64_t implement_name, std::uint16_t function_object_id, std::uint8_t error_code);
void on_touch(std::uint16_t x, std::uint16_t y, std::size_t count);
bool is_idle_menu_touch(std::uint16_t x, std::uint16_t y);
void set_working_set_visible(bool visible);
// Shows an alarm box on the terminal screen with an OK button and plays the
// alarm tone. It stays until the operator acknowledges it. Each '\n' of the
// message starts a new line (at most 4). The status screen shows it at once;
// over a working set or the menu it shows with the next frame of the scene
// renderer (vt_scene_renderer::render() draws it with draw_alert_overlay()).
void show_alert(const ui_text::Text &message);
bool is_alert_open();
// Draws the alarm box, if one is open, into the frame being drawn.
void draw_alert_overlay();
// True if the touch was taken by a visible alarm box (OK closes it). While the
// box is open it takes every touch.
bool handle_alert_touch(std::uint16_t x, std::uint16_t y);
// Identify VT (ISO 11783-6 D.18): shows the VT Number large on top of every
// screen for duration_ms. The working set screen draws it with
// draw_identification(); take_identification_expired() reports its end once.
void show_identification(std::uint8_t vt_number, std::uint32_t duration_ms);
void draw_identification();
bool take_identification_expired();
// The touch controller did not start. A red bar then stays at the top of
// every screen (status screen, menu, working set) until the next power-up:
// without touch the operator cannot close anything on the terminal anyway.
void set_touch_failed();
bool is_touch_failed();
void draw_persistent_warnings();
}
