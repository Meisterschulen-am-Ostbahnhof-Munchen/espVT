#pragma once

// Canvases of Graphics Context objects (ISO 11783-6 B.18) and the drawing
// sub-commands of the Graphics Context command (F.56).
//
// The VT server parses each sub-command on the CAN update thread and keeps the
// graphics cursor, colours, attribute objects and viewport in the object. The
// drawing sub-commands come here through its draw event: on_draw() takes a copy
// of the drawing state and queues the operation. The render task applies the
// queued operations in order (vt_scene_renderer), so text and VT objects are
// drawn with the same font rasterizer and object renderer as the screen, and no
// two threads use the panel at once.
//
// Each canvas is width x height palette indices in PSRAM, filled with the
// background colour when the object pool is parsed. That is one byte per pixel,
// the size ISO 11783-6 D.2 estimates for a 256 colour VT, so the canvases of a
// pool fit when the Memory Required of its Get Memory fitted. They are reserved
// before the End of Object Pool or Load Version response, which reports a pool
// whose canvases don't fit in ISOVT_GC_CANVAS_MEMORY_KB as out of memory. Writing the Background
// Colour attribute (Change Background Colour, Change Attribute AID 11) fills it
// again (Table B.58, Table B.59); the Set Background Colour sub-command does not.

#include "gc_canvas.hpp"

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#if ISOVT_ENABLE_AGISOSTACK
#include "isobus/isobus/isobus_virtual_terminal_objects.hpp"
#include "isobus/isobus/isobus_virtual_terminal_server.hpp"
#include "isobus/isobus/isobus_virtual_terminal_server_managed_working_set.hpp"

namespace vt_graphics_context
{
using WorkingSet = isobus::VirtualTerminalServerManagedWorkingSet;
using DrawOperation = isobus::VirtualTerminalServer::GraphicsContextDrawOperation;
using SubCommand = isobus::VirtualTerminalBase::GraphicsContextSubCommandID;

// A Draw Text or Draw VT Object result kept to show it at LCD resolution
// (render task only). The canvas holds it at VT resolution; scaled up to the
// LCD, glyphs and edges turn blocky. While the canvas pixels of region are
// still those the drawing left (after), the viewport shows region from before
// (or filled with background) with the text drawn on it by the screen font
// rasterizer, or the object rendered on it like on a mask.
struct CanvasOverlay
{
    int x = 0; ///< Region in canvas pixels, inside the canvas
    int y = 0;
    int width = 0;
    int height = 0;
    int text_x = 0; ///< Text or object origin in canvas pixels
    int text_y = 0;
    // Draw VT Object: the object, its size, and its look at VT resolution on
    // before, to notice a changed value or attribute; 0xFFFF for Draw Text
    std::uint16_t object_id = 0xFFFF;
    int object_width = 0;
    int object_height = 0;
    std::vector<std::uint16_t> drawn;
    std::string text; ///< UTF-8
    int character_width = 0;
    int character_height = 0;
    bool proportional = false;
    bool bold = false;
    bool underlined = false;
    bool crossed_out = false;
    bool italic = false;
    int text_colour = 0;
    int background = -1; ///< gc_canvas::NO_COLOUR for transparent text
    std::vector<std::uint8_t> before; ///< Region before the text, row by row
    std::vector<std::uint8_t> after; ///< Region after the text
};

// The canvas of one Graphics Context object. Its pixels are written and read by
// the render task only; the CAN thread creates and drops canvases.
struct CanvasBuffer
{
    CanvasBuffer() = default;
    CanvasBuffer(const CanvasBuffer &) = delete;
    CanvasBuffer &operator=(const CanvasBuffer &) = delete;
    ~CanvasBuffer();

    gc_canvas::Canvas canvas;
    std::weak_ptr<isobus::GraphicsContext> object;
    std::weak_ptr<WorkingSet> working_set;
    std::uint16_t object_id = 0xFFFF;
    std::size_t bytes = 0;
    // Background colour the CAN thread last saw, to tell an attribute write from
    // the Set Background Colour sub-command
    std::uint8_t known_background = 0;
    // Draw Text and Draw VT Object results still on the canvas, oldest first
    // (render task only)
    std::vector<CanvasOverlay> overlays;
};

// One queued drawing sub-command with the drawing state of its object when the
// command was processed.
struct Operation
{
    enum class Kind : std::uint8_t
    {
        Draw,
        Erase, ///< Background Colour attribute written: fill the canvas with colour
    };
    Kind kind = Kind::Draw;
    std::shared_ptr<WorkingSet> working_set;
    std::shared_ptr<isobus::GraphicsContext> object;
    DrawOperation draw;
    int colour = 0; ///< Erase colour

    // Colours per F.56 and Options bit 1, NO_COLOUR where nothing is drawn
    int foreground = gc_canvas::NO_COLOUR; ///< Points; Draw Point and line fallback
    int background = gc_canvas::NO_COLOUR; ///< Erase Rectangle and opaque text
    int text_colour = gc_canvas::NO_COLOUR;
    int text_background = gc_canvas::NO_COLOUR;
    gc_canvas::Pen pen; ///< Borders and lines; colour NO_COLOUR without Line Attributes
    gc_canvas::Fill fill; ///< pattern stays nullptr; see fill_pattern
    std::shared_ptr<isobus::PictureGraphic> fill_pattern;
    std::shared_ptr<isobus::FontAttributes> font; ///< Copy of the Font Attributes object
    // Viewport and transparency for the copy sub-commands
    std::int16_t viewport_x = 0;
    std::int16_t viewport_y = 0;
    std::uint16_t viewport_width = 0;
    std::uint16_t viewport_height = 0;
    float zoom = 1.0F;
    int transparent_colour = gc_canvas::NO_COLOUR;
};

// CAN update thread (the thread that runs the VT server's update()):
void on_draw(const std::shared_ptr<WorkingSet> &working_set,
             const std::shared_ptr<isobus::GraphicsContext> &object,
             const DrawOperation &operation);
// Repaint event of a working set: detects writes of the Background Colour attribute.
void on_repaint(const std::shared_ptr<WorkingSet> &working_set);
// A VT command as received from source_address, before the server processes it.
void note_command(std::uint8_t source_address, const std::vector<std::uint8_t> &data);
// A pool was parsed, before it is answered: drops the canvases of objects that
// are gone or replaced, then creates and fills the canvases of all its Graphics
// Context objects that have none. All or nothing: returns false, keeping no
// canvas of the working set, when they don't fit in the canvas memory.
bool reserve_canvases(const std::shared_ptr<WorkingSet> &working_set);
// After a pool was parsed, deleted or replaced: drops the canvases of objects
// that are gone. reserve_canvases() created the new ones.
void on_object_pool_changed(const std::shared_ptr<WorkingSet> &working_set);
// Deleted pool or shut down working set: drops all its canvases and queued drawing.
void release_working_set(const std::shared_ptr<WorkingSet> &working_set);

// Render task:
std::vector<Operation> take_operations();
// Canvas of the object, created (filled with its background colour) when it has
// none yet; nullptr without memory or for a canvas of size 0.
std::shared_ptr<CanvasBuffer> canvas_of(const std::shared_ptr<isobus::GraphicsContext> &object,
                                        const std::shared_ptr<WorkingSet> &working_set);
// Applies every sub-command except Draw Text and Draw VT Object, which need the
// renderer. Returns false for those.
bool apply_raster_operation(const Operation &operation, CanvasBuffer &canvas);
// Total bytes of all canvases and the configured limit.
std::size_t used_bytes();
std::size_t budget_bytes();
// Canvas memory not reserved by any canvas, for Get Memory (any thread).
std::size_t free_bytes();
}
#endif
