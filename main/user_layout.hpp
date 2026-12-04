#pragma once

// The VT-owned User-Layout Data Mask and Soft Key Mask (ISO 11783-6 4.7):
// whether it is shown, the operator's mapping (kept in NVS) and the rules
// for which mapped objects can be drawn. The pure parts are in
// user_layout_model.hpp.

#include "user_layout_model.hpp"

#include <cstdint>
#include <memory>

#if ISOVT_ENABLE_AGISOSTACK
namespace isobus
{
class VTObject;
class VirtualTerminalServerManagedWorkingSet;
}
#endif

namespace user_layout
{
// Colours of the VT standard palette (ISO 11783-6 A.3) reported in the Get
// Window Mask Data response (D.13) and used to draw the User-Layout masks.
constexpr std::uint8_t DATA_MASK_BACKGROUND_COLOUR = 1; // white
constexpr std::uint8_t KEY_CELL_BACKGROUND_COLOUR = 7;  // silver
constexpr std::uint16_t DATA_MASK_BACKGROUND_RGB565 = 0xFFFF;
constexpr std::uint16_t KEY_CELL_BACKGROUND_RGB565 = 0xC618;

// The operator opened the User-Layout screen (it stays open under the VT menu).
bool is_open();
void set_open(bool open);
// Counts the openings, so a close and reopen between two service passes is
// still seen as an opening.
std::uint32_t open_generation();

Mapping snapshot();
bool place(const Entry &entry);
bool clear_cell(Kind kind, int cell);
ResizeResult resize(Kind kind, std::uint64_t name, std::uint16_t object_id, int width, int height);

// Loads the mapping stored in NVS (call once at start-up).
void load();
// Writes the mapping to NVS if it changed since the last load or save.
bool save_if_changed();

#if ISOVT_ENABLE_AGISOSTACK
// The size of a Window Mask (in Window Cells) or Key Group (in Key Cells) as
// the mapping stores it. False for an object of another type.
bool object_size(const std::shared_ptr<isobus::VTObject> &object, Kind kind, int &width, int &height);

// True if the object can be offered to the operator and drawn: a Window Mask
// of type 0 (free form, the only type espVT supports, 4.7.1.2) or a Key
// Group, with the Available option set (B.19, B.20).
bool is_usable(const std::shared_ptr<isobus::VTObject> &object, Kind kind);

// The object of an entry if it can be drawn now; nullptr means the cells are
// blanked (working set absent, object missing or not available, 4.7.4,
// 4.7.9, 4.7.14).
std::shared_ptr<isobus::VTObject> displayable_object(
    const Entry &entry,
    const std::shared_ptr<isobus::VirtualTerminalServerManagedWorkingSet> &working_set);
#endif
}
