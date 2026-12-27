#include "vt_graphic_cache.hpp"

#if ISOVT_ENABLE_AGISOSTACK
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "lodepng.h"

#include <algorithm>
#include <cstdlib>
#include <vector>

// lodepng is built with LODEPNG_NO_COMPILE_ALLOCATORS: its buffers are as large
// as the image and belong in PSRAM.
void *lodepng_malloc(std::size_t size)
{
    return heap_caps_malloc_prefer(size, 2, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT, MALLOC_CAP_DEFAULT);
}

void *lodepng_realloc(void *pointer, std::size_t size)
{
    return heap_caps_realloc_prefer(pointer, size, 2, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT, MALLOC_CAP_DEFAULT);
}

void lodepng_free(void *pointer)
{
    heap_caps_free(pointer);
}

namespace
{
constexpr char TAG[] = "vt_graphic";
constexpr std::size_t BYTES_PER_PIXEL = 4;
// PSRAM that stays free for transfers, canvases and the screen
constexpr std::size_t MEMORY_RESERVE = 512U * 1024U;

struct Entry
{
    std::weak_ptr<isobus::GraphicDataObject> object;
    std::uint32_t *pixels = nullptr;
    int width = 0;
    int height = 0;
};

std::vector<Entry> entries; // Render task only

std::size_t largest_free_block()
{
    const std::size_t free_block = heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    return (free_block > MEMORY_RESERVE) ? free_block - MEMORY_RESERVE : 0U;
}

// Size from the PNG header, before anything is allocated for the pixels
bool read_size(const std::vector<std::uint8_t> &data, unsigned &width, unsigned &height)
{
    LodePNGState state;
    lodepng_state_init(&state);
    const unsigned error = lodepng_inspect(&width, &height, &state, data.data(), data.size());
    lodepng_state_cleanup(&state);
    return (error == 0U) && (width > 0U) && (height > 0U) && (width <= 0xFFFFU) && (height <= 0xFFFFU);
}

void decode(const isobus::GraphicDataObject &object, Entry &entry)
{
    const auto &data = object.get_raw_data();
    unsigned width = 0;
    unsigned height = 0;
    if (!read_size(data, width, height))
    {
        ESP_LOGW(TAG, "Graphic Data %u is no valid PNG", static_cast<unsigned>(object.get_id()));
        return;
    }
    // The decoder holds the unpacked file and the result at the same time
    const std::uint64_t bytes = static_cast<std::uint64_t>(width) * height * BYTES_PER_PIXEL;
    if (bytes > largest_free_block() / 2U)
    {
        ESP_LOGW(TAG, "Graphic Data %u: no memory for %u x %u pixels", static_cast<unsigned>(object.get_id()), width, height);
        return;
    }
    const std::int64_t started = esp_timer_get_time();
    unsigned char *pixels = nullptr;
    const unsigned error = lodepng_decode32(&pixels, &width, &height, data.data(), data.size());
    if (error != 0U)
    {
        lodepng_free(pixels);
        ESP_LOGW(TAG, "Graphic Data %u: PNG error %u", static_cast<unsigned>(object.get_id()), error);
        return;
    }
    entry.pixels = reinterpret_cast<std::uint32_t *>(pixels);
    entry.width = static_cast<int>(width);
    entry.height = static_cast<int>(height);
    ESP_LOGI(TAG, "Graphic Data %u: %u x %u pixels decoded in %lld ms", static_cast<unsigned>(object.get_id()),
             width, height, static_cast<long long>((esp_timer_get_time() - started) / 1000));
}
}

namespace vt_graphic_cache
{
Image image_of(const std::shared_ptr<isobus::GraphicDataObject> &object)
{
    if (object == nullptr)
    {
        return {};
    }
    auto found = std::find_if(entries.begin(), entries.end(), [&object](const Entry &entry) {
        return entry.object.lock() == object;
    });
    if (found == entries.end())
    {
        // Kept also when decoding fails, so it is tried and logged only once
        Entry entry;
        entry.object = object;
        decode(*object, entry);
        entries.push_back(entry);
        found = entries.end() - 1;
    }
    return { found->pixels, found->width, found->height };
}

void purge()
{
    entries.erase(std::remove_if(entries.begin(), entries.end(), [](const Entry &entry) {
                      if (!entry.object.expired())
                      {
                          return false;
                      }
                      lodepng_free(entry.pixels);
                      return true;
                  }),
                  entries.end());
}

bool fits_in_memory(const std::shared_ptr<isobus::VirtualTerminalServerManagedWorkingSet> &working_set)
{
    std::uint64_t total = 0;
    std::uint64_t largest = 0;
    for (const auto &item : working_set->get_object_tree())
    {
        if (item.second && (item.second->get_object_type() == isobus::VirtualTerminalObjectType::GraphicData))
        {
            unsigned width = 0;
            unsigned height = 0;
            if (read_size(std::static_pointer_cast<isobus::GraphicDataObject>(item.second)->get_raw_data(), width, height))
            {
                const std::uint64_t bytes = static_cast<std::uint64_t>(width) * height * BYTES_PER_PIXEL;
                total += bytes;
                largest = std::max(largest, bytes);
            }
        }
    }
    return (total == 0U) ||
           ((total + largest + MEMORY_RESERVE) <= heap_caps_get_free_size(MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
}
}
#endif
