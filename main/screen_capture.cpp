#include "screen_capture.hpp"

#include "sdkconfig.h"

#if CONFIG_ISOVT_SCREEN_CAPTURE

#include "board_pins.hpp"
#include "frame_rle.hpp"
#include "lcd_panel.hpp"
#include "vt_scene_renderer.hpp"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <dirent.h>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <strings.h>
#include <utility>

#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "esp_log.h"
#include "esp_vfs_fat.h"
#include "nvs.h"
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
// A screenshot is written here first and renamed to IMG#####.BMP once it is
// complete, so an aborted write never leaves a broken image under that name.
// FAT refuses to rename onto an existing file, so no image is overwritten.
constexpr const char *TEMP_PATH = "/usb/CAPTURE.TMP";

// Task notification bits for the capture task. Bits are ORed together, so
// no event is lost while the task is busy writing a screenshot.
constexpr std::uint32_t NOTIFY_USB = 1U << 0;
constexpr std::uint32_t NOTIFY_CAPTURE = 1U << 1;

TaskHandle_t capture_task_handle = nullptr;
// Screenshots for the network share wait here for their upload. The capture
// is answered as soon as its frame is queued, so a client can take the next
// screenshot while earlier ones still upload. A queued frame is run-length
// coded in PSRAM (frame_rle.hpp): flat VT screens take tens of KB instead of
// 2 MB, so a burst of screenshots fits. The AEF IVA asks for up to 12 within
// about a second; with 4 queue slots of raw frames a third of them were
// refused. Busy is answered only when the queue or its memory budget is full.
struct PendingUpload
{
    std::uint16_t *frame;     ///< Raw frame, when coding would not make it smaller
    std::uint32_t *encoded;   ///< Run-length coded frame otherwise
    std::size_t bytes;        ///< PSRAM held by this entry
    std::uint16_t image_number;
};
constexpr UBaseType_t UPLOAD_QUEUE_LENGTH = 48;
// PSRAM the waiting frames may hold together: six raw frames, or dozens of
// coded ones
constexpr std::size_t UPLOAD_QUEUE_BYTES = 12U * 1024U * 1024U;
std::atomic<std::size_t> queued_bytes{ 0 };
// Above the render task (3) and the AgIsoStack++ threads (5): while the IVA
// sends commands and the VT redraws, an upload at priority 3 took 3.3 s
// instead of 0.7 s and the queue filled. The task mostly waits for TCP, so it
// takes little CPU from them.
constexpr UBaseType_t UPLOAD_TASK_PRIORITY = 6;
QueueHandle_t upload_queue = nullptr;
TaskHandle_t upload_task_handle = nullptr;
std::atomic<bool> ready{ false };
std::atomic<bool> media_ready{ false };
// USB events waiting for the capture task. Only the latest of each matters:
// at most one stick is installed, and DISCONNECTED only comes for it.
std::atomic<std::uint8_t> pending_connect_address{ 0 };
std::atomic<msc_host_device_handle_t> pending_disconnect{ nullptr };
// One capture at a time. A capture stuck in a USB transfer keeps this set:
// the capture task cannot run another one before it returns anyway.
std::atomic<bool> capture_pending{ false };
std::mutex request_mutex;
std::uint32_t requested_delay_ms = 0;
Done requested_done;

msc_host_device_handle_t mounted_device = nullptr;
msc_host_vfs_handle_t mounted_vfs = nullptr;
// Next image number; 0 = not scanned yet. Numbers continue after the highest
// IMG#####.BMP found on the stick.
std::uint32_t next_image_number = 0;

constexpr const char *SETTINGS_NAMESPACE = "capture";
std::mutex settings_mutex;
Settings settings;

constexpr int BMP_WIDTH = board::LCD_WIDTH;
constexpr int BMP_HEIGHT = board::LCD_HEIGHT;
constexpr std::uint32_t BMP_ROW_BYTES = ((BMP_WIDTH * 3U) + 3U) & ~3U;
constexpr std::uint32_t BMP_HEADER_BYTES = 14U + 40U;
constexpr std::uint32_t BMP_IMAGE_BYTES = BMP_ROW_BYTES * BMP_HEIGHT;
constexpr std::uint32_t BMP_FILE_BYTES = BMP_HEADER_BYTES + BMP_IMAGE_BYTES;

std::string read_string(nvs_handle_t handle, const char *key)
{
    std::size_t length = 0;
    if ((nvs_get_str(handle, key, nullptr, &length) != ESP_OK) || (length == 0))
    {
        return {};
    }
    std::string value(length, '\0');
    if (nvs_get_str(handle, key, value.data(), &length) != ESP_OK)
    {
        return {};
    }
    value.resize(length - 1); // without the terminating NUL
    return value;
}

Settings load_settings()
{
    Settings loaded;
    nvs_handle_t handle = 0;
    if (nvs_open(SETTINGS_NAMESPACE, NVS_READONLY, &handle) != ESP_OK)
    {
        return loaded;
    }
    std::uint8_t target = 0;
    if ((nvs_get_u8(handle, "target", &target) == ESP_OK) && (target == static_cast<std::uint8_t>(Target::NetworkShare)))
    {
        loaded.target = Target::NetworkShare;
    }
    loaded.network.wifi_ssid = read_string(handle, "ssid");
    loaded.network.wifi_password = read_string(handle, "wifi_pw");
    loaded.network.url = read_string(handle, "url");
    loaded.network.user = read_string(handle, "user");
    loaded.network.password = read_string(handle, "password");
    nvs_close(handle);
    return loaded;
}

bool network_selected()
{
    std::lock_guard<std::mutex> lock(settings_mutex);
    return settings.target == Target::NetworkShare;
}

void apply_network_settings(const Settings &applied)
{
    network_share::configure(applied.network, applied.target == Target::NetworkShare);
}

// Image numbers on the share count on in NVS, as its folder is not listed.
std::uint32_t next_network_image_number()
{
    std::uint16_t number = 1;
    nvs_handle_t handle = 0;
    if (nvs_open(SETTINGS_NAMESPACE, NVS_READONLY, &handle) == ESP_OK)
    {
        nvs_get_u16(handle, "next_image", &number);
        nvs_close(handle);
    }
    return (number == 0) ? 0x10000U : number; // 0: numbers used up
}

void store_next_network_image_number(std::uint32_t number)
{
    nvs_handle_t handle = 0;
    if (nvs_open(SETTINGS_NAMESPACE, NVS_READWRITE, &handle) == ESP_OK)
    {
        nvs_set_u16(handle, "next_image", static_cast<std::uint16_t>(number)); // 0x10000 wraps to 0: used up
        nvs_commit(handle);
        nvs_close(handle);
    }
}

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
    if (event->event == msc_host_event_t::MSC_DEVICE_CONNECTED)
    {
        pending_connect_address.store(event->device.address);
    }
    else if (event->event == msc_host_event_t::MSC_DEVICE_DISCONNECTED)
    {
        pending_disconnect.store(event->device.handle);
    }
    else
    {
        return;
    }
    if (capture_task_handle != nullptr)
    {
        xTaskNotify(capture_task_handle, NOTIFY_USB, eSetBits);
    }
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

void handle_usb_events()
{
    const msc_host_device_handle_t removed = pending_disconnect.exchange(nullptr);
    if ((removed != nullptr) && (removed == mounted_device))
    {
        ESP_LOGI(TAG, "USB stick removed");
        unmount();
    }
    const std::uint8_t address = pending_connect_address.exchange(0);
    if (address != 0)
    {
        mount(address);
    }
}

// Image number of a screenshot file name IMG#####.BMP, or 0 if the name is
// not one. FAT compares names without case, so the name may use any case.
// Numbers above 0xFFFF are ignored: a screenshot never gets such a name.
std::uint32_t parse_image_number(const char *name)
{
    if ((std::strlen(name) != 12U) || (strncasecmp(name, "IMG", 3) != 0) || (strcasecmp(name + 8, ".BMP") != 0))
    {
        return 0;
    }
    std::uint32_t number = 0;
    for (int index = 3; index < 8; ++index)
    {
        if ((name[index] < '0') || (name[index] > '9'))
        {
            return 0;
        }
        number = (number * 10U) + static_cast<std::uint32_t>(name[index] - '0');
    }
    return (number <= 0xFFFFU) ? number : 0;
}

// Next free image number, or 0 if the directory cannot be read.
std::uint32_t scan_next_image_number()
{
    std::uint32_t highest = 0;
    DIR *directory = opendir(MOUNT_POINT);
    if (directory == nullptr)
    {
        return 0;
    }
    while (const dirent *entry = readdir(directory))
    {
        highest = std::max<std::uint32_t>(highest, parse_image_number(entry->d_name));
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

// Gives row y of the frame, decoding into scratch (BMP_WIDTH pixels) if needed
using RowSource = std::function<const std::uint16_t *(int y, std::uint16_t *scratch)>;

// Writes the RGB565 frame as an uncompressed 24-bit BMP (bottom-up rows) of
// BMP_FILE_BYTES bytes into sink.
bool write_bmp(const RowSource &rows, const network_share::Sink &sink)
{
    std::uint8_t header[BMP_HEADER_BYTES] = {};
    header[0] = 'B';
    header[1] = 'M';
    put_u32(header + 2, BMP_FILE_BYTES);
    put_u32(header + 10, BMP_HEADER_BYTES);
    put_u32(header + 14, 40U);
    put_u32(header + 18, static_cast<std::uint32_t>(BMP_WIDTH));
    put_u32(header + 22, static_cast<std::uint32_t>(BMP_HEIGHT));
    put_u16(header + 26, 1U);
    put_u16(header + 28, 24U);
    put_u32(header + 34, BMP_IMAGE_BYTES);
    put_u32(header + 38, 3780U); // 96 dpi
    put_u32(header + 42, 3780U);
    bool ok = sink(header, sizeof(header));

    // Several rows per sink call: one network write per 61 KB instead of per
    // 3.8 KB row keeps the per-call cost of the HTTP client and lwIP small
    constexpr int ROWS_PER_CHUNK = 16;
    std::unique_ptr<std::uint8_t[]> chunk(new (std::nothrow) std::uint8_t[BMP_ROW_BYTES * ROWS_PER_CHUNK]());
    std::unique_ptr<std::uint16_t[]> scratch(new (std::nothrow) std::uint16_t[BMP_WIDTH]);
    ok = ok && (chunk != nullptr) && (scratch != nullptr);
    int rows_in_chunk = 0;
    for (int y = BMP_HEIGHT - 1; ok && (y >= 0); --y)
    {
        const std::uint16_t *source = rows(y, scratch.get());
        std::uint8_t *row = chunk.get() + (static_cast<std::size_t>(rows_in_chunk) * BMP_ROW_BYTES);
        for (int x = 0; x < BMP_WIDTH; ++x)
        {
            const std::uint16_t pixel = source[x];
            const std::uint8_t red = static_cast<std::uint8_t>((pixel >> 11) & 0x1FU);
            const std::uint8_t green = static_cast<std::uint8_t>((pixel >> 5) & 0x3FU);
            const std::uint8_t blue = static_cast<std::uint8_t>(pixel & 0x1FU);
            row[(x * 3) + 0] = static_cast<std::uint8_t>((blue << 3) | (blue >> 2));
            row[(x * 3) + 1] = static_cast<std::uint8_t>((green << 2) | (green >> 4));
            row[(x * 3) + 2] = static_cast<std::uint8_t>((red << 3) | (red >> 2));
        }
        if ((++rows_in_chunk == ROWS_PER_CHUNK) || (y == 0))
        {
            ok = sink(chunk.get(), static_cast<std::size_t>(rows_in_chunk) * BMP_ROW_BYTES);
            rows_in_chunk = 0;
        }
    }
    return ok;
}

RowSource raw_rows(const std::uint16_t *frame)
{
    return [frame](int y, std::uint16_t *) { return frame + (static_cast<std::size_t>(y) * BMP_WIDTH); };
}

bool write_bmp_file(const char *path, const std::uint16_t *frame)
{
    FILE *file = std::fopen(path, "wb");
    if (file == nullptr)
    {
        return false;
    }
    static char file_buffer[16 * 1024];
    std::setvbuf(file, file_buffer, _IOFBF, sizeof(file_buffer));
    bool ok = write_bmp(raw_rows(frame), [file](const void *data, std::size_t size) {
        return std::fwrite(data, 1, size, file) == size;
    });
    ok = (std::fclose(file) == 0) && ok;
    return ok;
}

// Uploads the screenshot with the given image number to the network share.
bool upload_to_share(const PendingUpload &pending)
{
    const std::uint16_t number = pending.image_number;
    RowSource rows = raw_rows(pending.frame);
    if (pending.encoded != nullptr)
    {
        const std::uint32_t *encoded = pending.encoded;
        rows = [encoded](int y, std::uint16_t *scratch) {
            frame_rle::decode_row(encoded, BMP_WIDTH, BMP_HEIGHT, y, scratch);
            return static_cast<const std::uint16_t *>(scratch);
        };
    }
    char name[16];
    std::snprintf(name, sizeof(name), "IMG%05u.BMP", static_cast<unsigned>(number));
    const std::int64_t started = esp_timer_get_time();
    if (!network_share::upload(name, BMP_FILE_BYTES, [&rows](const network_share::Sink &sink) {
            return write_bmp(rows, sink);
        }))
    {
        ESP_LOGE(TAG, "Screenshot %s was answered as taken, but its upload failed", name);
        return false;
    }
    ESP_LOGI(TAG, "Screenshot %s uploaded in %lld ms", name,
             static_cast<long long>((esp_timer_get_time() - started) / 1000));
    return true;
}

// A Screen Capture right after a command must show that command's effect:
// the capture waits until no change waits for a render and no frame is being
// drawn. A slow frame (Picture Graphics, up to about 250 ms) otherwise left
// the previous image on the LCD (AEF 38452: the changed fill pattern missing
// from the captures). Bounded, so a constantly busy display still gets
// captured.
void wait_for_settled_display()
{
    constexpr std::int64_t MAX_WAIT_US = 800000;
    const std::int64_t started = esp_timer_get_time();
    while (!vt_scene_renderer::display_settled())
    {
        if ((esp_timer_get_time() - started) >= MAX_WAIT_US)
        {
            ESP_LOGW(TAG, "Screenshot taken while the display is still changing");
            return;
        }
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    const std::int64_t waited_ms = (esp_timer_get_time() - started) / 1000;
    if (waited_ms > 0)
    {
        ESP_LOGI(TAG, "Screenshot waited %lld ms for the display", static_cast<long long>(waited_ms));
    }
}

void capture(const Done &done)
{
    std::uint8_t error = ErrorBit::NoError;
    std::uint16_t image_number = 0;
    const std::size_t frame_bytes = static_cast<std::size_t>(board::LCD_WIDTH) * board::LCD_HEIGHT * sizeof(std::uint16_t);
    auto *frame = static_cast<std::uint16_t *>(heap_caps_malloc(frame_bytes, MALLOC_CAP_SPIRAM));

    const bool to_share = network_selected();
    ESP_LOGI(TAG, "Screenshot started (%s)", to_share ? "network share" : "USB stick");
    // Right after power-up the Wi-Fi may still wait for its address: the
    // AEF IVA's first capture came 0.1 s before DHCP finished and was
    // answered "media unavailable", failing its setup test
    if (to_share && !is_media_ready() && is_media_coming())
    {
        constexpr std::int64_t MAX_LINK_WAIT_US = 5000000;
        const std::int64_t link_wait_started = esp_timer_get_time();
        while (!is_media_ready() && is_media_coming() &&
               ((esp_timer_get_time() - link_wait_started) < MAX_LINK_WAIT_US))
        {
            vTaskDelay(pdMS_TO_TICKS(50));
        }
        ESP_LOGI(TAG, "Screenshot waited %lld ms for the network share (%s)",
                 static_cast<long long>((esp_timer_get_time() - link_wait_started) / 1000),
                 is_media_ready() ? "connected" : "still not connected");
    }
    wait_for_settled_display();
    if (!is_media_ready())
    {
        ESP_LOGW(TAG, "Screenshot failed: %s", to_share ? "network share not reachable" : "no USB stick mounted");
        error = ErrorBit::MediaUnavailable;
    }
    else if (to_share && ((upload_queue == nullptr) || (uxQueueSpacesAvailable(upload_queue) == 0)))
    {
        ESP_LOGW(TAG, "Screenshot refused: %u uploads are still waiting", static_cast<unsigned>(UPLOAD_QUEUE_LENGTH));
        error = ErrorBit::Busy;
    }
    else if (frame == nullptr)
    {
        ESP_LOGW(TAG, "Screenshot failed: no %u bytes in PSRAM (largest free block %u)",
                 static_cast<unsigned>(frame_bytes),
                 static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM)));
        // With uploads waiting their frames hold the memory: busy, try again
        error = (to_share && (uxQueueMessagesWaiting(upload_queue) > 0)) ? ErrorBit::Busy : ErrorBit::OtherError;
    }
    else if (!lcd_panel::copy_frame(frame))
    {
        ESP_LOGW(TAG, "Screenshot failed: the frame could not be copied");
        error = ErrorBit::OtherError;
    }
    else if (to_share)
    {
        // The upload of 3 MB takes seconds, longer than a VT client waits for
        // the Screen Capture response. The image is safe once it is copied,
        // so the response goes out now with the reserved image number and the
        // upload follows. A failed upload is logged; its number stays unused.
        const std::uint32_t number = next_network_image_number();
        if (number > 0xFFFFU)
        {
            ESP_LOGW(TAG, "Screenshot failed: image numbers used up");
            error = ErrorBit::MediaUnavailable;
        }
        else
        {
            PendingUpload pending{ frame, nullptr, frame_bytes, 0 };
            const std::size_t runs = frame_rle::count_runs(frame, BMP_WIDTH, BMP_HEIGHT);
            const std::size_t coded_bytes = frame_rle::encoded_bytes(runs, BMP_HEIGHT);
            if (coded_bytes < frame_bytes)
            {
                auto *encoded = static_cast<std::uint32_t *>(heap_caps_malloc(coded_bytes, MALLOC_CAP_SPIRAM));
                if (encoded != nullptr)
                {
                    frame_rle::encode(frame, BMP_WIDTH, BMP_HEIGHT, encoded);
                    heap_caps_free(frame);
                    frame = nullptr;
                    pending = PendingUpload{ nullptr, encoded, coded_bytes, 0 };
                }
            }
            if ((queued_bytes.load() + pending.bytes) > UPLOAD_QUEUE_BYTES)
            {
                ESP_LOGW(TAG, "Screenshot refused: %u uploads hold %u KB, %u KB more do not fit",
                         static_cast<unsigned>(uxQueueMessagesWaiting(upload_queue)),
                         static_cast<unsigned>(queued_bytes.load() / 1024U),
                         static_cast<unsigned>(pending.bytes / 1024U));
                heap_caps_free(pending.frame);
                heap_caps_free(pending.encoded);
                if (done)
                {
                    done(ErrorBit::Busy, 0);
                }
                return;
            }
            store_next_network_image_number(number + 1U);
            image_number = static_cast<std::uint16_t>(number);
            pending.image_number = image_number;
            queued_bytes.fetch_add(pending.bytes);
            // Only this task adds to the queue and space was checked above
            xQueueSend(upload_queue, &pending, 0);
            ESP_LOGI(TAG, "Screenshot IMG%05u.BMP queued for upload (%u waiting, %u KB, %u KB queued)",
                     static_cast<unsigned>(image_number),
                     static_cast<unsigned>(uxQueueMessagesWaiting(upload_queue)),
                     static_cast<unsigned>(pending.bytes / 1024U),
                     static_cast<unsigned>(queued_bytes.load() / 1024U));
            if (done)
            {
                done(ErrorBit::NoError, image_number);
            }
            return;
        }
    }
    else
    {
        if (next_image_number == 0)
        {
            next_image_number = scan_next_image_number();
        }
        if (next_image_number == 0)
        {
            ESP_LOGW(TAG, "USB stick directory cannot be read");
            error = ErrorBit::MediaUnavailable;
        }
        else if (next_image_number > 0xFFFFU)
        {
            ESP_LOGW(TAG, "Screenshot failed: image numbers used up");
            // The image number is 16 bits and the name has 5 digits
            error = ErrorBit::MediaUnavailable;
        }
        else
        {
            image_number = static_cast<std::uint16_t>(next_image_number);
            char path[32];
            std::snprintf(path, sizeof(path), "%s/IMG%05u.BMP", MOUNT_POINT, static_cast<unsigned>(image_number));
            const std::int64_t started = esp_timer_get_time();
            std::remove(TEMP_PATH); // left over from an aborted capture
            if (write_bmp_file(TEMP_PATH, frame) && (std::rename(TEMP_PATH, path) == 0))
            {
                ++next_image_number;
                ESP_LOGI(TAG, "Screenshot %s written in %lld ms", path,
                         static_cast<long long>((esp_timer_get_time() - started) / 1000));
            }
            else
            {
                ESP_LOGW(TAG, "Writing %s failed", path);
                std::remove(TEMP_PATH);
                error = ErrorBit::MediaUnavailable;
                image_number = 0;
                next_image_number = 0; // scan again next time
            }
        }
    }
    heap_caps_free(frame);
    if (done)
    {
        done(error, image_number);
    }
}

void upload_task(void *)
{
    while (true)
    {
        PendingUpload pending{};
        if (xQueueReceive(upload_queue, &pending, portMAX_DELAY) != pdTRUE)
        {
            continue;
        }
        upload_to_share(pending);
        heap_caps_free(pending.frame);
        heap_caps_free(pending.encoded);
        queued_bytes.fetch_sub(pending.bytes);
    }
}

void capture_task(void *)
{
    while (true)
    {
        std::uint32_t bits = 0;
        if (xTaskNotifyWait(0, UINT32_MAX, &bits, portMAX_DELAY) != pdTRUE)
        {
            continue;
        }
        if ((bits & NOTIFY_USB) != 0U)
        {
            handle_usb_events();
        }
        if ((bits & NOTIFY_CAPTURE) != 0U)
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
                handle_usb_events(); // the stick may have gone meanwhile
            }
            capture(done);
            capture_pending.store(false);
        }
    }
}
}

esp_err_t start()
{
    // Each step is done once; a failed start can be called again and goes on
    // from the step that failed.
    static bool host_installed = false;
    static bool library_task_started = false;
    static bool msc_installed = false;
    if (ready.load())
    {
        return ESP_OK;
    }
    static bool settings_loaded = false;
    if (!settings_loaded)
    {
        const Settings loaded = load_settings();
        {
            std::lock_guard<std::mutex> lock(settings_mutex);
            settings = loaded;
        }
        apply_network_settings(loaded);
        settings_loaded = true;
    }
    if (!host_installed)
    {
        usb_host_config_t host_config{};
        host_config.skip_phy_setup = false;
        host_config.intr_flags = ESP_INTR_FLAG_LOWMED;
        const esp_err_t result = usb_host_install(&host_config);
        if (result != ESP_OK)
        {
            ESP_LOGE(TAG, "USB host install failed: %s", esp_err_to_name(result));
            return result;
        }
        host_installed = true;
    }
    if (!library_task_started)
    {
        if (xTaskCreatePinnedToCore(usb_library_task, "usb_lib", 4096, nullptr, 5, nullptr, 0) != pdPASS)
        {
            return ESP_ERR_NO_MEM;
        }
        library_task_started = true;
    }
    if (upload_queue == nullptr)
    {
        upload_queue = xQueueCreate(UPLOAD_QUEUE_LENGTH, sizeof(PendingUpload));
        if (upload_queue == nullptr)
        {
            return ESP_ERR_NO_MEM;
        }
    }
    // The upload task's stack carries the HTTP(S) upload onto the network share
    if ((upload_task_handle == nullptr) &&
        (xTaskCreatePinnedToCore(upload_task, "capture_upload", 12288, nullptr, UPLOAD_TASK_PRIORITY, &upload_task_handle, tskNO_AFFINITY) != pdPASS))
    {
        upload_task_handle = nullptr;
        return ESP_ERR_NO_MEM;
    }
    // The capture task must exist before the driver reports the first stick.
    if ((capture_task_handle == nullptr) &&
        (xTaskCreatePinnedToCore(capture_task, "screen_capture", 6144, nullptr, 3, &capture_task_handle, tskNO_AFFINITY) != pdPASS))
    {
        capture_task_handle = nullptr;
        return ESP_ERR_NO_MEM;
    }
    if (!msc_installed)
    {
        const msc_host_driver_config_t msc_config = {
            .create_backround_task = true,
            .task_priority = 5,
            .stack_size = 4096,
            .core_id = 0,
            .callback = msc_event_callback,
            .callback_arg = nullptr,
        };
        const esp_err_t result = msc_host_install(&msc_config);
        if (result != ESP_OK)
        {
            ESP_LOGE(TAG, "USB mass storage driver install failed: %s", esp_err_to_name(result));
            return result;
        }
        msc_installed = true;
    }
    ready.store(true);
    ESP_LOGI(TAG, "Screen capture ready: plug a FAT USB stick into the High-Speed USB port");
    return ESP_OK;
}

bool is_supported()
{
    return ready.load();
}

bool is_network_supported()
{
    return network_share::is_supported();
}

bool is_media_ready()
{
    if (network_selected())
    {
        Settings current = get_settings();
        return (network_share::link_state() == network_share::LinkState::Connected) && !current.network.url.empty();
    }
    return media_ready.load();
}

bool is_media_coming()
{
    if (!network_selected() || get_settings().network.url.empty())
    {
        return false;
    }
    const auto state = network_share::link_state();
    return (state == network_share::LinkState::Starting) || (state == network_share::LinkState::Connecting);
}

Settings get_settings()
{
    std::lock_guard<std::mutex> lock(settings_mutex);
    return settings;
}

bool set_settings(const Settings &changed)
{
    Settings applied = changed;
    if (!network_share::is_supported())
    {
        applied.target = Target::UsbStick;
    }
    {
        std::lock_guard<std::mutex> lock(settings_mutex);
        settings = applied;
    }
    apply_network_settings(applied);

    nvs_handle_t handle = 0;
    if (nvs_open(SETTINGS_NAMESPACE, NVS_READWRITE, &handle) != ESP_OK)
    {
        return false;
    }
    esp_err_t result = nvs_set_u8(handle, "target", static_cast<std::uint8_t>(applied.target));
    const std::pair<const char *, const std::string *> strings[] = {
        { "ssid", &applied.network.wifi_ssid },
        { "wifi_pw", &applied.network.wifi_password },
        { "url", &applied.network.url },
        { "user", &applied.network.user },
        { "password", &applied.network.password },
    };
    for (const auto &[key, value] : strings)
    {
        if (result == ESP_OK)
        {
            result = nvs_set_str(handle, key, value->c_str());
        }
    }
    if (result == ESP_OK)
    {
        result = nvs_commit(handle);
    }
    nvs_close(handle);
    return result == ESP_OK;
}

bool request(std::uint32_t delay_ms, Done done)
{
    if (!ready.load())
    {
        return false;
    }
    // Busy while the previous capture is queued or running; its request data
    // stay untouched until the capture task has taken them.
    if (capture_pending.exchange(true))
    {
        return false;
    }
    {
        std::lock_guard<std::mutex> lock(request_mutex);
        requested_delay_ms = delay_ms;
        requested_done = std::move(done);
    }
    xTaskNotify(capture_task_handle, NOTIFY_CAPTURE, eSetBits);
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

bool is_network_supported()
{
    return false;
}

bool is_media_ready()
{
    return false;
}

bool is_media_coming()
{
    return false;
}

Settings get_settings()
{
    return {};
}

bool set_settings(const Settings &)
{
    return false;
}

bool request(std::uint32_t, Done)
{
    return false;
}
}

#endif
