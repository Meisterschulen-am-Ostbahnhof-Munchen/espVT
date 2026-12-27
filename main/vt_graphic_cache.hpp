#pragma once

// Decoded images of Graphic Data objects (ISO 11783-6 B.27, PNG). An image is
// decoded into PSRAM the first time it is drawn and kept as long as its object
// exists. A Graphic Data object cannot change, only be replaced by a new one.

#if ISOVT_ENABLE_AGISOSTACK
#include "isobus/isobus/isobus_virtual_terminal_objects.hpp"
#include "isobus/isobus/isobus_virtual_terminal_server_managed_working_set.hpp"

#include <cstdint>
#include <memory>

namespace vt_graphic_cache
{
struct Image
{
    const std::uint32_t *pixels = nullptr; ///< R, G, B, A bytes, row by row; nullptr if the image can't be shown
    int width = 0;
    int height = 0;
};

// Render task: the image, decoded if needed. Valid until the next purge().
Image image_of(const std::shared_ptr<isobus::GraphicDataObject> &object);
// Render task: frees the images of objects that no longer exist.
void purge();
// Any thread: false if the images of the pool don't fit in the free memory.
bool fits_in_memory(const std::shared_ptr<isobus::VirtualTerminalServerManagedWorkingSet> &working_set);
}
#endif
