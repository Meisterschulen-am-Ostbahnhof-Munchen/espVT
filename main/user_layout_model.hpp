#pragma once

// Pure model of the User-Layout screen (ISO 11783-6 4.7): the Window Cell grid,
// the Key Cells, the operator's mapping and the VT On User-Layout Hide/Show
// messages (H.20). No ESP-IDF or AgIsoStack++ dependencies, so the host test
// tools/test_user_layout.py compiles this header directly.

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace user_layout
{
// 4.7.2: a User-Layout Data Mask is a grid of 2 x 6 Window Cells.
constexpr int WINDOW_COLUMNS = 2;
constexpr int WINDOW_ROWS = 6;
constexpr int WINDOW_CELLS = WINDOW_COLUMNS * WINDOW_ROWS;
// 4.7.8: espVT has one User-Layout Soft Key Mask with one Key Cell per soft
// key place (2 x 6, the same order as the soft key area).
constexpr int KEY_CELLS = 12;
// B.20: a Key Group holds one to four Keys.
constexpr int MAXIMUM_KEYS_PER_GROUP = 4;
constexpr std::uint16_t NULL_ID = 0xFFFF;

struct CellSize
{
    int width = 0;
    int height = 0;
};

// 4.7.5: Data Mask width / 2 and height / 6, rounded down.
constexpr CellSize window_cell_size(int data_mask_width, int data_mask_height)
{
    return { data_mask_width / WINDOW_COLUMNS, data_mask_height / WINDOW_ROWS };
}

constexpr int window_cell_column(int cell)
{
    return cell % WINDOW_COLUMNS;
}

constexpr int window_cell_row(int cell)
{
    return cell / WINDOW_COLUMNS;
}

constexpr int window_cell_index(int column, int row)
{
    return row * WINDOW_COLUMNS + column;
}

// A Window Mask of width x height Window Cells (B.19) placed with its top left
// corner in this cell fits when it stays inside the grid.
constexpr bool window_fits(int cell, int width, int height)
{
    return (cell >= 0) && (cell < WINDOW_CELLS) && (width >= 1) && (height >= 1) &&
           (window_cell_column(cell) + width <= WINDOW_COLUMNS) &&
           (window_cell_row(cell) + height <= WINDOW_ROWS);
}

// A Key Group of `keys` Keys placed at this Key Cell takes this and the next
// cells; all of them must exist.
constexpr bool key_group_fits(int cell, int keys)
{
    return (cell >= 0) && (keys >= 1) && (keys <= MAXIMUM_KEYS_PER_GROUP) && (cell + keys <= KEY_CELLS);
}

enum class Kind : std::uint8_t
{
    Window = 0,
    KeyGroup = 1,
};

// One mapped object. For a Window Mask, width and height are in Window Cells;
// for a Key Group, width is its number of Key Cells and height is 1.
struct Entry
{
    Kind kind = Kind::Window;
    std::uint64_t name = 0; ///< NAME of the working set master that owns the object
    std::uint16_t object_id = NULL_ID;
    std::uint8_t cell = 0; ///< Top left Window Cell or first Key Cell
    std::uint8_t width = 1;
    std::uint8_t height = 1;

    bool operator==(const Entry &other) const
    {
        return (kind == other.kind) && (name == other.name) && (object_id == other.object_id) &&
               (cell == other.cell) && (width == other.width) && (height == other.height);
    }
};

inline bool entry_fits(const Entry &entry)
{
    return (entry.kind == Kind::Window) ? window_fits(entry.cell, entry.width, entry.height) :
                                          ((entry.height == 1) && key_group_fits(entry.cell, entry.width));
}

// The Window Cells or Key Cells an entry occupies.
inline std::vector<int> covered_cells(const Entry &entry)
{
    std::vector<int> cells;
    if (!entry_fits(entry))
    {
        return cells;
    }
    if (entry.kind == Kind::KeyGroup)
    {
        for (int index = 0; index < entry.width; ++index)
        {
            cells.push_back(entry.cell + index);
        }
        return cells;
    }
    for (int row = 0; row < entry.height; ++row)
    {
        for (int column = 0; column < entry.width; ++column)
        {
            cells.push_back(window_cell_index(window_cell_column(entry.cell) + column,
                                              window_cell_row(entry.cell) + row));
        }
    }
    return cells;
}

inline bool entries_overlap(const Entry &first, const Entry &second)
{
    if (first.kind != second.kind)
    {
        return false;
    }
    const auto first_cells = covered_cells(first);
    for (const int cell : covered_cells(second))
    {
        if (std::find(first_cells.begin(), first_cells.end(), cell) != first_cells.end())
        {
            return true;
        }
    }
    return false;
}

enum class ResizeResult : std::uint8_t
{
    Unchanged,
    Resized,
    Removed,
};

// The operator's assignment of Window Masks to Window Cells and Key Groups to
// Key Cells (4.7.4, 4.7.9).
class Mapping
{
public:
    const std::vector<Entry> &entries() const
    {
        return list;
    }

    // Places an entry; entries of the same kind that overlap it are removed.
    // Returns false (and changes nothing) if the entry does not fit.
    bool place(const Entry &entry)
    {
        if (!entry_fits(entry) || (entry.object_id == NULL_ID))
        {
            return false;
        }
        list.erase(std::remove_if(list.begin(),
                                  list.end(),
                                  [&entry](const Entry &existing) {
                                      return entries_overlap(existing, entry) ||
                                             ((existing.kind == entry.kind) && (existing.name == entry.name) &&
                                              (existing.object_id == entry.object_id));
                                  }),
                   list.end());
        list.push_back(entry);
        return true;
    }

    // Removes the entry that covers this cell. Returns true if one was removed.
    bool clear_cell(Kind kind, int cell)
    {
        const auto before = list.size();
        list.erase(std::remove_if(list.begin(),
                                  list.end(),
                                  [kind, cell](const Entry &existing) {
                                      if (existing.kind != kind)
                                      {
                                          return false;
                                      }
                                      const auto cells = covered_cells(existing);
                                      return std::find(cells.begin(), cells.end(), cell) != cells.end();
                                  }),
                   list.end());
        return list.size() != before;
    }

    const Entry *at(Kind kind, int cell) const
    {
        for (const auto &existing : list)
        {
            if (existing.kind != kind)
            {
                continue;
            }
            const auto cells = covered_cells(existing);
            if (std::find(cells.begin(), cells.end(), cell) != cells.end())
            {
                return &existing;
            }
        }
        return nullptr;
    }

    // ISO 11783-6 4.7.16 Table 7: the object of a mapped entry has a new size
    // (Window Mask width x height, or the number of Keys of a Key Group). A
    // smaller object keeps its place and frees the other cells. A larger one
    // keeps its place if it still fits and the extra cells are empty;
    // otherwise it is removed from the mapping.
    ResizeResult resize(Kind kind, std::uint64_t name, std::uint16_t object_id, int width, int height)
    {
        for (auto it = list.begin(); it != list.end(); ++it)
        {
            if ((it->kind != kind) || (it->name != name) || (it->object_id != object_id))
            {
                continue;
            }
            if ((it->width == width) && (it->height == height))
            {
                return ResizeResult::Unchanged;
            }
            Entry resized = *it;
            resized.width = static_cast<std::uint8_t>(std::clamp(width, 0, 255));
            resized.height = static_cast<std::uint8_t>(std::clamp(height, 0, 255));
            bool keeps_place = entry_fits(resized) && (resized.width == width) && (resized.height == height);
            for (const auto &other : list)
            {
                if (keeps_place && (&other != &*it) && entries_overlap(other, resized))
                {
                    keeps_place = false;
                }
            }
            if (!keeps_place)
            {
                list.erase(it);
                return ResizeResult::Removed;
            }
            *it = resized;
            return ResizeResult::Resized;
        }
        return ResizeResult::Unchanged;
    }

    void clear()
    {
        list.clear();
    }

    // Non-volatile format: byte 0 = format version, then per entry 14 bytes:
    // kind, NAME (8 bytes, little endian), object ID (2 bytes, little
    // endian), cell, width, height.
    static constexpr std::uint8_t FORMAT_VERSION = 1;
    static constexpr std::size_t ENTRY_BYTES = 14;

    std::vector<std::uint8_t> serialize() const
    {
        std::vector<std::uint8_t> data;
        data.reserve(1 + list.size() * ENTRY_BYTES);
        data.push_back(FORMAT_VERSION);
        for (const auto &entry : list)
        {
            data.push_back(static_cast<std::uint8_t>(entry.kind));
            for (int byte = 0; byte < 8; ++byte)
            {
                data.push_back(static_cast<std::uint8_t>(entry.name >> (8 * byte)));
            }
            data.push_back(static_cast<std::uint8_t>(entry.object_id & 0xFFU));
            data.push_back(static_cast<std::uint8_t>(entry.object_id >> 8U));
            data.push_back(entry.cell);
            data.push_back(entry.width);
            data.push_back(entry.height);
        }
        return data;
    }

    // Restores a mapping; entries that are malformed or don't fit are dropped.
    // Returns false for an unknown format (the mapping is then empty).
    bool deserialize(const std::vector<std::uint8_t> &data)
    {
        list.clear();
        if (data.empty() || (data[0] != FORMAT_VERSION) || (((data.size() - 1) % ENTRY_BYTES) != 0))
        {
            return false;
        }
        for (std::size_t offset = 1; offset + ENTRY_BYTES <= data.size(); offset += ENTRY_BYTES)
        {
            if (data[offset] > static_cast<std::uint8_t>(Kind::KeyGroup))
            {
                continue;
            }
            Entry entry;
            entry.kind = static_cast<Kind>(data[offset]);
            entry.name = 0;
            for (int byte = 0; byte < 8; ++byte)
            {
                entry.name |= static_cast<std::uint64_t>(data[offset + 1 + byte]) << (8 * byte);
            }
            entry.object_id = static_cast<std::uint16_t>(data[offset + 9] | (data[offset + 10] << 8U));
            entry.cell = data[offset + 11];
            entry.width = data[offset + 12];
            entry.height = data[offset + 13];
            place(entry);
        }
        return true;
    }

private:
    std::vector<Entry> list;
};

// H.20 VT On User-Layout Hide/Show: function 0x09, two object IDs with a state
// bit each; the second may be the NULL Object ID with state 0. Byte 8 is
// reserved (FF) up to VT version 5.
constexpr std::uint8_t VT_ON_USER_LAYOUT_HIDE_SHOW = 0x09;

inline std::array<std::uint8_t, 8> pack_hide_show(std::uint16_t first_id,
                                                  bool first_shown,
                                                  std::uint16_t second_id = NULL_ID,
                                                  bool second_shown = false)
{
    return {
        VT_ON_USER_LAYOUT_HIDE_SHOW,
        static_cast<std::uint8_t>(first_id & 0xFFU),
        static_cast<std::uint8_t>(first_id >> 8U),
        static_cast<std::uint8_t>(first_shown ? 1U : 0U),
        static_cast<std::uint8_t>(second_id & 0xFFU),
        static_cast<std::uint8_t>(second_id >> 8U),
        static_cast<std::uint8_t>(((second_id != NULL_ID) && second_shown) ? 1U : 0U),
        0xFF,
    };
}

struct VisibleObject
{
    std::uint64_t name = 0;
    std::uint16_t object_id = NULL_ID;

    bool operator==(const VisibleObject &other) const
    {
        return (name == other.name) && (object_id == other.object_id);
    }
};

struct HideShowMessage
{
    std::uint64_t name = 0; ///< Destination: the working set that owns the objects
    std::array<std::uint8_t, 8> data{};
};

// Turns the set of Window Masks and Key Groups that are on screen into H.20
// messages: one report per change of an object, at most one per object every
// MINIMUM_INTERVAL_MS (H.20 allows 5 per second per mask). Changes inside that
// time are coalesced into the last state; a change that is undone before it
// was reported sends nothing. Two objects of the same working set share a
// message.
class VisibilityTracker
{
public:
    static constexpr std::uint32_t MINIMUM_INTERVAL_MS = 200;

    // The objects that are shown now; every other tracked object is hidden.
    void set_visible(const std::vector<VisibleObject> &visible)
    {
        for (auto &state : states)
        {
            state.desired = false;
        }
        for (const auto &object : visible)
        {
            auto *state = find(object.name, object.object_id);
            if (state == nullptr)
            {
                states.push_back({ object.name, object.object_id, true, false, false, 0 });
            }
            else
            {
                state->desired = true;
            }
        }
    }

    // The working set is gone: it gets no more messages.
    void forget(std::uint64_t name)
    {
        states.erase(std::remove_if(states.begin(),
                                    states.end(),
                                    [name](const State &state) { return state.name == name; }),
                     states.end());
    }

    std::vector<std::uint64_t> names() const
    {
        std::vector<std::uint64_t> result;
        for (const auto &state : states)
        {
            if (std::find(result.begin(), result.end(), state.name) == result.end())
            {
                result.push_back(state.name);
            }
        }
        return result;
    }

    bool reported_shown(std::uint64_t name, std::uint16_t object_id) const
    {
        for (const auto &state : states)
        {
            if ((state.name == name) && (state.object_id == object_id))
            {
                return state.reported;
            }
        }
        return false;
    }

    // A polled message could not be sent: its objects count as not reported
    // again, so a later poll (after the rate limit) sends their state again.
    void send_failed(const HideShowMessage &message)
    {
        const std::uint16_t ids[2] = {
            static_cast<std::uint16_t>(message.data[1] | (message.data[2] << 8U)),
            static_cast<std::uint16_t>(message.data[4] | (message.data[5] << 8U)),
        };
        const bool shown[2] = { message.data[3] == 1U, message.data[6] == 1U };
        for (int index = 0; index < 2; ++index)
        {
            State *state = (ids[index] == NULL_ID) ? nullptr : find(message.name, ids[index]);
            if ((state != nullptr) && (state->reported == shown[index]))
            {
                state->reported = !shown[index];
            }
        }
    }

    std::vector<HideShowMessage> poll(std::uint32_t now_ms)
    {
        std::vector<HideShowMessage> messages;
        std::vector<State *> due;
        for (auto &state : states)
        {
            if ((state.desired != state.reported) &&
                (!state.ever_reported || ((now_ms - state.last_report_ms) >= MINIMUM_INTERVAL_MS)))
            {
                due.push_back(&state);
            }
        }
        for (std::size_t index = 0; index < due.size(); ++index)
        {
            State *first = due[index];
            if (first == nullptr)
            {
                continue;
            }
            State *second = nullptr;
            for (std::size_t other = index + 1; other < due.size(); ++other)
            {
                if ((due[other] != nullptr) && (due[other]->name == first->name))
                {
                    second = due[other];
                    due[other] = nullptr;
                    break;
                }
            }
            HideShowMessage message;
            message.name = first->name;
            message.data = pack_hide_show(first->object_id,
                                          first->desired,
                                          second ? second->object_id : NULL_ID,
                                          second ? second->desired : false);
            messages.push_back(message);
            for (State *state : { first, second })
            {
                if (state != nullptr)
                {
                    state->reported = state->desired;
                    state->ever_reported = true;
                    state->last_report_ms = now_ms;
                }
            }
        }
        // Hidden objects are dropped once their rate limit has run out.
        states.erase(std::remove_if(states.begin(),
                                    states.end(),
                                    [now_ms](const State &state) {
                                        return !state.desired && !state.reported &&
                                               (!state.ever_reported ||
                                                ((now_ms - state.last_report_ms) >= MINIMUM_INTERVAL_MS));
                                    }),
                     states.end());
        return messages;
    }

private:
    struct State
    {
        std::uint64_t name;
        std::uint16_t object_id;
        bool desired;
        bool reported;
        bool ever_reported;
        std::uint32_t last_report_ms;
    };

    State *find(std::uint64_t name, std::uint16_t object_id)
    {
        for (auto &state : states)
        {
            if ((state.name == name) && (state.object_id == object_id))
            {
                return &state;
            }
        }
        return nullptr;
    }

    std::vector<State> states;
};
}
