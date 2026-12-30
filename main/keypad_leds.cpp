// LED chain of keypad V3. Timing and the frame come from leds.c of Franz
// Höpfinger's keypad V3 test app (Apache-2.0), verified there on the board with
// both chains on the same data line ("solution C").
#include "keypad.hpp"

#include <atomic>
#include <cstring>

#include "driver/rmt_encoder.h"
#include "driver/rmt_tx.h"
#include "esp_check.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "sdkconfig.h"

#include "isobus_terminal_server.hpp"
#include "vt_scene_renderer.hpp"

namespace
{
constexpr char TAG[] = "keypad_leds";
#if CONFIG_ISOVT_KEYPAD_BOARD_NEW
constexpr gpio_num_t DATA_PIN = GPIO_NUM_45;
#else
constexpr gpio_num_t DATA_PIN = GPIO_NUM_2;
#endif
constexpr std::uint32_t RESOLUTION_HZ = 20000000;
constexpr int TICKS_PER_US = RESOLUTION_HZ / 1000000;
constexpr int SHORT_TICKS = 6; // 0.3 us
constexpr int LONG_TICKS = 18; // 0.9 us
constexpr int GAP_US = 100; // the key LEDs reset, the strip does not yet
constexpr int RESET_US = 300;
constexpr int FIRST_KEY_BYTES = 3 * 6; // F7-F9
constexpr int MAXIMUM_SYMBOLS = (keypad::STRIP_BYTES + FIRST_KEY_BYTES + keypad::KEY_BYTES) * 8 + 3;
constexpr int UPDATE_PERIOD_MS = 20;
constexpr int CHASE_PERIOD_MS = 400;

rmt_channel_handle_t channel = nullptr;
rmt_encoder_handle_t encoder = nullptr;
rmt_symbol_word_t *symbols = nullptr;
std::atomic<keypad::LightTest> active_test{ keypad::LightTest::Off };
std::atomic<int> chase_step{ 0 };

int put_bytes(int position, const std::uint8_t *data, int length)
{
    for (int index = 0; index < length; ++index)
    {
        for (int bit = 7; bit >= 0; --bit)
        {
            const bool one = (data[index] & (1U << bit)) != 0;
            rmt_symbol_word_t symbol = {};
            symbol.level0 = 1;
            symbol.duration0 = one ? LONG_TICKS : SHORT_TICKS;
            symbol.level1 = 0;
            symbol.duration1 = one ? SHORT_TICKS : LONG_TICKS;
            symbols[position++] = symbol;
        }
    }
    return position;
}

int put_low(int position, int microseconds)
{
    rmt_symbol_word_t symbol = {};
    symbol.duration0 = microseconds * TICKS_PER_US / 2;
    symbol.duration1 = symbol.duration0;
    symbols[position++] = symbol;
    return position;
}

// F7-F9 take the strip data for their own until the gap, so they get their
// colours at once after it, before the whole chain
bool send(const std::array<std::uint8_t, keypad::KEY_BYTES> &keys,
          const std::array<std::uint8_t, keypad::STRIP_BYTES> &strip)
{
    int count = put_bytes(0, strip.data(), keypad::STRIP_BYTES);
    count = put_low(count, GAP_US);
    count = put_bytes(count, keys.data(), FIRST_KEY_BYTES);
    count = put_low(count, GAP_US);
    count = put_bytes(count, keys.data(), keypad::KEY_BYTES);
    count = put_low(count, RESET_US);
    const rmt_transmit_config_t config = {};
    esp_err_t result = rmt_transmit(channel, encoder, symbols, count * sizeof(rmt_symbol_word_t), &config);
    if (result == ESP_OK)
    {
        result = rmt_tx_wait_all_done(channel, 50);
    }
    if (result != ESP_OK)
    {
        ESP_LOGW(TAG, "LED frame failed: %s", esp_err_to_name(result));
    }
    return result == ESP_OK;
}

keypad::Lights current_lights()
{
    if (vt_scene_renderer::is_keypad_page_open())
    {
        return keypad::page_lights(active_test.load(), chase_step.load(), keypad::pressed_keys());
    }
    keypad::Lights lights;
    active_test.store(keypad::LightTest::Off);
    lights.strip.fill(keypad::WHITE);
    for (int key = 0; key < keypad::KEY_COUNT; ++key)
    {
        std::uint16_t background = 0;
        if (vt_scene_renderer::soft_key_background(key, background))
        {
            lights.keys[key] = keypad::soft_key_light(background);
        }
    }
    return lights;
}

void led_task(void *)
{
    std::array<std::uint8_t, keypad::KEY_BYTES> sent_keys{};
    std::array<std::uint8_t, keypad::STRIP_BYTES> sent_strip{};
    bool sent = false;
    TickType_t last_step = xTaskGetTickCount();
    while (true)
    {
        if (active_test.load() != keypad::LightTest::Chase)
        {
            last_step = xTaskGetTickCount();
        }
        else if (xTaskGetTickCount() - last_step >= pdMS_TO_TICKS(CHASE_PERIOD_MS))
        {
            last_step = xTaskGetTickCount();
            chase_step.fetch_add(1);
            isovt::request_menu_render();
        }
        const auto settings = vt_scene_renderer::get_terminal_settings();
        const auto lights = current_lights();
        const auto keys = keypad::key_bytes(lights, settings.key_light);
        const auto strip = keypad::strip_bytes(lights, settings.strip_light);
        // Each frame shows wrong colours on F7-F9 for a moment, so only on a change
        if (!sent || (keys != sent_keys) || (strip != sent_strip))
        {
            sent = send(keys, strip);
            sent_keys = keys;
            sent_strip = strip;
        }
        vTaskDelay(pdMS_TO_TICKS(sent ? UPDATE_PERIOD_MS : 1000));
    }
}
}

namespace keypad
{
esp_err_t start_leds()
{
    symbols = static_cast<rmt_symbol_word_t *>(
        heap_caps_calloc(MAXIMUM_SYMBOLS, sizeof(rmt_symbol_word_t), MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA));
    ESP_RETURN_ON_FALSE(symbols != nullptr, ESP_ERR_NO_MEM, TAG, "No memory for the LED frame");
    rmt_tx_channel_config_t config = {};
    config.gpio_num = DATA_PIN;
    config.clk_src = RMT_CLK_SRC_DEFAULT;
    config.resolution_hz = RESOLUTION_HZ;
    config.mem_block_symbols = 1024;
    config.trans_queue_depth = 2;
    config.flags.with_dma = true;
    ESP_RETURN_ON_ERROR(rmt_new_tx_channel(&config, &channel), TAG, "RMT channel failed");
    const rmt_copy_encoder_config_t encoder_config = {};
    ESP_RETURN_ON_ERROR(rmt_new_copy_encoder(&encoder_config, &encoder), TAG, "RMT encoder failed");
    ESP_RETURN_ON_ERROR(rmt_enable(channel), TAG, "RMT start failed");
    ESP_RETURN_ON_FALSE(xTaskCreatePinnedToCore(led_task, "keypad_leds", 4096, nullptr, 3, nullptr, 0) == pdPASS,
                        ESP_ERR_NO_MEM, TAG, "No memory for the LED task");
    ESP_LOGI(TAG, "Keypad LEDs on GPIO%d", static_cast<int>(DATA_PIN));
    return ESP_OK;
}

void set_light_test(LightTest test)
{
    chase_step.store(0);
    active_test.store(test);
}

LightTest light_test()
{
    return active_test.load();
}

int light_test_step()
{
    return chase_step.load();
}
}
