#include "vt_audio.hpp"

#include "driver/i2s_std.h"
#include "sdkconfig.h"
#if CONFIG_ISOVT_BOARD_GUITION_JC8012P4A1C
#include "board_pins.hpp"
#include "board_support.hpp"
#include "esp_codec_dev.h"
#include "esp_codec_dev_defaults.h"
#endif
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>

#ifndef CONFIG_ISOVT_AUDIO_DEFAULT_VOLUME
#define CONFIG_ISOVT_AUDIO_DEFAULT_VOLUME 70
#endif

#ifndef CONFIG_ISOVT_AUDIO_ALARM_VOLUME
#define CONFIG_ISOVT_AUDIO_ALARM_VOLUME 90
#endif

namespace
{
constexpr char TAG[] = "vt_audio";
constexpr std::uint32_t SAMPLE_RATE = 32000;
constexpr std::size_t FRAMES_PER_BLOCK = 256;
constexpr double TWO_PI = 6.28318530717958647692;
// Ramps at the start and end of every tone keep the amplifier from clicking.
constexpr std::uint32_t FADE_FRAMES = SAMPLE_RATE * 5U / 1000U;
#if CONFIG_ISOVT_BOARD_GUITION_JC8012P4A1C
// JC8012 speaker: ES8311 at a fixed codec volume of 100 and at most 0.3 of full
// scale. Tested on the board with a 4 ohm 2 W 28x28 mm cavity speaker (clean);
// a 4 ohm 3 W one distorts at this setting. Full-scale samples at high codec
// volume brown out the 5 V supply on a PC USB port, hence the amplitude cap.
// At the AEF bench (5 V from a DC-DC converter limited to 3 A) a long 200 or
// 300 Hz tone at 0.3 still cut the supply after about a second (11999,
// 11354), so the cap is halved to 0.15 until that is checked live.
constexpr int CODEC_OUTPUT_VOLUME = 100;
constexpr std::int32_t MAX_AMPLITUDE = 4915;
#else
constexpr std::int32_t MAX_AMPLITUDE = 28000;
#endif

struct SignalCommand
{
    std::uint8_t activations;
    std::uint16_t frequency_hz;
    std::uint16_t duration_ms;
    std::uint16_t off_time_ms;
    bool apply_machine_volume;
};

QueueHandle_t signal_queue = nullptr;
TaskHandle_t audio_task_handle = nullptr;
i2s_chan_handle_t tx_channel = nullptr;
#if CONFIG_ISOVT_BOARD_GUITION_JC8012P4A1C
i2s_chan_handle_t rx_channel = nullptr;
esp_codec_dev_handle_t codec = nullptr;
// esp_codec_dev_delete() frees only the device wrapper; these are freed separately.
const audio_codec_data_if_t *data_interface = nullptr;
const audio_codec_ctrl_if_t *control_interface = nullptr;
const audio_codec_gpio_if_t *gpio_interface = nullptr;
const audio_codec_if_t *codec_interface = nullptr;
#endif
std::atomic<std::uint8_t> control_volume{ CONFIG_ISOVT_AUDIO_DEFAULT_VOLUME };
std::atomic<std::uint8_t> requested_control_volume{ 100U };
std::atomic<std::uint8_t> alarm_volume{ CONFIG_ISOVT_AUDIO_ALARM_VOLUME };
std::atomic<bool> audio_muted{ false };
std::atomic<std::uint8_t> active_alarm_signal{ 4 };
std::atomic<std::uint8_t> pending_alarm_signal{ 4 };
// A working set's Control Audio Signal is playing or queued
std::atomic<bool> control_signal_active{ false };
std::atomic<bool> control_signal_terminated{ false };
// An Alarm Mask signal is playing; a Control Audio Signal does not cut it
// (ISO 11783-6 F.10), only a new alarm signal or the end of the alarm does
std::atomic<bool> alarm_playing{ false };
std::atomic<bool> alarm_stop{ false };
double phase = 0.0;

bool take_pending_command(SignalCommand &command)
{
    return xQueueReceive(signal_queue, &command, 0) == pdTRUE;
}

esp_err_t write_samples(const std::int16_t *samples, std::size_t bytes)
{
#if CONFIG_ISOVT_BOARD_GUITION_JC8012P4A1C
    // Blocks until the I2S DMA has taken the data.
    return (esp_codec_dev_write(codec, const_cast<std::int16_t *>(samples), static_cast<int>(bytes)) == ESP_CODEC_DEV_OK) ?
               ESP_OK :
               ESP_FAIL;
#else
    std::size_t written = 0;
    return i2s_channel_write(tx_channel, samples, bytes, &written, pdMS_TO_TICKS(100));
#endif
}

bool write_audio(std::uint32_t duration_ms,
                 std::uint16_t start_frequency_hz,
                 std::uint16_t end_frequency_hz,
                 std::uint8_t volume_percent,
                 SignalCommand &pending)
{
    std::array<std::int16_t, FRAMES_PER_BLOCK * 2> samples = {};
    std::uint32_t remaining_frames = (SAMPLE_RATE * duration_ms) / 1000U;
    const std::uint32_t total_frames = remaining_frames;
    const std::uint8_t effective_volume = audio_muted.load() ? 0U : std::min<std::uint8_t>(volume_percent, 100U);
    const std::int32_t amplitude = (MAX_AMPLITUDE * effective_volume) / 100;
    std::uint32_t rendered_frames = 0;

    while (remaining_frames > 0U)
    {
        if (alarm_playing.load())
        {
            if (alarm_stop.load() || (pending_alarm_signal.load() != 4U))
            {
                return false;
            }
        }
        else if (take_pending_command(pending))
        {
            return false;
        }
        // An Alarm Mask signal ends a working set's signal (ISO 11783-6 4.6.14 c)
        if (control_signal_active.load() && (pending_alarm_signal.load() != 4U))
        {
            control_signal_active.store(false);
            control_signal_terminated.store(true);
            pending = {};
            return false;
        }

        const std::size_t frames = std::min<std::uint32_t>(remaining_frames, FRAMES_PER_BLOCK);
        for (std::size_t frame = 0; frame < frames; ++frame)
        {
            const double progress = (total_frames > 1U) ?
                                        static_cast<double>(rendered_frames) / (total_frames - 1U) :
                                        0.0;
            const double frequency_hz = start_frequency_hz +
                                        (static_cast<double>(end_frequency_hz) - start_frequency_hz) * progress;
            const double phase_step = TWO_PI * std::clamp(frequency_hz, 100.0, 10000.0) / SAMPLE_RATE;
            const std::uint32_t to_end = total_frames - rendered_frames;
            const double envelope = std::min({ 1.0,
                                               static_cast<double>(rendered_frames) / FADE_FRAMES,
                                               static_cast<double>(to_end) / FADE_FRAMES });
            const std::int16_t sample = (start_frequency_hz == 0U) ?
                                            0 :
                                            static_cast<std::int16_t>(std::sin(phase) * amplitude * envelope);
            samples[frame * 2] = sample;
            samples[frame * 2 + 1] = sample;
            phase += phase_step;
            if (phase >= TWO_PI)
            {
                phase -= TWO_PI;
            }
            ++rendered_frames;
        }

        const esp_err_t result = write_samples(samples.data(), frames * 2U * sizeof(std::int16_t));
        if (result != ESP_OK)
        {
            ESP_LOGW(TAG, "Audio write failed: %s", esp_err_to_name(result));
            vTaskDelay(pdMS_TO_TICKS(10));
        }
        remaining_frames -= static_cast<std::uint32_t>(frames);
    }
    return true;
}

void silence()
{
    std::array<std::int16_t, FRAMES_PER_BLOCK * 2> samples = {};
    write_samples(samples.data(), samples.size() * sizeof(std::int16_t));
}

bool play_sweep(std::uint16_t start_frequency_hz,
                std::uint16_t end_frequency_hz,
                std::uint8_t volume_percent,
                std::uint32_t duration_ms,
                SignalCommand &pending)
{
    return write_audio(duration_ms,
                       start_frequency_hz,
                       end_frequency_hz,
                       volume_percent,
                       pending);
}

bool play_interval(std::uint16_t frequency_hz,
                   std::uint8_t volume_percent,
                   std::uint32_t on_ms,
                   std::uint32_t off_ms,
                   SignalCommand &pending)
{
    if (!write_audio(on_ms, frequency_hz, frequency_hz, volume_percent, pending))
    {
        silence();
        return false;
    }
    if ((off_ms > 0U) && !write_audio(off_ms, 0, 0, 0, pending))
    {
        return false;
    }
    silence();
    return true;
}

bool play_alarm_once(std::uint8_t signal, SignalCommand &pending)
{
    const std::uint8_t volume = alarm_volume.load();
    ESP_LOGI(TAG, "Playing alarm %u at %u%% (muted=%u)",
             static_cast<unsigned>(signal),
             static_cast<unsigned>(volume),
             audio_muted.load() ? 1U : 0U);
    switch (signal)
    {
        case 0:
            if (!play_sweep(1100, 1500, volume, 220, pending))
            {
                silence();
                return false;
            }
            if (!play_sweep(2020, 2020, volume, 980, pending))
            {
                silence();
                return false;
            }
            silence();
            return true;
        case 1:
            for (int pulse = 0; pulse < 2; ++pulse)
            {
                if (!play_interval(920, volume, 220, 55, pending) ||
                    !play_interval(1380, volume, 220, (pulse == 0) ? 110 : 0, pending))
                {
                    return false;
                }
            }
            return true;
        case 2:
            if (!play_interval(1800, volume, 40, 30, pending))
            {
                return false;
            }
            for (int pulse = 0; pulse < 4; ++pulse)
            {
                if (!play_interval(1220,
                                   volume,
                                   70,
                                   (pulse < 3) ? 30 : 0,
                                   pending))
                {
                    return false;
                }
            }
            return true;
        default:
            return true;
    }
}

void audio_task(void *)
{
    SignalCommand command = {};
    bool has_command = false;
    silence();

    while (true)
    {
        if (!has_command)
        {
            const std::uint8_t alarm = pending_alarm_signal.exchange(4U);
            if (alarm != 4U)
            {
                alarm_stop.store(false);
                alarm_playing.store(true);
                const std::int64_t started_us = esp_timer_get_time();
                ESP_LOGI(TAG, "Alarm mask signal %u: start", static_cast<unsigned>(alarm));
                SignalCommand unused = {};
                const bool completed = play_alarm_once(alarm, unused);
                silence();
                alarm_playing.store(false);
                ESP_LOGI(TAG, "Alarm mask signal %u: %s after %lld ms", static_cast<unsigned>(alarm),
                         completed ? "completed" : (alarm_stop.load() ? "stopped" : "replaced by a new alarm"),
                         static_cast<long long>((esp_timer_get_time() - started_us) / 1000));
                continue;
            }
            has_command = (xQueueReceive(signal_queue, &command, 0) == pdTRUE);
            if (!has_command)
            {
                // Keep the I2S DMA supplied with zero samples. Some MAX98357A
                // boards otherwise repeat stale data after the last tone.
                silence();
                continue;
            }
        }

        if (!has_command)
        {
            continue;
        }

        has_command = false;
        if ((command.activations == 0U) || (command.frequency_hz == 0U) || (command.duration_ms == 0U))
        {
            if (command.apply_machine_volume || (command.activations == 0U))
            {
                control_signal_active.store(false);
            }
            silence();
            continue;
        }

        ESP_LOGI(TAG, "Audio signal: %u x %u Hz, %u/%u ms",
                 static_cast<unsigned>(command.activations),
                 static_cast<unsigned>(command.frequency_hz),
                 static_cast<unsigned>(command.duration_ms),
                 static_cast<unsigned>(command.off_time_ms));
        for (std::uint16_t activation = 0; activation < command.activations; ++activation)
        {
            SignalCommand replacement = {};
            const std::uint32_t off_time = (activation + 1U < command.activations) ? command.off_time_ms : 0U;
            std::uint8_t volume = control_volume.load();
            if (command.apply_machine_volume)
            {
                volume = static_cast<std::uint8_t>((static_cast<std::uint16_t>(volume) *
                                                    requested_control_volume.load()) /
                                                   100U);
            }
            if (!play_interval(command.frequency_hz,
                               volume,
                               command.duration_ms,
                               off_time,
                               replacement))
            {
                command = replacement;
                has_command = true;
                break;
            }
        }
        if (!has_command && command.apply_machine_volume)
        {
            control_signal_active.store(false);
        }
    }
}

#if CONFIG_ISOVT_ENABLE_AUDIO
void stop_output()
{
#if CONFIG_ISOVT_BOARD_GUITION_JC8012P4A1C
    if (codec != nullptr)
    {
        esp_codec_dev_close(codec);
        esp_codec_dev_delete(codec);
        codec = nullptr;
    }
    // Same order as the esp_codec_dev test board: the codec before its control
    // and GPIO interfaces, the data interface before the I2S channels it uses.
    if (codec_interface != nullptr)
    {
        audio_codec_delete_codec_if(codec_interface);
        codec_interface = nullptr;
    }
    if (control_interface != nullptr)
    {
        audio_codec_delete_ctrl_if(control_interface);
        control_interface = nullptr;
    }
    if (gpio_interface != nullptr)
    {
        audio_codec_delete_gpio_if(gpio_interface);
        gpio_interface = nullptr;
    }
    if (data_interface != nullptr)
    {
        audio_codec_delete_data_if(data_interface);
        data_interface = nullptr;
    }
    for (auto *channel : { &tx_channel, &rx_channel })
    {
        if (*channel != nullptr)
        {
            i2s_channel_disable(*channel);
            i2s_del_channel(*channel);
            *channel = nullptr;
        }
    }
#else
    if (tx_channel != nullptr)
    {
        i2s_channel_disable(tx_channel);
        i2s_del_channel(tx_channel);
        tx_channel = nullptr;
    }
#endif
}

#if CONFIG_ISOVT_BOARD_GUITION_JC8012P4A1C
// ES8311 on the touch I2C bus, as in the board's tested speaker demo. The codec
// stays open: opening it switches the NS4150 amplifier on, and switching it per
// tone would pop.
esp_err_t start_output()
{
    const i2c_master_bus_handle_t i2c_bus = board::get_i2c_bus();
    if (i2c_bus == nullptr)
    {
        return ESP_ERR_INVALID_STATE;
    }

    i2s_chan_config_t channel_config = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_0, I2S_ROLE_MASTER);
    channel_config.dma_desc_num = 6;
    channel_config.dma_frame_num = FRAMES_PER_BLOCK;
    channel_config.auto_clear = true; // silence instead of stale data on underrun
    esp_err_t result = i2s_new_channel(&channel_config, &tx_channel, &rx_channel);
    if (result != ESP_OK)
    {
        // If only the RX registration failed, the TX channel stays allocated.
        stop_output();
        return result;
    }

    i2s_std_config_t standard_config = {};
    standard_config.clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(SAMPLE_RATE);
    standard_config.slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_STEREO);
    standard_config.gpio_cfg.mclk = board::AUDIO_I2S_MCLK;
    standard_config.gpio_cfg.bclk = board::AUDIO_I2S_BCLK;
    standard_config.gpio_cfg.ws = board::AUDIO_I2S_WS;
    standard_config.gpio_cfg.dout = board::AUDIO_I2S_DOUT;
    standard_config.gpio_cfg.din = board::AUDIO_I2S_DIN;
    for (auto *channel : { tx_channel, rx_channel })
    {
        if (result == ESP_OK)
        {
            result = i2s_channel_init_std_mode(channel, &standard_config);
        }
        if (result == ESP_OK)
        {
            result = i2s_channel_enable(channel);
        }
    }
    if (result != ESP_OK)
    {
        stop_output();
        return result;
    }

    audio_codec_i2s_cfg_t data_config = {};
    data_config.port = I2S_NUM_0;
    data_config.rx_handle = rx_channel;
    data_config.tx_handle = tx_channel;
    data_interface = audio_codec_new_i2s_data(&data_config);

    audio_codec_i2c_cfg_t control_config = {};
    control_config.port = I2C_NUM_0;
    control_config.addr = ES8311_CODEC_DEFAULT_ADDR;
    control_config.bus_handle = i2c_bus; // shared with the touch controller
    control_interface = audio_codec_new_i2c_ctrl(&control_config);
    gpio_interface = audio_codec_new_gpio();

    es8311_codec_cfg_t codec_config = {};
    codec_config.codec_mode = ESP_CODEC_DEV_WORK_MODE_BOTH; // the mode tested on the board
    codec_config.ctrl_if = control_interface;
    codec_config.gpio_if = gpio_interface;
    codec_config.pa_pin = board::AUDIO_AMPLIFIER_ENABLE;
    codec_config.use_mclk = true;
    codec_config.hw_gain.pa_voltage = 5.0F;
    codec_config.hw_gain.codec_dac_voltage = 3.3F;
    codec_interface = es8311_codec_new(&codec_config);
    if ((data_interface == nullptr) || (control_interface == nullptr) || (gpio_interface == nullptr) ||
        (codec_interface == nullptr))
    {
        ESP_LOGE(TAG, "ES8311 interface setup failed");
        stop_output();
        return ESP_FAIL;
    }

    esp_codec_dev_cfg_t device_config = {};
    device_config.dev_type = ESP_CODEC_DEV_TYPE_IN_OUT;
    device_config.codec_if = codec_interface;
    device_config.data_if = data_interface;
    codec = esp_codec_dev_new(&device_config);
    esp_codec_dev_sample_info_t sample_info = {};
    sample_info.sample_rate = SAMPLE_RATE;
    sample_info.channel = 2;
    sample_info.bits_per_sample = 16;
    if ((codec == nullptr) || (esp_codec_dev_open(codec, &sample_info) != ESP_CODEC_DEV_OK) ||
        (esp_codec_dev_set_out_vol(codec, CODEC_OUTPUT_VOLUME) != ESP_CODEC_DEV_OK))
    {
        ESP_LOGE(TAG, "ES8311 codec open failed");
        stop_output();
        return ESP_FAIL;
    }
    ESP_LOGI(TAG, "ES8311 speaker ready: codec volume %d, %lu Hz", CODEC_OUTPUT_VOLUME,
             static_cast<unsigned long>(SAMPLE_RATE));
    return ESP_OK;
}
#else
esp_err_t start_output()
{
    i2s_chan_config_t channel_config = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_AUTO, I2S_ROLE_MASTER);
    channel_config.dma_desc_num = 6;
    channel_config.dma_frame_num = FRAMES_PER_BLOCK;
    esp_err_t result = i2s_new_channel(&channel_config, &tx_channel, nullptr);
    if (result != ESP_OK)
    {
        return result;
    }

    const i2s_std_config_t standard_config = {
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(SAMPLE_RATE),
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_STEREO),
        .gpio_cfg = {
            .mclk = I2S_GPIO_UNUSED,
            .bclk = static_cast<gpio_num_t>(CONFIG_ISOVT_AUDIO_I2S_BCLK_GPIO),
            .ws = static_cast<gpio_num_t>(CONFIG_ISOVT_AUDIO_I2S_WS_GPIO),
            .dout = static_cast<gpio_num_t>(CONFIG_ISOVT_AUDIO_I2S_DOUT_GPIO),
            .din = I2S_GPIO_UNUSED,
            .invert_flags = {
                .mclk_inv = false,
                .bclk_inv = false,
                .ws_inv = false,
            },
        },
    };
    result = i2s_channel_init_std_mode(tx_channel, &standard_config);
    if (result == ESP_OK)
    {
        result = i2s_channel_enable(tx_channel);
    }
    if (result != ESP_OK)
    {
        i2s_del_channel(tx_channel);
        tx_channel = nullptr;
        return result;
    }
    ESP_LOGI(TAG, "MAX98357A I2S ready: BCLK=%d WS=%d DIN=%d",
             CONFIG_ISOVT_AUDIO_I2S_BCLK_GPIO,
             CONFIG_ISOVT_AUDIO_I2S_WS_GPIO,
             CONFIG_ISOVT_AUDIO_I2S_DOUT_GPIO);
    return ESP_OK;
}
#endif
#endif
}

namespace vt_audio
{
esp_err_t start()
{
#if CONFIG_ISOVT_ENABLE_AUDIO
    if (audio_task_handle != nullptr)
    {
        return ESP_OK;
    }

    esp_err_t result = start_output();
    if (result != ESP_OK)
    {
        return result;
    }

    signal_queue = xQueueCreate(1, sizeof(SignalCommand));
    if (signal_queue == nullptr)
    {
        stop_output();
        return ESP_ERR_NO_MEM;
    }
    if (xTaskCreatePinnedToCore(audio_task, "vt_audio", 4096, nullptr, 4, &audio_task_handle, 0) != pdPASS)
    {
        vQueueDelete(signal_queue);
        signal_queue = nullptr;
        stop_output();
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
#else
    return ESP_ERR_NOT_SUPPORTED;
#endif
}

bool is_enabled()
{
#if CONFIG_ISOVT_ENABLE_AUDIO
    return audio_task_handle != nullptr;
#else
    return false;
#endif
}

void play_control_signal(std::uint8_t activations,
                         std::uint16_t frequency_hz,
                         std::uint16_t duration_ms,
                         std::uint16_t off_time_ms)
{
    if (signal_queue == nullptr)
    {
        return;
    }
    const SignalCommand command = { activations, frequency_hz, duration_ms, off_time_ms, true };
    control_signal_active.store((activations > 0U) && (frequency_hz > 0U) && (duration_ms > 0U));
    xQueueOverwrite(signal_queue, &command);
}

void set_control_volume(std::uint8_t volume_percent)
{
    control_volume.store(std::min<std::uint8_t>(volume_percent, 100U));
}

void set_requested_control_volume(std::uint8_t volume_percent)
{
    requested_control_volume.store(std::min<std::uint8_t>(volume_percent, 100U));
    ESP_LOGI(TAG, "Machine requested audio volume: %u%% (terminal limit: %u%%)",
             static_cast<unsigned>(requested_control_volume.load()),
             static_cast<unsigned>(control_volume.load()));
}

void set_alarm_volume(std::uint8_t volume_percent)
{
    alarm_volume.store(std::min<std::uint8_t>(volume_percent, 100U));
}

void set_muted(bool muted)
{
    audio_muted.store(muted);
    if (muted && (signal_queue != nullptr))
    {
        const SignalCommand stop = {};
        xQueueOverwrite(signal_queue, &stop);
    }
}

std::uint8_t get_control_volume()
{
    return control_volume.load();
}

std::uint8_t get_alarm_volume()
{
    return alarm_volume.load();
}

bool is_muted()
{
    return audio_muted.load();
}

void play_test_control()
{
    if (signal_queue == nullptr)
    {
        return;
    }
    const SignalCommand command = { 2, 1200, 160, 100, false };
    xQueueOverwrite(signal_queue, &command);
}

void play_test_alarm()
{
    pending_alarm_signal.store(1U);
}

void set_alarm_signal(std::uint8_t acoustic_signal)
{
    // Alarm Mask acoustic signal: 0 highest, 1 medium, 2 lowest priority, 3 none (silent)
    const std::uint8_t normalized = (acoustic_signal <= 2U) ? acoustic_signal : 4U;
    if (active_alarm_signal.exchange(normalized) == normalized)
    {
        return;
    }
    if (normalized == 4U)
    {
        // The alarm is no longer shown; its signal ends
        alarm_stop.store(true);
        return;
    }
    pending_alarm_signal.store(normalized);
}

bool is_alarm_playing()
{
    return alarm_playing.load();
}

bool is_control_signal_active()
{
    return control_signal_active.load();
}

bool take_control_signal_terminated()
{
    return control_signal_terminated.exchange(false);
}
}
