// Pins, key numbers and scan timing come from Franz Höpfinger's keypad V3 test
// app (Apache-2.0), verified there on the board.
#include "keypad.hpp"

#include <atomic>

#include "driver/gpio.h"
#include "esp_check.h"
#include "esp_ldo_regulator.h"
#include "esp_log.h"
#include "esp_rom_sys.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "sdkconfig.h"

#include "isobus_terminal_server.hpp"
#include "keypad_matrix.hpp"
#include "touch.hpp"
#include "vt_scene_renderer.hpp"

namespace
{
constexpr char TAG[] = "keypad";
#if CONFIG_ISOVT_KEYPAD_BOARD_NEW
constexpr gpio_num_t OUTPUT_0 = GPIO_NUM_2;
#else
constexpr gpio_num_t OUTPUT_0 = GPIO_NUM_45;
#endif
constexpr gpio_num_t OUTPUTS[keypad::OUTPUT_COUNT] = { OUTPUT_0, GPIO_NUM_46, GPIO_NUM_47 };
constexpr gpio_num_t INPUTS[keypad::INPUT_COUNT] = { GPIO_NUM_5, GPIO_NUM_4, GPIO_NUM_3, GPIO_NUM_48 };
// GPIO39-48 have no supply until LDO channel 4 is on. It also feeds the SD card.
constexpr int GPIO_LDO_CHANNEL = 4;
constexpr int GPIO_LDO_MILLIVOLTS = 3300;
constexpr int SCAN_PERIOD_MS = 2;
constexpr int SETTLE_US = 20; // after switching an output
constexpr int QUEUE_LENGTH = 32;

struct KeyEvent
{
    std::uint8_t number;
    bool pressed;
};

QueueHandle_t events = nullptr;
std::atomic<std::uint16_t> pressed_mask{ 0 };
esp_ldo_channel_handle_t gpio_power = nullptr;
bool input_usable[keypad::INPUT_COUNT] = {};

esp_err_t initialize_pins()
{
    esp_ldo_channel_config_t ldo_config = {};
    ldo_config.chan_id = GPIO_LDO_CHANNEL;
    ldo_config.voltage_mv = GPIO_LDO_MILLIVOLTS;
    ESP_RETURN_ON_ERROR(esp_ldo_acquire_channel(&ldo_config, &gpio_power), TAG, "GPIO39-48 power failed");

    gpio_config_t output_config = {};
    output_config.mode = GPIO_MODE_OUTPUT;
    for (const auto pin : OUTPUTS)
    {
        output_config.pin_bit_mask |= 1ULL << pin;
    }
    ESP_RETURN_ON_ERROR(gpio_config(&output_config), TAG, "Outputs failed");
    for (const auto pin : OUTPUTS)
    {
        gpio_set_level(pin, 0);
    }
    gpio_config_t input_config = {};
    input_config.mode = GPIO_MODE_INPUT;
    input_config.pull_down_en = GPIO_PULLDOWN_ENABLE;
    input_config.hys_ctrl_mode = GPIO_HYS_SOFT_ENABLE; // Schmitt trigger, off by default
    for (const auto pin : INPUTS)
    {
        input_config.pin_bit_mask |= 1ULL << pin;
    }
    ESP_RETURN_ON_ERROR(gpio_config(&input_config), TAG, "Inputs failed");

    // With all outputs low every input reads low. One that does not would hold
    // its three keys down for good, so it is left out.
    esp_rom_delay_us(100);
    for (int input = 0; input < keypad::INPUT_COUNT; ++input)
    {
        input_usable[input] = gpio_get_level(INPUTS[input]) == 0;
        if (!input_usable[input])
        {
            ESP_LOGW(TAG, "GPIO%d is high without a key, its keys are ignored", static_cast<int>(INPUTS[input]));
        }
    }
    return ESP_OK;
}

void scan_task(void *)
{
    keypad::Debouncer debouncer(CONFIG_ISOVT_KEYPAD_DEBOUNCE_SCANS);
    TickType_t wake_time = xTaskGetTickCount();
    while (true)
    {
        for (int output = 0; output < keypad::OUTPUT_COUNT; ++output)
        {
            bool levels[keypad::INPUT_COUNT] = {};
            gpio_set_level(OUTPUTS[output], 1);
            esp_rom_delay_us(SETTLE_US);
            for (int input = 0; input < keypad::INPUT_COUNT; ++input)
            {
                levels[input] = input_usable[input] && (gpio_get_level(INPUTS[input]) != 0);
            }
            gpio_set_level(OUTPUTS[output], 0);
            esp_rom_delay_us(SETTLE_US);
            for (int input = 0; input < keypad::INPUT_COUNT; ++input)
            {
                if (debouncer.update(output, input, levels[input]))
                {
                    const KeyEvent event{ keypad::KEY_NUMBERS[output][input], levels[input] };
                    // A lost release would leave the key held, so wait for room
                    xQueueSend(events, &event, portMAX_DELAY);
                }
            }
        }
        vTaskDelayUntil(&wake_time, pdMS_TO_TICKS(SCAN_PERIOD_MS));
    }
}

// Runs the VT messages and macros of a key, which can take longer than a scan
void event_task(void *)
{
    KeyEvent event{};
    while (true)
    {
        if (xQueueReceive(events, &event, portMAX_DELAY) != pdTRUE)
        {
            continue;
        }
        ESP_LOGI(TAG, "F%u %s", static_cast<unsigned>(event.number), event.pressed ? "down" : "up");
        const auto bit = static_cast<std::uint16_t>(1U << (event.number - 1U));
        if (event.pressed)
        {
            pressed_mask.fetch_or(bit);
        }
        else
        {
            pressed_mask.fetch_and(static_cast<std::uint16_t>(~bit));
        }
        if (vt_scene_renderer::is_keypad_page_open())
        {
            isovt::request_menu_render();
        }
        if (event.pressed)
        {
            isovt::on_soft_key_pressed(event.number);
        }
        else
        {
            isovt::on_soft_key_released(event.number);
        }
    }
}
}

namespace keypad
{
esp_err_t start()
{
    if (events != nullptr)
    {
        return ESP_OK;
    }
    ESP_RETURN_ON_ERROR(initialize_pins(), TAG, "Keypad pins failed");
    events = xQueueCreate(QUEUE_LENGTH, sizeof(KeyEvent));
    ESP_RETURN_ON_FALSE(events != nullptr, ESP_ERR_NO_MEM, TAG, "No memory for the key queue");
    // Same work as the touch task, see touch::TASK_STACK_SIZE
    ESP_RETURN_ON_FALSE(xTaskCreatePinnedToCore(event_task, "keypad", touch::TASK_STACK_SIZE, nullptr, 4, nullptr, 0) == pdPASS,
                        ESP_ERR_NO_MEM, TAG, "No memory for the key task");
    ESP_RETURN_ON_FALSE(xTaskCreatePinnedToCore(scan_task, "keypad_scan", 4096, nullptr, 10, nullptr, 1) == pdPASS,
                        ESP_ERR_NO_MEM, TAG, "No memory for the scan task");
    ESP_LOGI(TAG, "Keypad V3 ready, OUT0 on GPIO%d", static_cast<int>(OUTPUT_0));
    // The keys work without their LEDs
    if (const esp_err_t result = start_leds(); result != ESP_OK)
    {
        ESP_LOGW(TAG, "Keypad LEDs not available: %s", esp_err_to_name(result));
    }
    return ESP_OK;
}

std::uint16_t pressed_keys()
{
    return pressed_mask.load();
}
}
