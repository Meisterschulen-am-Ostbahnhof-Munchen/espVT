#include "lvgl_terminal_view.hpp"
#include "vt_audio.hpp"

#include "board_pins.hpp"
#include "lcd_panel.hpp"
#include "logo_image.hpp"
#include "ui_text.hpp"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>

#include "esp_app_desc.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

namespace
{
constexpr char TAG[] = "vt_view";

constexpr std::uint16_t COLOR_BACKGROUND = 0xFFFF;
constexpr std::uint16_t COLOR_HEADER = 0x10A2;
constexpr std::uint16_t COLOR_ACCENT = 0x3C86;
constexpr std::uint16_t COLOR_OK = 0x05E0;
constexpr std::uint16_t COLOR_MUTED = 0x52AA;
constexpr std::uint16_t COLOR_TEXT = 0xFFFF;
constexpr std::uint16_t COLOR_DARK_TEXT = 0x10A2;
constexpr int MENU_BUTTON_X = 16;
constexpr int MENU_BUTTON_Y = 110;
constexpr int MENU_BUTTON_WIDTH = 64;
constexpr int MENU_BUTTON_HEIGHT = 196;

SemaphoreHandle_t view_mutex = nullptr;
TaskHandle_t render_task_handle = nullptr;
bool panel_ready = false;
bool can_ready = false;
bool stack_ready = false;
bool working_set_visible = false;
bool object_pool_download_active = false;
std::uint8_t object_pool_download_percent = 0;
ui_text::Text status = ui_text::text(ui_text::Id::StatusStarting);
std::string can_diagnostics = "CAN DIAGNOSTICS STARTING";
std::string can_signal_diagnostics = "CAN SIGNAL DIAGNOSTICS STARTING";
ui_text::Text gnss_status = ui_text::text(ui_text::Id::GnssModuleOff);
std::string section_control_status = "SECTION GEO: GNSS INPUT OFF";
ui_text::Text alert_message;

constexpr std::uint16_t COLOR_ALERT = 0xC000;
constexpr int ALERT_X = 132;
constexpr int ALERT_Y = 120;
constexpr int ALERT_WIDTH = 760;
constexpr int ALERT_HEIGHT = 340;
constexpr int ALERT_LINE_Y = ALERT_Y + 86;
constexpr int ALERT_LINE_HEIGHT = 30;
constexpr int ALERT_MAX_LINES = 4;
constexpr int ALERT_OK_WIDTH = 200;
constexpr int ALERT_OK_HEIGHT = 70;
constexpr int ALERT_OK_X = ALERT_X + (ALERT_WIDTH - ALERT_OK_WIDTH) / 2;
constexpr int ALERT_OK_Y = ALERT_Y + ALERT_HEIGHT - ALERT_OK_HEIGHT - 24;

// Identify VT: the VT Number shown and when it ends (esp_timer time)
std::atomic<std::uint8_t> identification_number{ 0 };
std::atomic<std::int64_t> identification_end_us{ 0 };

constexpr int IDENTIFY_X = 232;
constexpr int IDENTIFY_Y = 120;
constexpr int IDENTIFY_WIDTH = 560;
constexpr int IDENTIFY_HEIGHT = 360;
constexpr int IDENTIFY_LABEL_SCALE = 3;
constexpr int IDENTIFY_NUMBER_SCALE = 16;

// Draws the alarm box in UI area coordinates. Each '\n' of the message starts
// a new line.
void render_alert(const ui_text::Text &message)
{
    lcd_panel::fill_rect(ALERT_X - 4, ALERT_Y - 4, ALERT_WIDTH + 8, ALERT_HEIGHT + 8, COLOR_ALERT);
    lcd_panel::fill_rect(ALERT_X, ALERT_Y + 56, ALERT_WIDTH, ALERT_HEIGHT - 56, COLOR_BACKGROUND);
    lcd_panel::draw_text(ALERT_X + 24, ALERT_Y + 14, 3, ui_text::get(ui_text::Id::AlertTitle), COLOR_TEXT);
    const std::string text = message();
    std::size_t line_start = 0;
    for (int line = 0; (line < ALERT_MAX_LINES) && (line_start <= text.size()); ++line)
    {
        const std::size_t line_end = std::min(text.find('\n', line_start), text.size());
        lcd_panel::draw_text(ALERT_X + 24, ALERT_LINE_Y + line * ALERT_LINE_HEIGHT, 2,
                             text.substr(line_start, line_end - line_start).c_str(), COLOR_DARK_TEXT);
        line_start = line_end + 1;
    }
    lcd_panel::fill_rect(ALERT_OK_X, ALERT_OK_Y, ALERT_OK_WIDTH, ALERT_OK_HEIGHT, COLOR_HEADER);
    lcd_panel::draw_text(ALERT_OK_X + 76, ALERT_OK_Y + 22, 3, ui_text::get(ui_text::Id::AlertOk), COLOR_TEXT);
}

void render_locked()
{
    if (!panel_ready || working_set_visible)
    {
        return;
    }

    const esp_err_t begin_result = lcd_panel::begin_frame();
    if (begin_result != ESP_OK)
    {
        ESP_LOGW(TAG, "Terminal frame begin failed: %s", esp_err_to_name(begin_result));
        return;
    }

    lcd_panel::fill(COLOR_BACKGROUND);
    lcd_panel::fill_rect(0, 0, board::LCD_WIDTH, board::UI_Y + 58 * board::UI_SCALE_NUMERATOR / board::UI_SCALE_DENOMINATOR, COLOR_HEADER);
    lcd_panel::use_ui_area();
    lcd_panel::draw_text(32, 18, 3, ui_text::get(ui_text::Id::StatusHeader), COLOR_TEXT);
    lcd_panel::draw_text(764, 18, 2, can_ready ? ui_text::get(ui_text::Id::CanReady) : ui_text::get(ui_text::Id::CanStarting), can_ready ? COLOR_OK : COLOR_TEXT);

    constexpr int logo_area_top = 72;
    constexpr int logo_area_bottom = 382;
    const int logo_top = logo_area_top + (logo_area_bottom - logo_area_top - logo_image::height()) / 2;
    logo_image::draw_centered(logo_top);

    lcd_panel::fill_rect(MENU_BUTTON_X, MENU_BUTTON_Y, MENU_BUTTON_WIDTH, MENU_BUTTON_HEIGHT, COLOR_HEADER);
    lcd_panel::fill_rect(MENU_BUTTON_X + 18, MENU_BUTTON_Y + 18, 28, 4, COLOR_TEXT);
    lcd_panel::fill_rect(MENU_BUTTON_X + 18, MENU_BUTTON_Y + 29, 28, 4, COLOR_TEXT);
    lcd_panel::fill_rect(MENU_BUTTON_X + 18, MENU_BUTTON_Y + 40, 28, 4, COLOR_TEXT);
    lcd_panel::draw_text(MENU_BUTTON_X + 26, MENU_BUTTON_Y + 65, 2, "M", COLOR_TEXT);
    lcd_panel::draw_text(MENU_BUTTON_X + 26, MENU_BUTTON_Y + 93, 2, "E", COLOR_TEXT);
    lcd_panel::draw_text(MENU_BUTTON_X + 26, MENU_BUTTON_Y + 121, 2, "N", COLOR_TEXT);
    lcd_panel::draw_text(MENU_BUTTON_X + 26, MENU_BUTTON_Y + 149, 2, "U", COLOR_TEXT);

    lcd_panel::fill_rect(42, 394, board::UI_WIDTH - 84, 3, COLOR_ACCENT);
    const char *firmware_version = esp_app_get_description()->version;
    lcd_panel::draw_text(board::UI_WIDTH - 42 - lcd_panel::text_length(firmware_version) * 12, 416, 2, firmware_version, COLOR_MUTED);
    if (object_pool_download_active)
    {
        constexpr int progress_x = 42;
        constexpr int progress_y = 448;
        constexpr int progress_width = 820;
        constexpr int progress_height = 30;
        const int filled_width = ((progress_width - 6) * object_pool_download_percent) / 100;
        char percent_text[8];
        std::snprintf(percent_text, sizeof(percent_text), "%u%%", static_cast<unsigned>(object_pool_download_percent));

        lcd_panel::draw_text(42, 416, 2, ui_text::get(ui_text::Id::LoadingMachineData), COLOR_MUTED);
        lcd_panel::fill_rect(progress_x, progress_y, progress_width, progress_height, COLOR_MUTED);
        lcd_panel::fill_rect(progress_x + 3, progress_y + 3, progress_width - 6, progress_height - 6, COLOR_BACKGROUND);
        if (filled_width > 0)
        {
            lcd_panel::fill_rect(progress_x + 3, progress_y + 3, filled_width, progress_height - 6, COLOR_ACCENT);
        }
        lcd_panel::draw_text(890, 453, 2, percent_text, COLOR_DARK_TEXT);
        lcd_panel::draw_text(42, 494, 2, status().c_str(), COLOR_MUTED);
    }
    else
    {
        lcd_panel::draw_text(42, 416, 2, ui_text::get(ui_text::Id::Status), COLOR_MUTED);
        lcd_panel::draw_text(42, 446, 2, status().c_str(), COLOR_DARK_TEXT);
        lcd_panel::draw_text(42, 494, 2, stack_ready ? ui_text::get(ui_text::Id::VtServerReady) : ui_text::get(ui_text::Id::WaitingForMachine), COLOR_MUTED);
    }
    lcd_panel::draw_text(42, 522, 2, can_diagnostics.c_str(), COLOR_MUTED);
    lcd_panel::draw_text(42, 548, 2, can_signal_diagnostics.c_str(), COLOR_MUTED);
    lcd_panel::draw_text(42, 576, 2, gnss_status().c_str(), COLOR_MUTED);
    if (alert_message)
    {
        render_alert(alert_message);
    }
    vt_view::draw_identification();
    vt_view::draw_persistent_warnings();

    const esp_err_t present_result = lcd_panel::present();
    if (present_result != ESP_OK)
    {
        ESP_LOGW(TAG, "Terminal frame present failed: %s", esp_err_to_name(present_result));
    }
}

void request_render()
{
    if ((render_task_handle != nullptr) && panel_ready)
    {
        xTaskNotifyGive(render_task_handle);
    }
}

void render_task(void *)
{
    while (true)
    {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        if ((view_mutex != nullptr) && (xSemaphoreTake(view_mutex, pdMS_TO_TICKS(100)) == pdTRUE))
        {
            render_locked();
            xSemaphoreGive(view_mutex);
        }
    }
}

void render()
{
    request_render();
}

void update_status_and_render(const ui_text::Text &next_status)
{
    if (view_mutex == nullptr)
    {
        return;
    }

    if (xSemaphoreTake(view_mutex, pdMS_TO_TICKS(100)) == pdTRUE)
    {
        status = next_status;
        xSemaphoreGive(view_mutex);
        request_render();
    }
}

void update_bus_state_and_render(bool next_can_ready, bool next_stack_ready)
{
    if (view_mutex == nullptr)
    {
        return;
    }

    if (xSemaphoreTake(view_mutex, pdMS_TO_TICKS(100)) == pdTRUE)
    {
        can_ready = next_can_ready;
        stack_ready = next_stack_ready;
        xSemaphoreGive(view_mutex);
        request_render();
    }
}
}

namespace vt_view
{
void init()
{
    view_mutex = xSemaphoreCreateMutex();
    if (view_mutex == nullptr)
    {
        ESP_LOGE(TAG, "View mutex allocation failed");
        return;
    }

    const esp_err_t result = lcd_panel::init();
    panel_ready = (result == ESP_OK);
    if (!panel_ready)
    {
        ESP_LOGE(TAG, "LCD initialization failed: %s", esp_err_to_name(result));
        return;
    }

    const BaseType_t task_result = xTaskCreatePinnedToCore(
        render_task,
        "view_render",
        4096,
        nullptr,
        2,
        &render_task_handle,
        0);
    if (task_result != pdPASS)
    {
        render_task_handle = nullptr;
        panel_ready = false;
        ESP_LOGE(TAG, "View render task allocation failed");
        return;
    }

    ESP_LOGI(TAG, "VT diagnostics view initialized for %dx%d LCD", board::LCD_WIDTH, board::LCD_HEIGHT);
    render();
}

void set_status(const ui_text::Text &text)
{
    ESP_LOGI(TAG, "%s", text().c_str());
    update_status_and_render(text);
}

void set_status(ui_text::Id text)
{
    set_status(ui_text::text(text));
}

void set_bus_state(bool can_up, bool agisostack_up)
{
    ESP_LOGI(TAG, "CAN=%s AgIsoStack=%s", can_up ? "up" : "down", agisostack_up ? "up" : "disabled");
    update_bus_state_and_render(can_up, agisostack_up);
}

void set_can_diagnostics(const std::string &text)
{
    if (view_mutex == nullptr)
    {
        return;
    }

    if (xSemaphoreTake(view_mutex, pdMS_TO_TICKS(100)) == pdTRUE)
    {
        if (can_diagnostics != text)
        {
            can_diagnostics = text;
            xSemaphoreGive(view_mutex);
            request_render();
            return;
        }
        xSemaphoreGive(view_mutex);
    }
}

void set_can_signal_diagnostics(const std::string &text)
{
    if (view_mutex == nullptr)
    {
        return;
    }

    if (xSemaphoreTake(view_mutex, pdMS_TO_TICKS(100)) == pdTRUE)
    {
        if (can_signal_diagnostics != text)
        {
            can_signal_diagnostics = text;
            xSemaphoreGive(view_mutex);
            request_render();
            return;
        }
        xSemaphoreGive(view_mutex);
    }
}

void set_gnss_status(const ui_text::Text &text)
{
    if (view_mutex == nullptr)
    {
        return;
    }

    if (xSemaphoreTake(view_mutex, pdMS_TO_TICKS(100)) == pdTRUE)
    {
        if (gnss_status() == text())
        {
            xSemaphoreGive(view_mutex);
            return;
        }
        gnss_status = text;
        xSemaphoreGive(view_mutex);
        request_render();
    }
}

void set_section_control_status(const std::string &text)
{
    if (view_mutex == nullptr)
    {
        return;
    }

    if (xSemaphoreTake(view_mutex, pdMS_TO_TICKS(100)) == pdTRUE)
    {
        section_control_status = text;
        xSemaphoreGive(view_mutex);
        request_render();
    }
}

void set_object_pool_download_progress(bool active, std::uint8_t percent)
{
    if (view_mutex == nullptr)
    {
        return;
    }

    percent = percent > 100 ? 100 : percent;
    if (xSemaphoreTake(view_mutex, pdMS_TO_TICKS(100)) == pdTRUE)
    {
        if ((object_pool_download_active != active) || (object_pool_download_percent != percent))
        {
            object_pool_download_active = active;
            object_pool_download_percent = percent;
            xSemaphoreGive(view_mutex);
            request_render();
            return;
        }
        xSemaphoreGive(view_mutex);
    }
}

void on_machine_ecu_state(std::uint64_t name, std::uint8_t address, bool online)
{
    ESP_LOGI(TAG, "Machine ECU NAME=0x%016llx address=%u is %s",
             static_cast<unsigned long long>(name),
             static_cast<unsigned>(address),
             online ? "online" : "offline");

    if (online)
    {
        update_status_and_render(ui_text::text(ui_text::Id::StatusEcuOnline, address));
    }
    else
    {
        update_status_and_render(ui_text::text(ui_text::Id::StatusEcuOffline));
    }
}

void on_object_pool_loaded(std::uint64_t client_name, std::size_t bytes)
{
    ESP_LOGI(TAG, "Object pool loaded: client=0x%016llx bytes=%u",
             static_cast<unsigned long long>(client_name),
             static_cast<unsigned>(bytes));
    update_status_and_render(ui_text::text(ui_text::Id::StatusWorkingSetReceived));
}

void on_repaint_requested(std::uint64_t client_name)
{
    ESP_LOGD(TAG, "Repaint requested for client=0x%016llx", static_cast<unsigned long long>(client_name));
    update_status_and_render(ui_text::text(ui_text::Id::StatusWorkingSetRepaint));
}

void on_active_mask_changed(std::uint64_t client_name, std::uint16_t previous_mask, std::uint16_t active_mask)
{
    ESP_LOGI(TAG, "Active mask client=0x%016llx %u -> %u",
             static_cast<unsigned long long>(client_name),
             previous_mask,
             active_mask);
    update_status_and_render(ui_text::text(ui_text::Id::StatusActiveMask, active_mask));
}

void on_soft_key_mask_changed(std::uint64_t client_name, std::uint16_t previous_mask, std::uint16_t active_mask)
{
    ESP_LOGI(TAG, "Soft key mask client=0x%016llx %u -> %u",
             static_cast<unsigned long long>(client_name),
             previous_mask,
             active_mask);
    update_status_and_render(ui_text::text(ui_text::Id::StatusSoftKeyMask, active_mask));
}

void on_focus_changed(std::uint64_t client_name, std::uint16_t object_id, bool input_open)
{
    ESP_LOGI(TAG, "Focus client=0x%016llx object=%u input=%s",
             static_cast<unsigned long long>(client_name),
             object_id,
             input_open ? "open" : "closed");
    update_status_and_render(ui_text::text(ui_text::Id::StatusFocusObject, object_id));
}

void on_aux_n_input_device(std::uint64_t device_name, std::uint16_t model_identification_code)
{
    ESP_LOGI(TAG, "AUX-N input device NAME=0x%016llx model=%u",
             static_cast<unsigned long long>(device_name),
             model_identification_code);
    update_status_and_render(ui_text::text(ui_text::Id::StatusAuxInputFound));
}

void on_aux_n_assignment_result(std::uint64_t implement_name, std::uint16_t function_object_id, std::uint8_t error_code)
{
    ESP_LOGI(TAG, "AUX-N assignment response implement=0x%016llx function=%u error=0x%02x",
             static_cast<unsigned long long>(implement_name),
             function_object_id,
             error_code);
    update_status_and_render(ui_text::text(ui_text::Id::StatusAuxResult, error_code));
}

void on_touch(std::uint16_t x, std::uint16_t y, std::size_t count)
{
    ESP_LOGI(TAG, "Touch: x=%u y=%u points=%u", x, y, static_cast<unsigned>(count));
}

bool is_idle_menu_touch(std::uint16_t lcd_x, std::uint16_t lcd_y)
{
    const int x = (static_cast<int>(lcd_x) - board::UI_X) * board::UI_SCALE_DENOMINATOR / board::UI_SCALE_NUMERATOR;
    const int y = (static_cast<int>(lcd_y) - board::UI_Y) * board::UI_SCALE_DENOMINATOR / board::UI_SCALE_NUMERATOR;
    if (view_mutex == nullptr)
    {
        return false;
    }

    bool idle_screen_visible = false;
    if (xSemaphoreTake(view_mutex, pdMS_TO_TICKS(20)) == pdTRUE)
    {
        idle_screen_visible = panel_ready && !working_set_visible;
        xSemaphoreGive(view_mutex);
    }
    return idle_screen_visible &&
           (x >= MENU_BUTTON_X) && (x < MENU_BUTTON_X + MENU_BUTTON_WIDTH) &&
           (y >= MENU_BUTTON_Y) && (y < MENU_BUTTON_Y + MENU_BUTTON_HEIGHT);
}

void set_working_set_visible(bool visible)
{
    if (view_mutex == nullptr)
    {
        return;
    }

    if (xSemaphoreTake(view_mutex, pdMS_TO_TICKS(100)) == pdTRUE)
    {
        working_set_visible = visible;
        xSemaphoreGive(view_mutex);
        if (!visible)
        {
            request_render();
        }
    }
}

void show_alert(const ui_text::Text &message)
{
    ESP_LOGW(TAG, "Alert: %s", message().c_str());
    if (view_mutex == nullptr)
    {
        return;
    }
    if (xSemaphoreTake(view_mutex, pdMS_TO_TICKS(100)) == pdTRUE)
    {
        alert_message = message;
        xSemaphoreGive(view_mutex);
        request_render();
    }
    vt_audio::play_test_alarm();
}

bool is_alert_open()
{
    bool open = false;
    if ((view_mutex != nullptr) && (xSemaphoreTake(view_mutex, pdMS_TO_TICKS(20)) == pdTRUE))
    {
        open = static_cast<bool>(alert_message);
        xSemaphoreGive(view_mutex);
    }
    return open;
}

void draw_alert_overlay()
{
    ui_text::Text message;
    if ((view_mutex != nullptr) && (xSemaphoreTake(view_mutex, pdMS_TO_TICKS(20)) == pdTRUE))
    {
        message = alert_message;
        xSemaphoreGive(view_mutex);
    }
    if (message)
    {
        lcd_panel::use_ui_area();
        render_alert(message);
    }
}

bool handle_alert_touch(std::uint16_t lcd_x, std::uint16_t lcd_y)
{
    const int x = (static_cast<int>(lcd_x) - board::UI_X) * board::UI_SCALE_DENOMINATOR / board::UI_SCALE_NUMERATOR;
    const int y = (static_cast<int>(lcd_y) - board::UI_Y) * board::UI_SCALE_DENOMINATOR / board::UI_SCALE_NUMERATOR;
    if (view_mutex == nullptr)
    {
        return false;
    }

    bool taken = false;
    bool closed = false;
    if (xSemaphoreTake(view_mutex, pdMS_TO_TICKS(20)) == pdTRUE)
    {
        // The box is on top of the status screen and of a shown working set alike
        if (panel_ready && alert_message)
        {
            taken = true;
            if ((x >= ALERT_OK_X) && (x < ALERT_OK_X + ALERT_OK_WIDTH) &&
                (y >= ALERT_OK_Y) && (y < ALERT_OK_Y + ALERT_OK_HEIGHT))
            {
                alert_message = nullptr;
                closed = true;
            }
        }
        xSemaphoreGive(view_mutex);
    }
    if (closed)
    {
        ESP_LOGI(TAG, "Alert acknowledged");
        request_render();
    }
    return taken;
}

void show_identification(std::uint8_t vt_number, std::uint32_t duration_ms)
{
    identification_end_us.store(esp_timer_get_time() + static_cast<std::int64_t>(duration_ms) * 1000);
    identification_number.store(vt_number);
    request_render();
}

void draw_identification()
{
    const std::uint8_t number = identification_number.load();
    if (number == 0)
    {
        return;
    }
    char number_text[4];
    std::snprintf(number_text, sizeof(number_text), "%u", static_cast<unsigned>(number));
    const char *label = ui_text::get(ui_text::Id::IdentifyVtNumber);

    lcd_panel::use_ui_area();
    lcd_panel::fill_rect(IDENTIFY_X - 6, IDENTIFY_Y - 6, IDENTIFY_WIDTH + 12, IDENTIFY_HEIGHT + 12, COLOR_HEADER);
    lcd_panel::fill_rect(IDENTIFY_X, IDENTIFY_Y, IDENTIFY_WIDTH, IDENTIFY_HEIGHT, COLOR_BACKGROUND);
    const int label_width = lcd_panel::text_length(label) * 6 * IDENTIFY_LABEL_SCALE;
    lcd_panel::draw_text(IDENTIFY_X + (IDENTIFY_WIDTH - label_width) / 2, IDENTIFY_Y + 36, IDENTIFY_LABEL_SCALE, label,
                         COLOR_DARK_TEXT);
    const int number_width = static_cast<int>(std::strlen(number_text)) * 6 * IDENTIFY_NUMBER_SCALE;
    // The digits are 7 scale steps high, below the label
    lcd_panel::draw_text(IDENTIFY_X + (IDENTIFY_WIDTH - number_width) / 2,
                         IDENTIFY_Y + 120 + (IDENTIFY_HEIGHT - 120 - 7 * IDENTIFY_NUMBER_SCALE) / 2,
                         IDENTIFY_NUMBER_SCALE, number_text, COLOR_ACCENT);
}

namespace
{
std::atomic<bool> touch_failed{ false };
}

void set_touch_failed()
{
    touch_failed.store(true);
    request_render();
}

bool is_touch_failed()
{
    return touch_failed.load();
}

void draw_persistent_warnings()
{
    if (!touch_failed.load())
    {
        return;
    }
    constexpr int BAR_HEIGHT = 40;
    lcd_panel::use_full_screen();
    lcd_panel::fill_rect(0, 0, board::LCD_WIDTH, BAR_HEIGHT, COLOR_ALERT);
    lcd_panel::draw_text(12, 8, 2, ui_text::get(ui_text::Id::TouchNotReady), COLOR_TEXT);
    lcd_panel::use_ui_area();
}

bool take_identification_expired()
{
    if ((identification_number.load() == 0) || (esp_timer_get_time() < identification_end_us.load()))
    {
        return false;
    }
    identification_number.store(0);
    request_render();
    return true;
}
}
