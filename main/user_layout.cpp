#include "user_layout.hpp"

#include "esp_log.h"
#include "nvs.h"

#include <atomic>
#include <mutex>
#include <vector>

#if ISOVT_ENABLE_AGISOSTACK
#include "isobus/isobus/isobus_virtual_terminal_objects.hpp"
#include "isobus/isobus/isobus_virtual_terminal_server_managed_working_set.hpp"
#endif

namespace
{
constexpr char TAG[] = "user_layout";
constexpr char NAMESPACE[] = "vt_ulayout";
constexpr char MAPPING_KEY[] = "mapping";

std::atomic_bool open_flag{ false };
std::atomic<std::uint32_t> open_count{ 0 };
// Leaf lock: nothing else is locked or called while it is held.
std::mutex mapping_mutex;
// Held for a whole save (snapshot and NVS write), so an older snapshot can
// never be written after a newer one. Taken before mapping_mutex.
std::mutex save_mutex;
constexpr int LOAD_ATTEMPTS = 3;
user_layout::Mapping mapping;
bool mapping_changed = false;
}

namespace user_layout
{
bool is_open()
{
    return open_flag.load(std::memory_order_relaxed);
}

void set_open(bool open)
{
    if (open)
    {
        open_count.fetch_add(1);
    }
    open_flag.store(open);
}

std::uint32_t open_generation()
{
    return open_count.load();
}

Mapping snapshot()
{
    std::lock_guard<std::mutex> lock(mapping_mutex);
    return mapping;
}

bool place(const Entry &entry)
{
    std::lock_guard<std::mutex> lock(mapping_mutex);
    const bool placed = mapping.place(entry);
    mapping_changed = mapping_changed || placed;
    return placed;
}

bool clear_cell(Kind kind, int cell)
{
    std::lock_guard<std::mutex> lock(mapping_mutex);
    const bool cleared = mapping.clear_cell(kind, cell);
    mapping_changed = mapping_changed || cleared;
    return cleared;
}

ResizeResult resize(Kind kind, std::uint64_t name, std::uint16_t object_id, int width, int height)
{
    std::lock_guard<std::mutex> lock(mapping_mutex);
    const auto result = mapping.resize(kind, name, object_id, width, height);
    mapping_changed = mapping_changed || (result != ResizeResult::Unchanged);
    return result;
}

void load()
{
    std::vector<std::uint8_t> data;
    nvs_handle_t handle = 0;
    if (nvs_open(NAMESPACE, NVS_READONLY, &handle) == ESP_OK)
    {
        std::size_t size = 0;
        if ((nvs_get_blob(handle, MAPPING_KEY, nullptr, &size) == ESP_OK) && (size > 0))
        {
            esp_err_t result = ESP_FAIL;
            for (int attempt = 0; (attempt < LOAD_ATTEMPTS) && (result != ESP_OK); ++attempt)
            {
                data.resize(size);
                std::size_t read_size = size;
                result = nvs_get_blob(handle, MAPPING_KEY, data.data(), &read_size);
                data.resize((result == ESP_OK) ? read_size : 0);
            }
            if (result != ESP_OK)
            {
                ESP_LOGE(TAG, "Stored user layout (%u bytes) cannot be read: %s; starting empty",
                         static_cast<unsigned>(size),
                         esp_err_to_name(result));
            }
        }
        nvs_close(handle);
    }
    std::lock_guard<std::mutex> lock(mapping_mutex);
    if (!data.empty() && !mapping.deserialize(data))
    {
        ESP_LOGW(TAG, "Stored user layout has an unknown format; starting empty");
    }
    mapping_changed = false;
    ESP_LOGI(TAG, "User layout: %u mapped objects", static_cast<unsigned>(mapping.entries().size()));
}

bool save_if_changed()
{
    std::lock_guard<std::mutex> save_lock(save_mutex);
    std::vector<std::uint8_t> data;
    {
        std::lock_guard<std::mutex> lock(mapping_mutex);
        if (!mapping_changed)
        {
            return true;
        }
        data = mapping.serialize();
        mapping_changed = false;
    }
    nvs_handle_t handle = 0;
    esp_err_t result = nvs_open(NAMESPACE, NVS_READWRITE, &handle);
    if (result == ESP_OK)
    {
        result = nvs_set_blob(handle, MAPPING_KEY, data.data(), data.size());
        if (result == ESP_OK)
        {
            result = nvs_commit(handle);
        }
        nvs_close(handle);
    }
    if (result != ESP_OK)
    {
        ESP_LOGW(TAG, "Could not store the user layout: %s", esp_err_to_name(result));
        std::lock_guard<std::mutex> lock(mapping_mutex);
        mapping_changed = true;
        return false;
    }
    return true;
}

#if ISOVT_ENABLE_AGISOSTACK
bool object_size(const std::shared_ptr<isobus::VTObject> &object, Kind kind, int &width, int &height)
{
    if (!object)
    {
        return false;
    }
    if (kind == Kind::Window)
    {
        if (object->get_object_type() != isobus::VirtualTerminalObjectType::WindowMask)
        {
            return false;
        }
        // The parser keeps a Window Mask's width and height in Window Cells (B.19).
        width = object->get_width();
        height = object->get_height();
        return true;
    }
    if (object->get_object_type() != isobus::VirtualTerminalObjectType::KeyGroup)
    {
        return false;
    }
    // A NULL Object Pointer keeps its Key position (B.20), so every child
    // reference takes a Key Cell.
    width = object->get_number_children();
    height = 1;
    return true;
}

bool is_usable(const std::shared_ptr<isobus::VTObject> &object, Kind kind)
{
    if (!object)
    {
        return false;
    }
    if (kind == Kind::Window)
    {
        if (object->get_object_type() != isobus::VirtualTerminalObjectType::WindowMask)
        {
            return false;
        }
        const auto window = std::static_pointer_cast<isobus::WindowMask>(object);
        return (window->get_window_type() == isobus::WindowMask::WindowType::Freeform) &&
               window->get_option(isobus::WindowMask::Options::Available);
    }
    return (object->get_object_type() == isobus::VirtualTerminalObjectType::KeyGroup) &&
           std::static_pointer_cast<isobus::KeyGroup>(object)->get_option(isobus::KeyGroup::Options::Available);
}

std::shared_ptr<isobus::VTObject> displayable_object(
    const Entry &entry,
    const std::shared_ptr<isobus::VirtualTerminalServerManagedWorkingSet> &working_set)
{
    if (!working_set || !working_set->get_control_function())
    {
        return nullptr;
    }
    using State = isobus::VirtualTerminalServerManagedWorkingSet::ObjectPoolProcessingThreadState;
    const auto state = working_set->get_object_pool_processing_state();
    if ((state != State::Success) && (state != State::Joined))
    {
        return nullptr;
    }
    auto object = working_set->get_object_by_id(entry.object_id);
    int width = 0;
    int height = 0;
    if (!is_usable(object, entry.kind) || !object_size(object, entry.kind, width, height) ||
        (width != entry.width) || (height != entry.height))
    {
        return nullptr;
    }
    return object;
}
#endif
}
