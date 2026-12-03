#include "screen_capture.hpp"

#include "sdkconfig.h"

#if CONFIG_ISOVT_SCREEN_CAPTURE

#include "board_pins.hpp"
#include "lcd_panel.hpp"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <dirent.h>
#include <memory>
#include <mutex>

#include "driver/gpio.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "esp_log.h"
#include "esp_vfs_fat.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "usb/msc_host.h"
#include "usb/msc_host_vfs.h"
#include "usb/usb_host.h"

namespace screen_capture
{
namespace
{
constexpr const char *TAG = "screen_capture";
constexpr const char *MOUNT_POINT = "/usb";

enum class EventKind : std::uint8_t
{
    Connected,
    Disconnected,
    Capture,
};

struct Event
{
    EventKind kind;
    std::uint8_t address;
    msc_host_device_handle_t device;
};

QueueHandle_t events = nullptr;
std::atomic<bool> media_ready{ false };
std::atomic<bool> capture_pending{ false };
// When the pending capture was requested; a capture that hangs (e.g. a stuck
// USB transfer) must not block the next request forever.
std::atomic<std::int64_t> capture_requested_us{ 0 };
constexpr std::int64_t CAPTURE_TIMEOUT_US = 20LL * 1000 * 1000;
std::mutex request_mutex;
std::uint32_t requested_delay_ms = 0;
Done requested_done;

msc_host_device_handle_t mounted_device = nullptr;
msc_host_vfs_handle_t mounted_vfs = nullptr;
// Next image number; 0 = not scanned yet. Numbers continue after the highest
// IMG#####.BMP found on the stick.
std::uint32_t next_image_number = 0;

void usb_library_task(void *)
{
    while (true)
    {
        std::uint32_t flags = 0;
        usb_host_lib_handle_events(portMAX_DELAY, &flags);
        if ((flags & USB_HOST_LIB_EVENT_FLAGS_NO_CLIENTS) != 0U)
        {
            usb_host_device_free_all();
        }
    }
}

void msc_event_callback(const msc_host_event_t *event, void *)
{
    Event message{};
    if (event->event == msc_host_event_t::MSC_DEVICE_CONNECTED)
    {
        message.kind = EventKind::Connected;
        message.address = event->device.address;
    }
    else if (event->event == msc_host_event_t::MSC_DEVICE_DISCONNECTED)
    {
        message.kind = EventKind::Disconnected;
        message.device = event->device.handle;
    }
    else
    {
        return;
    }
    xQueueSend(events, &message, 0);
}

void unmount()
{
    media_ready.store(false);
    if (mounted_vfs != nullptr)
    {
        msc_host_vfs_unregister(mounted_vfs);
        mounted_vfs = nullptr;
    }
    if (mounted_device != nullptr)
    {
        msc_host_uninstall_device(mounted_device);
        mounted_device = nullptr;
    }
}

void mount(std::uint8_t address)
{
    unmount();
    if (msc_host_install_device(address, &mounted_device) != ESP_OK)
    {
        ESP_LOGW(TAG, "USB stick at address %u could not be installed", static_cast<unsigned>(address));
        mounted_device = nullptr;
        return;
    }
    const esp_vfs_fat_mount_config_t mount_config = {
        .format_if_mount_failed = false,
        .max_files = 2,
        .allocation_unit_size = 0,
        .disk_status_check_enable = false,
        .use_one_fat = false,
    };
    if (msc_host_vfs_register(mounted_device, MOUNT_POINT, &mount_config, &mounted_vfs) != ESP_OK)
    {
        ESP_LOGW(TAG, "USB stick has no FAT file system that can be mounted");
        unmount();
        return;
    }
    next_image_number = 0;
    media_ready.store(true);
    ESP_LOGI(TAG, "USB stick mounted at %s", MOUNT_POINT);
}

std::uint32_t scan_next_image_number()
{
    std::uint32_t highest = 0;
    DIR *directory = opendir(MOUNT_POINT);
    if (directory == nullptr)
    {
        return 1;
    }
    while (const dirent *entry = readdir(directory))
    {
        unsigned number = 0;
        char extension[4] = {};
        // FAT short names come back upper case; accept both
        if ((std::sscanf(entry->d_name, "IMG%5u.%3s", &number, extension) == 2) ||
            (std::sscanf(entry->d_name, "img%5u.%3s", &number, extension) == 2))
        {
            highest = std::max<std::uint32_t>(highest, number);
        }
    }
    closedir(directory);
    return highest + 1;
}

void put_u16(std::uint8_t *target, std::uint16_t value)
{
    target[0] = static_cast<std::uint8_t>(value);
    target[1] = static_cast<std::uint8_t>(value >> 8);
}

void put_u32(std::uint8_t *target, std::uint32_t value)
{
    put_u16(target, static_cast<std::uint16_t>(value));
    put_u16(target + 2, static_cast<std::uint16_t>(value >> 16));
}

// Writes the RGB565 frame as an uncompressed 24-bit BMP (bottom-up rows).
bool write_bmp(const char *path, const std::uint16_t *frame)
{
    constexpr int WIDTH = board::LCD_WIDTH;
    constexpr int HEIGHT = board::LCD_HEIGHT;
    constexpr std::uint32_t ROW_BYTES = ((WIDTH * 3U) + 3U) & ~3U;
    constexpr std::uint32_t HEADER_BYTES = 14U + 40U;
    constexpr std::uint32_t IMAGE_BYTES = ROW_BYTES * HEIGHT;

    FILE *file = std::fopen(path, "wb");
    if (file == nullptr)
    {
        return false;
    }
    static char file_buffer[16 * 1024];
    std::setvbuf(file, file_buffer, _IOFBF, sizeof(file_buffer));

    std::uint8_t header[HEADER_BYTES] = {};
    header[0] = 'B';
    header[1] = 'M';
    put_u32(header + 2, HEADER_BYTES + IMAGE_BYTES);
    put_u32(header + 10, HEADER_BYTES);
    put_u32(header + 14, 40U);
    put_u32(header + 18, static_cast<std::uint32_t>(WIDTH));
    put_u32(header + 22, static_cast<std::uint32_t>(HEIGHT));
    put_u16(header + 26, 1U);
    put_u16(header + 28, 24U);
    put_u32(header + 34, IMAGE_BYTES);
    put_u32(header + 38, 3780U); // 96 dpi
    put_u32(header + 42, 3780U);
    bool ok = std::fwrite(header, 1, sizeof(header), file) == sizeof(header);

    std::unique_ptr<std::uint8_t[]> row(new (std::nothrow) std::uint8_t[ROW_BYTES]());
    ok = ok && (row != nullptr);
    for (int y = HEIGHT - 1; ok && (y >= 0); --y)
    {
        const std::uint16_t *source = frame + (static_cast<std::size_t>(y) * WIDTH);
        for (int x = 0; x < WIDTH; ++x)
        {
            const std::uint16_t pixel = source[x];
            const std::uint8_t red = static_cast<std::uint8_t>((pixel >> 11) & 0x1FU);
            const std::uint8_t green = static_cast<std::uint8_t>((pixel >> 5) & 0x3FU);
            const std::uint8_t blue = static_cast<std::uint8_t>(pixel & 0x1FU);
            row[(x * 3) + 0] = static_cast<std::uint8_t>((blue << 3) | (blue >> 2));
            row[(x * 3) + 1] = static_cast<std::uint8_t>((green << 2) | (green >> 4));
            row[(x * 3) + 2] = static_cast<std::uint8_t>((red << 3) | (red >> 2));
        }
        ok = std::fwrite(row.get(), 1, ROW_BYTES, file) == ROW_BYTES;
    }
    ok = (std::fclose(file) == 0) && ok;
    return ok;
}

void capture(const Done &done)
{
    std::uint8_t error = ErrorBit::NoError;
    std::uint16_t image_number = 0;
    const std::size_t frame_bytes = static_cast<std::size_t>(board::LCD_WIDTH) * board::LCD_HEIGHT * sizeof(std::uint16_t);
    auto *frame = static_cast<std::uint16_t *>(heap_caps_malloc(frame_bytes, MALLOC_CAP_SPIRAM));

    ESP_LOGI(TAG, "Screenshot started");
    if (!media_ready.load())
    {
        error = ErrorBit::MediaUnavailable;
    }
    else if ((frame == nullptr) || !lcd_panel::copy_frame(frame))
    {
        error = ErrorBit::OtherError;
    }
    else
    {
        if (next_image_number == 0)
        {
            next_image_number = scan_next_image_number();
        }
        if (next_image_number > 0xFFFFU)
        {
            // The image number is 16 bits and the name has 5 digits
            error = ErrorBit::MediaUnavailable;
        }
        else
        {
            image_number = static_cast<std::uint16_t>(next_image_number);
            char path[32];
            std::snprintf(path, sizeof(path), "%s/IMG%05u.BMP", MOUNT_POINT, static_cast<unsigned>(image_number));
            const std::int64_t started = esp_timer_get_time();
            if (write_bmp(path, frame))
            {
                ++next_image_number;
                ESP_LOGI(TAG, "Screenshot %s written in %lld ms", path,
                         static_cast<long long>((esp_timer_get_time() - started) / 1000));
            }
            else
            {
                ESP_LOGW(TAG, "Writing %s failed", path);
                error = ErrorBit::MediaUnavailable;
                image_number = 0;
            }
        }
    }
    heap_caps_free(frame);
    if (done)
    {
        done(error, image_number);
    }
}

// Screenshot button (BOOT key of the board by default): a press captures the
// screen as it is, without touching it, so it works during a running test.
constexpr int BUTTON_GPIO = CONFIG_ISOVT_SCREEN_CAPTURE_BUTTON_GPIO;
constexpr TickType_t BUTTON_POLL_TICKS = pdMS_TO_TICKS(40);

void configure_button()
{
    if (BUTTON_GPIO < 0)
    {
        return;
    }
    gpio_config_t config = {};
    config.pin_bit_mask = 1ULL << BUTTON_GPIO;
    config.mode = GPIO_MODE_INPUT;
    config.pull_up_en = GPIO_PULLUP_ENABLE;
    config.pull_down_en = GPIO_PULLDOWN_DISABLE;
    config.intr_type = GPIO_INTR_DISABLE;
    if (gpio_config(&config) != ESP_OK)
    {
        ESP_LOGW(TAG, "Screenshot button GPIO%d not available", BUTTON_GPIO);
    }
}

// True once per press (active low, two equal samples 40 ms apart)
bool button_pressed()
{
    static int last_level = 1;
    static bool latched = false;
    if (BUTTON_GPIO < 0)
    {
        return false;
    }
    const int level = gpio_get_level(static_cast<gpio_num_t>(BUTTON_GPIO));
    const bool stable_low = (level == 0) && (last_level == 0);
    last_level = level;
    if (level != 0)
    {
        latched = false;
        return false;
    }
    if (stable_low && !latched)
    {
        latched = true;
        return true;
    }
    return false;
}

void capture_task(void *)
{
    configure_button();
    while (true)
    {
        Event event{};
        if (xQueueReceive(events, &event, (BUTTON_GPIO >= 0) ? BUTTON_POLL_TICKS : portMAX_DELAY) != pdTRUE)
        {
            if (button_pressed())
            {
                if (!media_ready.load())
                {
                    ESP_LOGW(TAG, "Screenshot button: no USB stick");
                }
                else if (!request(0, nullptr))
                {
                    ESP_LOGW(TAG, "Screenshot button: a screenshot is still being written");
                }
            }
            continue;
        }
        switch (event.kind)
        {
            case EventKind::Connected:
                mount(event.address);
                break;
            case EventKind::Disconnected:
                if (event.device == mounted_device)
                {
                    ESP_LOGI(TAG, "USB stick removed");
                    unmount();
                }
                break;
            case EventKind::Capture:
            {
                std::uint32_t delay_ms = 0;
                Done done;
                {
                    std::lock_guard<std::mutex> lock(request_mutex);
                    delay_ms = requested_delay_ms;
                    done = std::move(requested_done);
                }
                if (delay_ms > 0)
                {
                    vTaskDelay(pdMS_TO_TICKS(delay_ms));
                }
                capture(done);
                capture_pending.store(false);
                break;
            }
        }
    }
}
}

esp_err_t start()
{
    if (events != nullptr)
    {
        return ESP_OK;
    }
    events = xQueueCreate(8, sizeof(Event));
    if (events == nullptr)
    {
        return ESP_ERR_NO_MEM;
    }
    usb_host_config_t host_config{};
    host_config.skip_phy_setup = false;
    host_config.intr_flags = ESP_INTR_FLAG_LOWMED;
    esp_err_t result = usb_host_install(&host_config);
    if (result != ESP_OK)
    {
        ESP_LOGE(TAG, "USB host install failed: %s", esp_err_to_name(result));
        return result;
    }
    if (xTaskCreatePinnedToCore(usb_library_task, "usb_lib", 4096, nullptr, 5, nullptr, 0) != pdPASS)
    {
        return ESP_ERR_NO_MEM;
    }
    const msc_host_driver_config_t msc_config = {
        .create_backround_task = true,
        .task_priority = 5,
        .stack_size = 4096,
        .core_id = 0,
        .callback = msc_event_callback,
        .callback_arg = nullptr,
    };
    result = msc_host_install(&msc_config);
    if (result != ESP_OK)
    {
        ESP_LOGE(TAG, "USB mass storage driver install failed: %s", esp_err_to_name(result));
        return result;
    }
    if (xTaskCreatePinnedToCore(capture_task, "screen_capture", 6144, nullptr, 3, nullptr, 0) != pdPASS)
    {
        return ESP_ERR_NO_MEM;
    }
    ESP_LOGI(TAG, "Screen capture ready: plug a FAT USB stick into the High-Speed USB port");
    return ESP_OK;
}

bool is_supported()
{
    return events != nullptr;
}

bool is_media_ready()
{
    return media_ready.load();
}

bool request(std::uint32_t delay_ms, Done done)
{
    if (events == nullptr)
    {
        return false;
    }
    const std::int64_t now = esp_timer_get_time();
    if (capture_pending.exchange(true))
    {
        if ((now - capture_requested_us.load()) < CAPTURE_TIMEOUT_US)
        {
            return false;
        }
        ESP_LOGW(TAG, "Previous screenshot did not finish within %lld s; accepting a new one",
                 static_cast<long long>(CAPTURE_TIMEOUT_US / 1000000));
    }
    capture_requested_us.store(now);
    {
        std::lock_guard<std::mutex> lock(request_mutex);
        requested_delay_ms = delay_ms;
        requested_done = std::move(done);
    }
    const Event event{ EventKind::Capture, 0, nullptr };
    if (xQueueSend(events, &event, 0) != pdTRUE)
    {
        capture_pending.store(false);
        return false;
    }
    return true;
}
}

#else

namespace screen_capture
{
esp_err_t start()
{
    return ESP_ERR_NOT_SUPPORTED;
}

bool is_supported()
{
    return false;
}

bool is_media_ready()
{
    return false;
}

bool request(std::uint32_t, Done)
{
    return false;
}
}

#endif
