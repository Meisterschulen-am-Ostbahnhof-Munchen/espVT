#include "vt_graphics_context.hpp"
#include "vt_scene_renderer.hpp"

#if ISOVT_ENABLE_AGISOSTACK

#include "sdkconfig.h"

#include <algorithm>
#include <atomic>
#include <map>
#include <mutex>
#include <utility>

#include "esp_heap_caps.h"
#include "esp_log.h"

namespace vt_graphics_context
{
namespace
{
constexpr char TAG[] = "vt_gc";
using Type = isobus::VirtualTerminalObjectType;

constexpr std::size_t CANVAS_BUDGET_BYTES = static_cast<std::size_t>(CONFIG_ISOVT_GC_CANVAS_MEMORY_KB) * 1024U;
// Queued operations not yet drawn by the render task. A text or polygon
// carries up to 1 KB; the render task normally empties the queue every frame.
constexpr std::size_t MAX_QUEUED_BYTES = 256U * 1024U;

std::mutex canvas_mutex; ///< canvases, queue and markers
std::map<const isobus::GraphicsContext *, std::shared_ptr<CanvasBuffer>> canvases;
std::atomic<std::size_t> canvas_bytes{ 0 };
std::vector<Operation> queue;
std::size_t queued_bytes = 0;
bool queue_overflow_logged = false;

// Commands seen on the bus before the server processed them, per (source
// address, object ID): the colour of a Change Background Colour or Change
// Attribute AID 11 (fills the canvas even with an unchanged colour), and of a
// Set Background Colour sub-command (never fills).
using MarkerKey = std::pair<std::uint8_t, std::uint16_t>;
std::map<MarkerKey, std::uint8_t> background_writes;
std::map<MarkerKey, std::uint8_t> background_sub_commands;

std::uint8_t address_of(const std::shared_ptr<WorkingSet> &working_set)
{
    const auto control_function = working_set ? working_set->get_control_function() : nullptr;
    return control_function ? control_function->get_address() : 0xFE;
}

std::shared_ptr<isobus::VTObject> find_object(const std::shared_ptr<WorkingSet> &working_set, std::uint16_t id)
{
    if (!working_set || (id == 0xFFFF))
    {
        return nullptr;
    }
    const auto &tree = working_set->get_object_tree();
    const auto found = tree.find(id);
    return (found != tree.end()) ? found->second : nullptr;
}

template <typename Object>
std::shared_ptr<Object> find_typed(const std::shared_ptr<WorkingSet> &working_set, std::uint16_t id, Type type)
{
    const auto object = find_object(working_set, id);
    return (object && (object->get_object_type() == type)) ? std::static_pointer_cast<Object>(object) : nullptr;
}

int attribute(const std::shared_ptr<isobus::VTObject> &object, std::uint8_t id, int fallback)
{
    std::uint32_t value = 0;
    return (object && object->get_attribute(id, value)) ? static_cast<int>(value) : fallback;
}

std::size_t canvas_size(const isobus::GraphicsContext &object)
{
    return static_cast<std::size_t>(object.get_canvas_width()) * object.get_canvas_height();
}

// Bytes of the canvases in the map; called with canvas_mutex held. A canvas
// dropped from the map counts as free at once, although the render task can
// hold it until the end of its frame.
std::size_t reserved_bytes()
{
    std::size_t total = 0;
    for (const auto &entry : canvases)
    {
        total += entry.second->bytes;
    }
    return total;
}

// Creates and fills a canvas; called with canvas_mutex held.
std::shared_ptr<CanvasBuffer> create_canvas(const std::shared_ptr<isobus::GraphicsContext> &object,
                                            const std::shared_ptr<WorkingSet> &working_set)
{
    const std::size_t width = object->get_canvas_width();
    const std::size_t height = object->get_canvas_height();
    const std::size_t bytes = width * height;
    if (bytes == 0)
    {
        return nullptr;
    }
    const std::size_t reserved = reserved_bytes();
    if (reserved + bytes > CANVAS_BUDGET_BYTES)
    {
        ESP_LOGW(TAG, "Graphics Context %u: canvas %ux%u exceeds the %u KB canvas memory (%u KB used), not drawn",
                 static_cast<unsigned>(object->get_id()),
                 static_cast<unsigned>(width),
                 static_cast<unsigned>(height),
                 static_cast<unsigned>(CANVAS_BUDGET_BYTES / 1024U),
                 static_cast<unsigned>(reserved / 1024U));
        return nullptr;
    }
    auto *pixels = static_cast<std::uint8_t *>(heap_caps_malloc(bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (pixels == nullptr)
    {
        ESP_LOGW(TAG, "Graphics Context %u: no PSRAM for a %ux%u canvas, not drawn",
                 static_cast<unsigned>(object->get_id()),
                 static_cast<unsigned>(width),
                 static_cast<unsigned>(height));
        return nullptr;
    }
    auto buffer = std::make_shared<CanvasBuffer>();
    buffer->canvas.pixels = pixels;
    buffer->canvas.width = static_cast<int>(width);
    buffer->canvas.height = static_cast<int>(height);
    // From VT version 7 on the canvas keeps all colours, whatever its format
    buffer->canvas.colour_limit = (vt_scene_renderer::running_vt_version() >= 7) ?
                                      256 :
                                      gc_canvas::colour_limit_of_format(static_cast<std::uint8_t>(object->get_format()));
    buffer->object = object;
    buffer->working_set = working_set;
    buffer->object_id = object->get_id();
    buffer->bytes = bytes;
    buffer->known_background = object->get_background_color();
    // B.18: filled with the background colour at parsing time
    gc_canvas::fill_canvas(buffer->canvas, object->get_background_color());
    canvas_bytes += bytes;
    canvases[object.get()] = buffer;
    ESP_LOGI(TAG, "Graphics Context %u: %ux%u canvas, %u KB of %u KB canvas memory used",
             static_cast<unsigned>(object->get_id()),
             static_cast<unsigned>(width),
             static_cast<unsigned>(height),
             static_cast<unsigned>(reserved_bytes() / 1024U),
             static_cast<unsigned>(CANVAS_BUDGET_BYTES / 1024U));
    return buffer;
}

// Drops the canvases whose object or working set is gone, and those of the
// working set whose object is no longer in its pool; called with canvas_mutex held.
void drop_stale_canvases(const std::shared_ptr<WorkingSet> &working_set)
{
    for (auto entry = canvases.begin(); entry != canvases.end();)
    {
        const auto object = entry->second->object.lock();
        const auto owner = entry->second->working_set.lock();
        bool keep = object && owner;
        if (keep && (owner == working_set))
        {
            const auto current = find_object(owner, entry->second->object_id);
            keep = (current == object);
        }
        entry = keep ? std::next(entry) : canvases.erase(entry);
    }
}

// Drops every canvas of the working set; called with canvas_mutex held.
void drop_canvases_of(const std::shared_ptr<WorkingSet> &working_set)
{
    for (auto entry = canvases.begin(); entry != canvases.end();)
    {
        const auto owner = entry->second->working_set.lock();
        const bool keep = owner && (owner != working_set) && !entry->second->object.expired();
        entry = keep ? std::next(entry) : canvases.erase(entry);
    }
}

// Called with canvas_mutex held.
std::shared_ptr<CanvasBuffer> find_canvas(const std::shared_ptr<isobus::GraphicsContext> &object)
{
    const auto found = canvases.find(object.get());
    if (found == canvases.end())
    {
        return nullptr;
    }
    if (found->second->object.lock() != object)
    {
        // A new object at the address of a freed one
        canvases.erase(found);
        return nullptr;
    }
    return found->second;
}

std::size_t payload_bytes(const Operation &operation)
{
    return sizeof(Operation) + operation.draw.text.size() +
           operation.draw.points.size() * sizeof(isobus::VirtualTerminalServer::GraphicsContextPoint);
}

void push(Operation &&operation)
{
    const std::size_t bytes = payload_bytes(operation);
    if (queued_bytes + bytes > MAX_QUEUED_BYTES)
    {
        if (!queue_overflow_logged)
        {
            ESP_LOGW(TAG, "Graphics Context drawing queue full (%u bytes); dropping operations until the render task catches up",
                     static_cast<unsigned>(queued_bytes));
            queue_overflow_logged = true;
        }
        return;
    }
    queued_bytes += bytes;
    queue.push_back(std::move(operation));
}

// Does a macro of the working set set this background colour with the Set
// Background Colour sub-command? Then a background change without a marker
// can't be told apart from an attribute write, and the canvas is kept.
bool macro_sets_background(const std::shared_ptr<WorkingSet> &working_set, std::uint16_t object_id, std::uint8_t colour)
{
    for (const auto &entry : working_set->get_object_tree())
    {
        if (!entry.second || (entry.second->get_object_type() != Type::Macro))
        {
            continue;
        }
        const auto macro = std::static_pointer_cast<isobus::Macro>(entry.second);
        std::vector<std::uint8_t> command;
        for (std::uint16_t index = 0; index < macro->get_number_of_commands(); ++index)
        {
            if (macro->get_command_packet(index, command) && (command.size() >= 5) && (command[0] == 0xB8) &&
                (static_cast<std::uint16_t>(command[1] | (command[2] << 8U)) == object_id) &&
                (command[3] == static_cast<std::uint8_t>(SubCommand::SetBackgroundColour)) && (command[4] == colour))
            {
                return true;
            }
        }
    }
    return false;
}

void queue_erase(const std::shared_ptr<WorkingSet> &working_set,
                 const std::shared_ptr<isobus::GraphicsContext> &object,
                 std::uint8_t colour)
{
    Operation operation;
    operation.kind = Operation::Kind::Erase;
    operation.working_set = working_set;
    operation.object = object;
    operation.colour = colour;
    push(std::move(operation));
}
}

CanvasBuffer::~CanvasBuffer()
{
    if (canvas.pixels != nullptr)
    {
        heap_caps_free(canvas.pixels);
        canvas_bytes -= bytes;
    }
}

void on_draw(const std::shared_ptr<WorkingSet> &working_set,
             const std::shared_ptr<isobus::GraphicsContext> &object,
             const DrawOperation &draw)
{
    if (!working_set || !object)
    {
        return;
    }
    Operation operation;
    operation.working_set = working_set;
    operation.object = object;
    operation.draw = draw;

    // F.56: Options bit 1 selects the colours of the attribute objects
    const bool attribute_colours = object->get_option(isobus::GraphicsContext::Options::UseAttributeObjectColours);
    const int foreground = object->get_foreground_colour();
    const int background = object->get_background_color();
    const auto line = find_typed<isobus::LineAttributes>(working_set, object->get_line_attributes(), Type::LineAttributes);
    const auto fill = find_typed<isobus::FillAttributes>(working_set, object->get_fill_attributes(), Type::FillAttributes);
    const auto font = find_typed<isobus::FontAttributes>(working_set, object->get_font_attributes(), Type::FontAttributes);
    const int line_colour = attribute(line, static_cast<std::uint8_t>(isobus::LineAttributes::AttributeName::LineColour), foreground);
    const int pen_colour = attribute_colours ? line_colour : foreground;

    operation.foreground = pen_colour;
    operation.background = background;
    if (line)
    {
        // Without Line Attributes lines and borders are suppressed (Table F.1)
        operation.pen.colour = pen_colour;
        operation.pen.width = attribute(line, static_cast<std::uint8_t>(isobus::LineAttributes::AttributeName::LineWidth), 1);
        operation.pen.line_art = line->get_line_art_bit_pattern();
    }
    if (fill)
    {
        const int fill_colour = attribute(fill, static_cast<std::uint8_t>(isobus::FillAttributes::AttributeName::FillColour), background);
        switch (fill->get_type())
        {
            case isobus::FillAttributes::FillType::NoFill:
                break;
            case isobus::FillAttributes::FillType::FillWithLineColor:
                operation.fill.kind = gc_canvas::Fill::Kind::Solid;
                operation.fill.colour = pen_colour;
                break;
            case isobus::FillAttributes::FillType::FillWithSpecifiedColorInFillColorAttribute:
                // F.56: the background colour, or with Options bit 1 the Fill Colour
                operation.fill.kind = gc_canvas::Fill::Kind::Solid;
                operation.fill.colour = attribute_colours ? fill_colour : background;
                break;
            case isobus::FillAttributes::FillType::FillWithPatternGivenByFillPatternAttribute:
                // A NULL Fill Pattern fills nothing (Table B.50)
                operation.fill_pattern = find_typed<isobus::PictureGraphic>(working_set, fill->get_fill_pattern(), Type::PictureGraphic);
                if (operation.fill_pattern)
                {
                    operation.fill.kind = gc_canvas::Fill::Kind::Pattern;
                }
                break;
        }
        if (attribute_colours)
        {
            operation.text_background = fill_colour;
        }
    }
    operation.text_colour = (attribute_colours && font) ? font->get_colour() : foreground;
    if (operation.text_background == gc_canvas::NO_COLOUR)
    {
        operation.text_background = background;
    }
    if (font)
    {
        operation.font = std::make_shared<isobus::FontAttributes>(*font);
    }
    operation.viewport_x = object->get_viewport_x();
    operation.viewport_y = object->get_viewport_y();
    operation.viewport_width = object->get_width();
    operation.viewport_height = object->get_height();
    operation.zoom = object->get_viewport_zoom();
    if (object->get_option(isobus::GraphicsContext::Options::Transparent))
    {
        operation.transparent_colour = object->get_transparency_colour();
    }

    std::lock_guard<std::mutex> lock(canvas_mutex);
    auto canvas = find_canvas(object);
    if (!canvas)
    {
        canvas = create_canvas(object, working_set);
    }
    if (canvas && (canvas->known_background != object->get_background_color()))
    {
        // Attribute writes raise a repaint before the next drawing command, so a
        // change seen first here came from the Set Background Colour sub-command
        canvas->known_background = object->get_background_color();
        background_sub_commands.erase({ address_of(working_set), object->get_id() });
    }
    push(std::move(operation));
}

void on_repaint(const std::shared_ptr<WorkingSet> &working_set)
{
    if (!working_set)
    {
        return;
    }
    const std::uint8_t address = address_of(working_set);
    std::lock_guard<std::mutex> lock(canvas_mutex);
    for (auto &entry : canvases)
    {
        auto &canvas = entry.second;
        const auto object = canvas->object.lock();
        if (!object || (canvas->working_set.lock() != working_set))
        {
            continue;
        }
        const std::uint8_t current = object->get_background_color();
        const MarkerKey key{ address, canvas->object_id };
        bool erase = false;
        const auto write = background_writes.find(key);
        const auto sub_command = background_sub_commands.find(key);
        if ((write != background_writes.end()) && (write->second == current))
        {
            // Change Background Colour or Change Attribute, also to the same colour
            erase = true;
            background_writes.erase(write);
        }
        else if (current != canvas->known_background)
        {
            if ((sub_command != background_sub_commands.end()) && (sub_command->second == current))
            {
                background_sub_commands.erase(sub_command);
            }
            else
            {
                // From a macro: an attribute write unless a macro could have used
                // the Set Background Colour sub-command
                erase = !macro_sets_background(working_set, canvas->object_id, current);
            }
        }
        canvas->known_background = current;
        if (erase)
        {
            queue_erase(working_set, object, current);
        }
    }
    // Markers for objects that are no Graphics Context with a canvas
    for (auto *markers : { &background_writes, &background_sub_commands })
    {
        for (auto marker = markers->begin(); marker != markers->end();)
        {
            const auto object = find_object(working_set, marker->first.second);
            const bool keep = (marker->first.first != address) ||
                              (object && (object->get_object_type() == Type::GraphicsContext) &&
                               (canvases.count(static_cast<const isobus::GraphicsContext *>(object.get())) != 0));
            marker = keep ? std::next(marker) : markers->erase(marker);
        }
    }
}

void note_command(std::uint8_t source_address, const std::vector<std::uint8_t> &data)
{
    if (data.size() < 5)
    {
        return;
    }
    const std::uint16_t object_id = static_cast<std::uint16_t>(data[1] | (data[2] << 8U));
    std::lock_guard<std::mutex> lock(canvas_mutex);
    switch (data[0])
    {
        case 0xA7: // Change Background Colour
            background_writes[{ source_address, object_id }] = data[3];
            break;
        case 0xAF: // Change Attribute
            if (data[3] == static_cast<std::uint8_t>(isobus::GraphicsContext::AttributeName::BackgroundColour))
            {
                background_writes[{ source_address, object_id }] = data[4];
            }
            break;
        case 0xB8: // Graphics Context, Set Background Colour sub-command
            if (data[3] == static_cast<std::uint8_t>(SubCommand::SetBackgroundColour))
            {
                background_sub_commands[{ source_address, object_id }] = data[4];
            }
            break;
        default:
            break;
    }
}

bool reserve_canvases(const std::shared_ptr<WorkingSet> &working_set)
{
    if (!working_set)
    {
        return true;
    }
    std::lock_guard<std::mutex> lock(canvas_mutex);
    // The canvases of replaced objects are freed first: a runtime update counts
    // the canvases of its new and replaced objects (ISO 11783-6 C.2.6)
    drop_stale_canvases(working_set);
    std::vector<std::shared_ptr<isobus::GraphicsContext>> missing;
    std::size_t needed = 0;
    for (const auto &entry : working_set->get_object_tree())
    {
        if (entry.second && (entry.second->get_object_type() == Type::GraphicsContext))
        {
            const auto object = std::static_pointer_cast<isobus::GraphicsContext>(entry.second);
            if (!find_canvas(object) && (canvas_size(*object) > 0))
            {
                needed += canvas_size(*object);
                missing.push_back(object);
            }
        }
    }
    const std::size_t reserved = reserved_bytes();
    bool fits = (reserved + needed <= CANVAS_BUDGET_BYTES);
    // B.18: a new canvas is filled with its background colour when the pool is parsed
    for (std::size_t index = 0; fits && (index < missing.size()); ++index)
    {
        fits = (create_canvas(missing[index], working_set) != nullptr);
    }
    if (!fits)
    {
        ESP_LOGE(TAG, "Object pool of SA %u: %u Graphics Context canvases need %u KB, %u KB of %u KB canvas memory free; out of memory",
                 static_cast<unsigned>(address_of(working_set)),
                 static_cast<unsigned>(missing.size()),
                 static_cast<unsigned>((needed + 1023U) / 1024U),
                 static_cast<unsigned>((CANVAS_BUDGET_BYTES - std::min(reserved, CANVAS_BUDGET_BYTES)) / 1024U),
                 static_cast<unsigned>(CANVAS_BUDGET_BYTES / 1024U));
        // The server deletes the whole pool
        drop_canvases_of(working_set);
    }
    return fits;
}

void on_object_pool_changed(const std::shared_ptr<WorkingSet> &working_set)
{
    std::lock_guard<std::mutex> lock(canvas_mutex);
    drop_stale_canvases(working_set);
}

void release_working_set(const std::shared_ptr<WorkingSet> &working_set)
{
    std::lock_guard<std::mutex> lock(canvas_mutex);
    drop_canvases_of(working_set);
    queue.erase(std::remove_if(queue.begin(),
                               queue.end(),
                               [&working_set](const Operation &operation) { return operation.working_set == working_set; }),
                queue.end());
    queued_bytes = 0;
    for (const auto &operation : queue)
    {
        queued_bytes += payload_bytes(operation);
    }
}

std::vector<Operation> take_operations()
{
    std::lock_guard<std::mutex> lock(canvas_mutex);
    std::vector<Operation> result;
    result.swap(queue);
    queued_bytes = 0;
    queue_overflow_logged = false;
    return result;
}

std::shared_ptr<CanvasBuffer> canvas_of(const std::shared_ptr<isobus::GraphicsContext> &object,
                                        const std::shared_ptr<WorkingSet> &working_set)
{
    if (!object)
    {
        return nullptr;
    }
    std::lock_guard<std::mutex> lock(canvas_mutex);
    auto canvas = find_canvas(object);
    if (!canvas)
    {
        canvas = create_canvas(object, working_set);
    }
    return canvas;
}

bool apply_raster_operation(const Operation &operation, CanvasBuffer &buffer)
{
    auto &canvas = buffer.canvas;
    if (operation.kind == Operation::Kind::Erase)
    {
        gc_canvas::fill_canvas(canvas, operation.colour);
        return true;
    }
    const auto &draw = operation.draw;
    gc_canvas::Fill fill = operation.fill;
    if (fill.kind == gc_canvas::Fill::Kind::Pattern)
    {
        const auto &picture = operation.fill_pattern;
        const auto &pixels = picture->get_raw_data();
        fill.pattern_width = picture->get_actual_width();
        fill.pattern_height = picture->get_actual_height();
        if (pixels.size() >= static_cast<std::size_t>(fill.pattern_width) * fill.pattern_height)
        {
            fill.pattern = pixels.data();
        }
        else
        {
            fill.kind = gc_canvas::Fill::Kind::None;
        }
    }

    switch (draw.subCommand)
    {
        case SubCommand::EraseRectangle:
            // Table F.1: the background colour, never the Fill Attributes
            gc_canvas::fill_rect(canvas, draw.cursorBefore.x, draw.cursorBefore.y, draw.width, draw.height, operation.background);
            return true;

        case SubCommand::DrawPoint:
            gc_canvas::set_pixel(canvas, draw.cursorAfter.x, draw.cursorAfter.y, operation.foreground);
            return true;

        case SubCommand::DrawLine:
            gc_canvas::draw_line(canvas,
                                 { draw.cursorBefore.x, draw.cursorBefore.y },
                                 { draw.cursorAfter.x, draw.cursorAfter.y },
                                 operation.pen);
            return true;

        case SubCommand::DrawRectangle:
            gc_canvas::draw_rectangle(canvas, draw.cursorBefore.x, draw.cursorBefore.y, draw.width, draw.height, operation.pen, fill);
            return true;

        case SubCommand::DrawClosedEllipse:
            gc_canvas::draw_ellipse(canvas, draw.cursorBefore.x, draw.cursorBefore.y, draw.width, draw.height, operation.pen, fill);
            return true;

        case SubCommand::DrawPolygon:
        {
            std::vector<gc_canvas::Point> points;
            points.reserve(draw.points.size() + 1U);
            points.push_back({ draw.cursorBefore.x, draw.cursorBefore.y });
            for (const auto &point : draw.points)
            {
                points.push_back({ point.x, point.y });
            }
            gc_canvas::draw_polygon(canvas, points, draw.polygonClosed, operation.pen, fill);
            return true;
        }

        case SubCommand::CopyCanvasToPictureGraphic:
        case SubCommand::CopyViewportToPictureGraphic:
        {
            const auto picture = find_typed<isobus::PictureGraphic>(operation.working_set, draw.objectID, Type::PictureGraphic);
            if (!picture)
            {
                return true;
            }
            auto &pixels = picture->get_raw_data();
            const int width = picture->get_actual_width();
            const int height = picture->get_actual_height();
            if (pixels.size() < static_cast<std::size_t>(width) * height)
            {
                pixels.resize(static_cast<std::size_t>(width) * height, 0);
            }
            const int limit = gc_canvas::colour_limit_of_format(static_cast<std::uint8_t>(picture->get_format()));
            if (draw.subCommand == SubCommand::CopyCanvasToPictureGraphic)
            {
                gc_canvas::copy_canvas_to_picture(canvas, pixels.data(), width, height, limit, operation.transparent_colour);
            }
            else
            {
                gc_canvas::copy_viewport_to_picture(canvas,
                                                    operation.viewport_x,
                                                    operation.viewport_y,
                                                    operation.viewport_width,
                                                    operation.viewport_height,
                                                    operation.zoom,
                                                    pixels.data(),
                                                    width,
                                                    height,
                                                    limit,
                                                    operation.transparent_colour);
            }
            return true;
        }

        default:
            return false;
    }
}

std::size_t used_bytes()
{
    return canvas_bytes.load();
}

std::size_t budget_bytes()
{
    return CANVAS_BUDGET_BYTES;
}

std::size_t free_bytes()
{
    std::lock_guard<std::mutex> lock(canvas_mutex);
    const std::size_t reserved = reserved_bytes();
    return (reserved < CANVAS_BUDGET_BYTES) ? (CANVAS_BUDGET_BYTES - reserved) : 0;
}
}

#endif
