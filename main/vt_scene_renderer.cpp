#include "alpha_layer_model.hpp"
#include "vt_scene_renderer.hpp"

#include "board_pins.hpp"
#include "aux_n_manager.hpp"
#include "gnss_um982.hpp"
#include "input_validation_model.hpp"
#include "isobus_terminal_server.hpp"
#include "keypad.hpp"
#include "lcd_panel.hpp"
#include "mask_layout.hpp"
#include "screen_capture.hpp"
#include "lvgl_terminal_view.hpp"
#include "object_pool_store.hpp"
#include "section_control.hpp"
#include "text_edit_model.hpp"
#include "text_keyboard_model.hpp"
#include "ui_text.hpp"
#include "user_layout.hpp"
#include "vt_flash.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <utility>
#include <cmath>
#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <numeric>
#include <set>
#include <type_traits>
#include <string>
#include <vector>

#include "esp_log.h"
#include "esp_app_desc.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "driver/twai.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/idf_additions.h"

#if ISOVT_ENABLE_AGISOSTACK
#include "isobus/isobus/can_network_manager.hpp"
#include "isobus/isobus/isobus_virtual_terminal_objects.hpp"
#include "isobus/isobus/isobus_virtual_terminal_server_managed_working_set.hpp"
#include "object_tree_lock.hpp"
#include "scaled_graphic_model.hpp"
#include "vt_graphic_cache.hpp"
#include "vt_graphics_context.hpp"
#endif

namespace
{
constexpr char TAG[] = "vt_render";
using Txt = ui_text::Id;

// The Button or Key the operator is holding, NULL_OBJECT_ID (0xFFFF) for none.
std::atomic<std::uint16_t> pressed_object_id{ 0xFFFF };
std::atomic<std::uint64_t> pressed_working_set_name{ 0 };

const char *tr(Txt id)
{
    return ui_text::get(id);
}

// The menus follow the terminal language; languages without a translation
// table show English. Machines still get the selected language code.
void apply_ui_language(vt_scene_renderer::TerminalLanguage language)
{
    switch (language)
    {
        case vt_scene_renderer::TerminalLanguage::Polish:
            ui_text::set_language(ui_text::Language::Polish);
            break;
        case vt_scene_renderer::TerminalLanguage::German:
            ui_text::set_language(ui_text::Language::German);
            break;
        default:
            ui_text::set_language(ui_text::Language::English);
            break;
    }
}
constexpr std::uint16_t NULL_OBJECT_ID = 0xFFFF;
constexpr int SOFT_KEY_COLUMNS = 2;
constexpr int SOFT_KEY_ROWS = mask_layout::SOFT_KEY_ROWS;
constexpr int SOFT_KEY_SLOTS = SOFT_KEY_COLUMNS * SOFT_KEY_ROWS;
// ISO 11783-6 4.5.3.5: a soft key mask with more keys than physical soft keys
// is paged in groups. The last two slots become the navigation soft keys, so a
// page holds the physical soft keys minus the navigation soft keys.
constexpr int SOFT_KEY_NAVIGATION_SLOTS = 2;
constexpr int SOFT_KEY_PAGE_SIZE = SOFT_KEY_SLOTS - SOFT_KEY_NAVIGATION_SLOTS;
constexpr std::uint16_t MAXIMUM_VIRTUAL_SOFT_KEYS = 64;
std::atomic<std::uint16_t> soft_key_page_mask_id{ 0xFFFF };
std::atomic<std::uint64_t> soft_key_page_owner{ 0 }; // NAME of the working set the mask belongs to
std::atomic<std::uint16_t> soft_key_page{ 0 };
constexpr int CONTROL_PADDING = 2;
constexpr int LEFT_INFO_WIDTH = 200;
constexpr int VT_ORIGIN_X = 0;
// Screen strip left of the working set bar that holds the 64 px MENU button at x=16.
constexpr int MENU_STRIP_WIDTH = 83;
constexpr std::uint16_t CHROME_BACKGROUND = 0x2945;
constexpr std::uint16_t CHROME_DARK = 0x1082;
constexpr std::uint16_t CHROME_ACTIVE = 0x05E0;
constexpr std::uint16_t CHROME_BORDER = 0x7BEF;
constexpr std::uint16_t CHROME_TEXT = 0xFFFF;
constexpr std::uint16_t CHROME_FAULT = 0xF800;
constexpr std::uint16_t CHROME_WARNING = 0xFFE0;

// Working sets whose pool the VT deleted or rejected, by NAME, with the reason
// the operator sees (vt_scene_renderer::set_working_set_suspension()).
std::mutex suspension_mutex;
std::map<std::uint64_t, ui_text::Text> suspended_working_sets;

ui_text::Text suspension_of(std::uint64_t name)
{
    std::lock_guard<std::mutex> lock(suspension_mutex);
    const auto found = suspended_working_sets.find(name);
    return (found == suspended_working_sets.end()) ? ui_text::Text() : found->second;
}

// The short tile text, split into two lines at its dash
std::pair<std::string, std::string> suspension_short_lines()
{
    const std::string text = ui_text::get(ui_text::Id::WorkingSetSuspendedShort);
    constexpr char DASH[] = " \u2013 ";
    const std::size_t dash = text.find(DASH);
    if (dash == std::string::npos)
    {
        return { text, std::string() };
    }
    return { text.substr(0, dash), text.substr(dash + sizeof(DASH) - 1) };
}

struct ScreenRect
{
    int x = 0;
    int y = 0;
    int width = 0;
    int height = 0;
    vt_scene_renderer::HitTarget target;
};

std::mutex scene_mutex;
std::mutex hit_targets_mutex;
std::vector<ScreenRect> hit_targets;
bool scene_visible = false;
std::atomic<bool> data_mask_frozen{ false };
// clear() while a frame is being drawn: the frame finishes and the scene is
// cleared when it releases scene_mutex, so the caller (the CAN thread
// answering Delete Object Pool) never waits for a long render.
std::atomic<bool> clear_pending{ false };

// The CAN thread changes an object tree only under its lock, which the render
// task holds for a whole frame, and it sends nothing while it waits. A frame
// therefore stops early when the CAN thread is about to change a tree: a pool
// is deleted (abort_frame()), or a parsed pool waits to be taken over. The
// stopped frame is discarded and everything is drawn again next time.
std::atomic<bool> frame_abort_requested{ false };
std::vector<const isobus::VirtualTerminalServerManagedWorkingSet *> frame_working_sets;
// All working sets with a pool, where external objects come from (4.6.11.6)
std::vector<std::shared_ptr<isobus::VirtualTerminalServerManagedWorkingSet>> frame_object_owners;
const isobus::VirtualTerminalServerManagedWorkingSet *frame_main_working_set = nullptr;
bool frame_stopped = false;

bool frame_should_stop()
{
    if (frame_stopped)
    {
        return true;
    }
    bool stop = frame_abort_requested.load(std::memory_order_relaxed);
#if ISOVT_ENABLE_AGISOSTACK
    for (const auto *working_set : frame_working_sets)
    {
        stop = stop || (working_set->get_object_pool_processing_state() ==
                         isobus::VirtualTerminalServerManagedWorkingSet::ObjectPoolProcessingThreadState::Success);
    }
#endif
    frame_stopped = stop;
    return stop;
}

void request_full_redraw_after_stop();

struct FrameStop
{
    FrameStop(const std::shared_ptr<isobus::VirtualTerminalServerManagedWorkingSet> &working_set,
              const std::vector<std::shared_ptr<isobus::VirtualTerminalServerManagedWorkingSet>> &working_sets,
              const std::vector<std::shared_ptr<isobus::VirtualTerminalServerManagedWorkingSet>> &auxiliary_working_sets)
    {
        frame_stopped = false;
        frame_object_owners = auxiliary_working_sets;
        frame_main_working_set = working_set.get();
        frame_working_sets.clear();
        for (const auto *list : { &working_sets, &auxiliary_working_sets })
        {
            for (const auto &entry : *list)
            {
                if (entry)
                {
                    frame_working_sets.push_back(entry.get());
                }
            }
        }
        if (working_set)
        {
            frame_working_sets.push_back(working_set.get());
        }
    }
    ~FrameStop()
    {
        if (frame_stopped)
        {
            request_full_redraw_after_stop();
        }
        frame_stopped = false;
        frame_abort_requested.store(false, std::memory_order_relaxed);
        frame_working_sets.clear();
        frame_object_owners.clear();
        frame_main_working_set = nullptr;
    }
    FrameStop(const FrameStop &) = delete;
    FrameStop &operator=(const FrameStop &) = delete;
};

void clear_locked()
{
    {
        std::lock_guard<std::mutex> targets_lock(hit_targets_mutex);
        hit_targets.clear();
    }
    scene_visible = false;
    vt_view::set_working_set_visible(false);
}

// Logs a frame that took 200 ms or more, with its three costliest objects
// (own time without children). The object timing is declared further down.
struct FrameTiming
{
    FrameTiming();
    ~FrameTiming();
    std::int64_t started;
};

// Declared after the scene_mutex lock, so it runs before the lock is released
struct PendingClear
{
    ~PendingClear()
    {
        if (clear_pending.exchange(false))
        {
            clear_locked();
        }
    }
};

// Partial redraw. A full render records the LCD rectangles where each object (and
// the variables and attributes it shows) was drawn. When afterwards only known
// objects change, the next render redraws just their rectangles.
constexpr std::size_t MAX_PARTIAL_RECTS = 16;
constexpr int MAX_PARTIAL_AREA_PERCENT = 40;
std::mutex change_mutex;
std::set<std::pair<std::uint8_t, std::uint16_t>> changed_objects; // (source address, object ID)
std::set<std::pair<std::uint8_t, std::uint16_t>> advanced_animations; // (source address, object ID)
bool full_redraw_requested = true;
bool repeat_last_update_requested = false;
bool recording_object_rects = false;
// Where the objects of the scene are shown. The key tells external objects, which
// belong to another working set, from the objects of the working set in front.
std::uint32_t rect_key(std::uint32_t owner, std::uint16_t object_id)
{
    return (owner << 16U) | object_id;
}
std::uint32_t rect_owner = 0; // Owner of the objects being drawn: 0 for the working set in front, otherwise address + 1
std::map<std::uint32_t, std::vector<lcd_panel::Rect>> object_rects;
// External objects of the scene drawn last (render task only): the addresses of
// the working sets its pointers refer to, whether or not that is valid now, and
// the objects shown as (NAME of the owner, object ID).
std::set<std::uint8_t> external_addresses;
std::set<std::pair<std::uint64_t, std::uint16_t>> external_objects;
std::set<std::pair<std::uint64_t, std::uint16_t>> shown_external_objects; // copy, guarded by change_mutex
// Flashing (vt_flash.hpp). Each frame draws one flash phase. The LCD rectangles
// of the flashing objects shown let the next phase redraw only those; with no
// flashing object on screen nothing is redrawn for flashing.
bool frame_flash_phase = false;
bool static_drawing = false; // Graphics Context Draw VT Object: no flashing
std::map<std::uint32_t, std::vector<lcd_panel::Rect>> flash_rects;
bool flash_redraw_requested = false; // guarded by change_mutex
std::atomic<bool> flash_scene_active{ false };
std::atomic<bool> flash_outside_data_mask{ false };
std::atomic<int> drawn_flash_phase{ -1 };
std::atomic<std::int64_t> requested_flash_half_period{ -1 };
// The last working set render found no frame to draw into
std::atomic<bool> frame_unavailable{ false };
// Frames being drawn (render() between its scene lock and its end)
std::atomic<int> frames_in_progress{ 0 };
struct FrameInProgress
{
    FrameInProgress() { frames_in_progress.fetch_add(1); }
    ~FrameInProgress() { frames_in_progress.fetch_sub(1); }
};
struct SceneKey
{
    const void *working_set = nullptr;
    std::uint16_t data_mask = 0xFFFF;
    std::uint16_t soft_key_mask = 0xFFFF;
    std::size_t object_count = 0;
    std::uint32_t frame_generation = 0;
    bool valid = false;
};
SceneKey last_scene;
std::vector<lcd_panel::Rect> last_partial_rects;
std::atomic_bool terminal_menu_open{ false };
vt_scene_renderer::TerminalSettings terminal_settings;
// Copy for readers on the CAN path: scene_mutex is held for a whole frame, and
// the VT server reads these settings for nearly every reply.
std::mutex published_settings_mutex;
vt_scene_renderer::TerminalSettings published_settings;

void publish_terminal_settings()
{
    std::lock_guard<std::mutex> lock(published_settings_mutex);
    published_settings = terminal_settings;
}
std::atomic<vt_scene_renderer::TerminalAction> terminal_page{ vt_scene_renderer::TerminalAction::ShowMachines };
ui_text::Text terminal_notice;
std::size_t aux_function_page = 0;
std::size_t aux_input_page = 0;

struct InputEditorState
{
    bool open = false;
    vt_scene_renderer::InputEditorKind kind = vt_scene_renderer::InputEditorKind::None;
    std::uint16_t object_id = NULL_OBJECT_ID;
    text_edit::Buffer text; ///< Value with cursor (Number and Text)
    std::size_t maximum_length = 32;
    std::vector<vt_scene_renderer::EditorListItem> list_items;
    std::uint16_t selected_index = 0;
    vt_scene_renderer::EditorTextEncoding text_encoding = vt_scene_renderer::EditorTextEncoding::ISO8859_1;
    std::uint64_t working_set_name = 0; ///< Owner of the edited object
    text_keyboard::State keyboard;      ///< Page and Shift of the text keyboard
    input_validation::Rules validation; ///< Input (Extended) Attributes of the edited Input String
    bool local = false;                 ///< A field of the terminal's own menu
    std::string title;                  ///< Title of a local editor
};

std::mutex input_editor_mutex;
InputEditorState input_editor;

// Edit field of the Number and Text editors, in UI-area coordinates (see
// render_input_editor: panel at 54/24, 916 wide).
constexpr int EDITOR_FIELD_X = 54 + 24;
constexpr int EDITOR_FIELD_Y = 24 + 74;
constexpr int EDITOR_FIELD_WIDTH = 916 - 48;
constexpr int EDITOR_FIELD_HEIGHT = 64;
constexpr int EDITOR_TEXT_X = EDITOR_FIELD_X + 16;
constexpr int EDITOR_CELL_WIDTH = 18;
constexpr int EDITOR_CELL_HEIGHT = 21;
constexpr std::size_t EDITOR_COLUMNS = (EDITOR_FIELD_WIDTH - 32) / EDITOR_CELL_WIDTH;

// User-Layout screen (ISO 11783-6 4.7), guarded by scene_mutex. In edit mode
// every Window Cell and Key Cell is a touch target that opens the picker, a
// VT-proprietary list of the objects that fit the cell (4.7.4, 4.7.9).
struct UserLayoutCandidate
{
    user_layout::Entry entry;
    std::string label;
};
struct UserLayoutPicker
{
    bool open = false;
    user_layout::Kind kind = user_layout::Kind::Window;
    int cell = 0;
    std::size_t page = 0;
    std::vector<UserLayoutCandidate> candidates; ///< As listed by the last render
};
constexpr std::size_t USER_LAYOUT_PICKER_PAGE_SIZE = 14;
bool user_layout_editing = false;
UserLayoutPicker user_layout_picker;
std::atomic_bool user_layout_picker_open{ false };

void close_user_layout_picker()
{
    user_layout_picker = {};
    user_layout_picker_open.store(false, std::memory_order_relaxed);
}

struct VTLayout
{
    int data_mask_size;
    mask_layout::SoftKeySize soft_key_size;
    int working_set_bar_width;
    int working_set_slot_height;
    int working_set_gap;
    int soft_key_designator_size;
    int soft_key_width;
    int soft_key_height;
    int content_width;
    int scale_numerator;
    int scale_denominator;
    int screen_x;
    int screen_height; ///< Of the data mask and soft keys on the LCD
    bool unscaled;
    int data_mask_x;
    int soft_key_x;
};

VTLayout current_layout()
{
    const int data_mask_size = mask_layout::valid_data_mask_size(terminal_settings.data_mask_size, board::LCD_HEIGHT);
    const auto soft_key_size = terminal_settings.soft_key_size;
    const int soft_key_designator_size = mask_layout::soft_key_designator_size(data_mask_size, soft_key_size);
    // The data mask fills the full LCD height, or is drawn 1:1 in the top
    // right corner.
    const int displayed_height = mask_layout::displayed_mask_height(data_mask_size, board::LCD_HEIGHT, terminal_settings.unscaled_mask);
    const int scale_gcd = std::gcd(displayed_height, data_mask_size);
    const int scale_numerator = displayed_height / scale_gcd;
    const int scale_denominator = data_mask_size / scale_gcd;
    const int working_set_gap = data_mask_size / 120;
    const int soft_key_height = mask_layout::soft_key_cell_size(data_mask_size);
    const int soft_key_width = soft_key_height;
    const int fixed_width = working_set_gap + data_mask_size + SOFT_KEY_COLUMNS * soft_key_width;
    // The selector has the size of a soft key; narrowed where the LCD is too
    // short for it to fit next to the MENU strip. The same in both scales, so
    // switching the scale moves nothing within the VT area.
    const int maximum_content_width = (board::LCD_WIDTH - MENU_STRIP_WIDTH) * data_mask_size / board::LCD_HEIGHT;
    const int working_set_bar_width = std::min(soft_key_width, maximum_content_width - fixed_width);
    const int working_set_slot_height = working_set_bar_width;
    const int data_mask_x = VT_ORIGIN_X + working_set_bar_width + working_set_gap;
    const int soft_key_x = data_mask_x + data_mask_size;
    const int content_width = soft_key_x + SOFT_KEY_COLUMNS * soft_key_width;
    const int scaled_width = content_width * scale_numerator / scale_denominator;
    const int screen_x = std::max(0, board::LCD_WIDTH - scaled_width);
    return {
        .data_mask_size = data_mask_size,
        .soft_key_size = soft_key_size,
        .working_set_bar_width = working_set_bar_width,
        .working_set_slot_height = working_set_slot_height,
        .working_set_gap = working_set_gap,
        .soft_key_designator_size = soft_key_designator_size,
        .soft_key_width = soft_key_width,
        .soft_key_height = soft_key_height,
        .content_width = content_width,
        .scale_numerator = scale_numerator,
        .scale_denominator = scale_denominator,
        .screen_x = screen_x,
        .screen_height = displayed_height,
        .unscaled = displayed_height < board::LCD_HEIGHT,
        .data_mask_x = data_mask_x,
        .soft_key_x = soft_key_x,
    };
}

int screen_x(int logical_x)
{
    const auto layout = current_layout();
    return layout.screen_x + logical_x * layout.scale_numerator / layout.scale_denominator;
}

int screen_y(int logical_y)
{
    const auto layout = current_layout();
    return logical_y * layout.scale_numerator / layout.scale_denominator;
}

int screen_width(int logical_x, int logical_width)
{
    return screen_x(logical_x + logical_width) - screen_x(logical_x);
}

int screen_height(int logical_y, int logical_height)
{
    return screen_y(logical_y + logical_height) - screen_y(logical_y);
}

void set_logical_clip(int x, int y, int width, int height)
{
    lcd_panel::set_clip_rect(screen_x(x), screen_y(y), screen_width(x, width), screen_height(y, height));
}

#if ISOVT_ENABLE_AGISOSTACK
using ObjectTree = std::map<std::uint16_t, std::shared_ptr<isobus::VTObject>>;

std::uint64_t working_set_name(const std::shared_ptr<isobus::VirtualTerminalServerManagedWorkingSet> &working_set)
{
    const auto control_function = working_set ? working_set->get_control_function() : nullptr;
    return control_function ? control_function->get_NAME().get_full_name() : 0;
}

struct RenderContext
{
    const std::shared_ptr<isobus::VirtualTerminalServerManagedWorkingSet> &working_set;
    const ObjectTree &object_tree;
    std::uint16_t data_mask_id; ///< Parent of Buttons and Keys: Data Mask, Window Mask or Key Group
    std::vector<ScreenRect> &targets;
    // On the User-Layout screen and in external objects several working sets
    // are shown, so every touch target names its working set.
    bool user_layout = false;
    // Touch targets are cut to the containers around them (VT coordinates,
    // right and bottom exclusive). Separate from the LCD clip, which a partial
    // redraw narrows to the changed area.
    int target_clip_left = std::numeric_limits<int>::min();
    int target_clip_top = std::numeric_limits<int>::min();
    int target_clip_right = std::numeric_limits<int>::max();
    int target_clip_bottom = std::numeric_limits<int>::max();
    // Whether the working set has non-opaque colours; -1 until first needed
    int has_alpha = -1;
};

// The Button or Key the operator holds. The object ID alone is ambiguous when
// several working sets are shown, so the owning working set must match too.
bool is_pressed(const RenderContext &context, std::uint16_t object_id)
{
    if (pressed_object_id.load() != object_id)
    {
        return false;
    }
    const std::uint64_t owner = pressed_working_set_name.load();
    return (owner == 0) ? !context.user_layout : (owner == working_set_name(context.working_set));
}

std::uint16_t to_rgb565(const isobus::VTColourVector &colour)
{
    const auto clamp = [](float value, int maximum) {
        if (value <= 0.0F)
        {
            return 0;
        }
        if (value >= 1.0F)
        {
            return maximum;
        }
        return static_cast<int>(value * maximum + 0.5F);
    };

    const auto red = static_cast<std::uint16_t>(clamp(colour.r, 31));
    const auto green = static_cast<std::uint16_t>(clamp(colour.g, 63));
    const auto blue = static_cast<std::uint16_t>(clamp(colour.b, 31));
    return static_cast<std::uint16_t>((red << 11U) | (green << 5U) | blue);
}

// What colour() returns while an object is drawn into a layer (4.6.13, see
// draw_blended()). Only the render task uses these, with scene_mutex held.
enum class AlphaPass
{
    None, ///< Not in a layer: the colour, as if it were opaque
    Colour, ///< The colour weighted by its alpha
    Transmittance, ///< The share of the background it lets through
};
AlphaPass alpha_pass = AlphaPass::None;
bool alpha_colour_used = false; ///< A non-opaque colour was used in this layer

// Text blends with the background of its own object, so with non-opaque
// colours the two are drawn one after the other, each in its own layer.
enum class PaintPart
{
    All,
    Background,
    Foreground,
};
PaintPart paint_part = PaintPart::All;

std::uint8_t to_byte(float value)
{
    return static_cast<std::uint8_t>(std::clamp(value, 0.0F, 1.0F) * 255.0F + 0.5F);
}

// shift makes red, green and blue lighter or darker (steps of 1/255)
std::uint16_t colour(RenderContext &context, std::uint8_t index, int shift = 0)
{
    auto entry = context.working_set->get_colour(index);
    if (shift != 0)
    {
        const float step = static_cast<float>(shift) / 255.0F;
        entry.r = std::clamp(entry.r + step, 0.0F, 1.0F);
        entry.g = std::clamp(entry.g + step, 0.0F, 1.0F);
        entry.b = std::clamp(entry.b + step, 0.0F, 1.0F);
    }
    if (alpha_pass == AlphaPass::None)
    {
        return to_rgb565(entry);
    }
    const std::uint8_t alpha = to_byte(entry.a);
    alpha_colour_used = alpha_colour_used || (alpha != 255U);
    return (alpha_pass == AlphaPass::Transmittance) ?
               alpha_layer::transmittance(alpha) :
               alpha_layer::weighted(to_byte(entry.r), to_byte(entry.g), to_byte(entry.b), alpha);
}

// An opaque colour that is not from the palette
std::uint16_t fixed_colour(std::uint16_t value)
{
    return (alpha_pass == AlphaPass::Transmittance) ? alpha_layer::transmittance(255U) : value;
}

// Alpha of a colour, 0 (transparent) to 255 (opaque). Draw VT Object stores
// colour numbers in the canvas, so it draws every colour opaque; the canvas
// is blended when the Graphics Context is shown.
std::uint8_t colour_alpha(RenderContext &context, std::uint8_t index)
{
    return static_drawing ? 255U : to_byte(context.working_set->get_colour(index).a);
}

// The colour as it shows over an area of one colour
std::uint16_t colour_over(RenderContext &context, std::uint8_t index, std::uint16_t background)
{
    const std::uint8_t alpha = colour_alpha(context, index);
    if (alpha == 255U)
    {
        return colour(context, index);
    }
    const auto entry = context.working_set->get_colour(index);
    return alpha_layer::composite(background,
                                  alpha_layer::weighted(to_byte(entry.r), to_byte(entry.g), to_byte(entry.b), alpha),
                                  alpha_layer::transmittance(alpha));
}

bool has_alpha_colours(RenderContext &context)
{
    if (context.has_alpha < 0)
    {
        context.has_alpha = 0;
        for (int index = 0; (index < 256) && (context.has_alpha == 0); ++index)
        {
            context.has_alpha = (to_byte(context.working_set->get_colour(static_cast<std::uint8_t>(index)).a) != 255U) ? 1 : 0;
        }
    }
    return context.has_alpha != 0;
}

std::uint16_t contrasting_text_colour(std::uint16_t background)
{
    if (alpha_pass == AlphaPass::Transmittance)
    {
        return fixed_colour(0x0000);
    }
    const std::uint16_t red = (background >> 11U) & 0x1FU;
    const std::uint16_t green = (background >> 5U) & 0x3FU;
    const std::uint16_t blue = background & 0x1FU;
    const std::uint16_t brightness = static_cast<std::uint16_t>(red * 2U + green + blue * 2U);
    return brightness > 110U ? 0x0000 : 0xFFFF;
}

// Scales each RGB565 channel by numerator / denominator, saturating at full.
std::uint16_t scale_colour(std::uint16_t colour_value, unsigned numerator, unsigned denominator)
{
    const auto channel = [numerator, denominator](std::uint16_t value, std::uint16_t maximum) {
        return static_cast<std::uint16_t>(std::min<unsigned>(maximum, (value * numerator) / denominator));
    };
    const std::uint16_t red = channel((colour_value >> 11U) & 0x1FU, 0x1FU);
    const std::uint16_t green = channel((colour_value >> 5U) & 0x3FU, 0x3FU);
    const std::uint16_t blue = channel(colour_value & 0x1FU, 0x1FU);
    return static_cast<std::uint16_t>((red << 11U) | (green << 5U) | blue);
}

// Mixes an RGB565 colour with white (towards = 0xFFFF) or black (0x0000).
std::uint16_t mix_colour(std::uint16_t colour_value, std::uint16_t towards, unsigned percent)
{
    const auto channel = [percent](std::uint16_t from, std::uint16_t to) {
        return static_cast<std::uint16_t>((from * (100U - percent) + to * percent) / 100U);
    };
    const std::uint16_t red = channel((colour_value >> 11U) & 0x1FU, (towards >> 11U) & 0x1FU);
    const std::uint16_t green = channel((colour_value >> 5U) & 0x3FU, (towards >> 5U) & 0x3FU);
    const std::uint16_t blue = channel(colour_value & 0x1FU, towards & 0x1FU);
    return static_cast<std::uint16_t>((red << 11U) | (green << 5U) | blue);
}

std::shared_ptr<isobus::VTObject> find_object(const ObjectTree &tree, std::uint16_t object_id)
{
    const auto iterator = tree.find(object_id);
    return iterator == tree.end() ? nullptr : iterator->second;
}

std::shared_ptr<isobus::VTObject> resolve_object_pointer_chain(
    const ObjectTree &tree,
    std::shared_ptr<isobus::VTObject> object)
{
    constexpr std::uint8_t MAX_POINTER_DEPTH = 16;
    for (std::uint8_t depth = 0;
         object && (object->get_object_type() == isobus::VirtualTerminalObjectType::ObjectPointer) &&
         (depth < MAX_POINTER_DEPTH);
         ++depth)
    {
        object = find_object(tree, std::static_pointer_cast<isobus::ObjectPointer>(object)->get_value());
    }
    return object;
}

std::uint16_t colour_attribute(RenderContext &context,
                               const std::shared_ptr<isobus::VTObject> &object,
                               std::uint8_t attribute_id,
                               std::uint16_t fallback)
{
    std::uint32_t raw_value = 0;
    if ((object != nullptr) && object->get_attribute(attribute_id, raw_value))
    {
        return colour(context, static_cast<std::uint8_t>(raw_value));
    }
    return fallback;
}

int numeric_attribute(const std::shared_ptr<isobus::VTObject> &object, std::uint8_t attribute_id, int fallback,
                      int maximum = 8)
{
    std::uint32_t raw_value = 0;
    if (object && object->get_attribute(attribute_id, raw_value))
    {
        return std::clamp(static_cast<int>(raw_value), 0, maximum);
    }
    return fallback;
}

std::uint16_t line_colour(RenderContext &context, std::uint16_t line_attributes_id, std::uint16_t fallback)
{
    const auto attributes = find_object(context.object_tree, line_attributes_id);
    return colour_attribute(context,
                            attributes,
                            static_cast<std::uint8_t>(isobus::LineAttributes::AttributeName::LineColour),
                            fallback);
}

// The full pen width (a byte) for every shape: AEF UT 13_1 data mask 2 uses 10
// for an Output Line, IVA 34863-34865 use 20 for rectangle, ellipse and polygon
int line_width(RenderContext &context, std::uint16_t line_attributes_id, int maximum = 255)
{
    const auto attributes = find_object(context.object_tree, line_attributes_id);
    return numeric_attribute(attributes,
                             static_cast<std::uint8_t>(isobus::LineAttributes::AttributeName::LineWidth),
                             1,
                             maximum);
}

std::uint16_t line_art_pattern(RenderContext &context, std::uint16_t line_attributes_id)
{
    const auto attributes = find_object(context.object_tree, line_attributes_id);
    if ((attributes == nullptr) ||
        (attributes->get_object_type() != isobus::VirtualTerminalObjectType::LineAttributes))
    {
        return 0xFFFF;
    }
    return std::static_pointer_cast<isobus::LineAttributes>(attributes)->get_line_art_bit_pattern();
}

bool fill_colour(RenderContext &context,
                 std::uint16_t fill_attributes_id,
                 std::uint16_t line_colour_value,
                 std::uint16_t fallback,
                 std::uint16_t &result)
{
    // ISO 11783-6: Fill Attributes NULL (0xFFFF) means no fill, only the
    // outline is drawn. Filling with the fallback colour covered the input
    // fields of the AEF test pool with black frames.
    (void)fallback;
    const auto attributes = find_object(context.object_tree, fill_attributes_id);
    if ((attributes == nullptr) || (attributes->get_object_type() != isobus::VirtualTerminalObjectType::FillAttributes))
    {
        return false;
    }

    const auto fill = std::static_pointer_cast<isobus::FillAttributes>(attributes);
    switch (fill->get_type())
    {
        case isobus::FillAttributes::FillType::NoFill:
            return false;
        case isobus::FillAttributes::FillType::FillWithLineColor:
            result = line_colour_value;
            return true;
        case isobus::FillAttributes::FillType::FillWithSpecifiedColorInFillColorAttribute:
        case isobus::FillAttributes::FillType::FillWithPatternGivenByFillPatternAttribute:
            result = colour_attribute(context,
                                      fill,
                                      static_cast<std::uint8_t>(isobus::FillAttributes::AttributeName::FillColour),
                                      fallback);
            return true;
    }
    return false;
}

// Fill Type 3 (ISO 11783-6 B.14.5, Table B.56): the Picture Graphic named by
// Fill Pattern, tiled from the top-left corner of the object at its raw
// size. Without a valid pattern the fill colour is used.
std::shared_ptr<isobus::PictureGraphic> fill_pattern(RenderContext &context, std::uint16_t fill_attributes_id)
{
    const auto attributes = find_object(context.object_tree, fill_attributes_id);
    if ((attributes == nullptr) || (attributes->get_object_type() != isobus::VirtualTerminalObjectType::FillAttributes))
    {
        return nullptr;
    }
    const auto fill = std::static_pointer_cast<isobus::FillAttributes>(attributes);
    if (fill->get_type() != isobus::FillAttributes::FillType::FillWithPatternGivenByFillPatternAttribute)
    {
        return nullptr;
    }
    const auto pattern = find_object(context.object_tree, fill->get_fill_pattern());
    if ((pattern == nullptr) || (pattern->get_object_type() != isobus::VirtualTerminalObjectType::PictureGraphic))
    {
        return nullptr;
    }
    const auto picture = std::static_pointer_cast<isobus::PictureGraphic>(pattern);
    const int width = picture->get_actual_width();
    const int height = picture->get_actual_height();
    if ((width <= 0) || (height <= 0) || (picture->get_raw_data().size() < static_cast<std::size_t>(width * height)))
    {
        return nullptr;
    }
    return picture;
}

// Colour of the pattern at a pixel of the object, or -1 where the pattern is
// transparent (Picture Graphic option bit 0)
std::int32_t pattern_pixel(RenderContext &context, isobus::PictureGraphic &pattern, int column, int row)
{
    const int width = pattern.get_actual_width();
    const int height = pattern.get_actual_height();
    const int px = ((column % width) + width) % width;
    const int py = ((row % height) + height) % height;
    const std::uint8_t index = pattern.get_raw_data()[static_cast<std::size_t>(py * width + px)];
    if (pattern.get_option(isobus::PictureGraphic::Options::Transparent) && (index == pattern.get_transparency_colour()))
    {
        return -1;
    }
    return colour(context, index);
}

// Fills `length` pixels of row `row` of an object at (x, y), starting at
// column `column`, with the pattern
void fill_pattern_span(RenderContext &context, isobus::PictureGraphic &pattern, int x, int y, int column, int row, int length)
{
    int run_start = column;
    std::int32_t run_colour = -1;
    for (int current = column; current <= column + length; ++current)
    {
        const std::int32_t pixel_colour = (current < column + length) ? pattern_pixel(context, pattern, current, row) : -1;
        if (pixel_colour != run_colour)
        {
            if (run_colour >= 0)
            {
                lcd_panel::fill_rect(x + run_start, y + row, current - run_start, 1, static_cast<std::uint16_t>(run_colour));
            }
            run_start = current;
            run_colour = pixel_colour;
        }
    }
}

struct FontRenderInfo
{
    int width = 6;
    int height = 8;
    std::uint16_t colour = 0x0000;
    bool bold = false;
    bool underlined = false;
    bool crossed_out = false;
    bool italic = false;
    // Style bit 7: Roboto with its own advance per character, height in VT pixels
    bool proportional = false;
    std::uint8_t style = 0; ///< Font style bitfield (Table B.46), for inverted and flashing
    lcd_panel::TextEncoding encoding = lcd_panel::TextEncoding::ISO8859_1;
};

// Character cell width of a font. A proportional font (style bit 7) has no
// fixed width; its cell is two thirds of its height, like 8x12 and 16x24.
int font_cell_width(const isobus::FontAttributes &font)
{
    if (font.get_style(isobus::FontAttributes::FontStyleBits::ProportionalFontRendering))
    {
        return std::max(1, (2 * static_cast<int>(font.get_font_height_pixels()) + 1) / 3);
    }
    return std::max(1, static_cast<int>(font.get_font_width_pixels()));
}

// Size, style and code page of a Font Attributes object; the colour is left to
// the caller.
FontRenderInfo font_shape(const isobus::FontAttributes &font)
{
    FontRenderInfo result;
    result.height = std::max(1, static_cast<int>(font.get_font_height_pixels()));
    result.width = font_cell_width(font);
    result.bold = font.get_style(isobus::FontAttributes::FontStyleBits::Bold);
    result.underlined = font.get_style(isobus::FontAttributes::FontStyleBits::Underlined);
    result.crossed_out = font.get_style(isobus::FontAttributes::FontStyleBits::CrossedOut);
    result.italic = font.get_style(isobus::FontAttributes::FontStyleBits::Italic);
    result.proportional = font.get_style(isobus::FontAttributes::FontStyleBits::ProportionalFontRendering);
    result.style = font.get_style();
    switch (font.get_type())
    {
        case isobus::FontAttributes::FontType::ISO8859_15:
            result.encoding = lcd_panel::TextEncoding::ISO8859_15;
            break;
        case isobus::FontAttributes::FontType::ISO8859_2:
            result.encoding = lcd_panel::TextEncoding::ISO8859_2;
            break;
        case isobus::FontAttributes::FontType::ISO8859_4:
            result.encoding = lcd_panel::TextEncoding::ISO8859_4;
            break;
        case isobus::FontAttributes::FontType::ISO8859_5:
            result.encoding = lcd_panel::TextEncoding::ISO8859_5;
            break;
        case isobus::FontAttributes::FontType::ISO8859_7:
            result.encoding = lcd_panel::TextEncoding::ISO8859_7;
            break;
        default:
            result.encoding = lcd_panel::TextEncoding::ISO8859_1;
            break;
    }
    return result;
}

FontRenderInfo font_info(RenderContext &context,
                         int object_height,
                         std::uint16_t font_attributes_id,
                         std::uint16_t fallback_colour)
{
    // The font keeps its size in a smaller object: draw_textual_object() clips
    // the text pixel-wise to the object (AEF UT 11_1 output string clipping).
    (void)object_height;
    FontRenderInfo result;
    result.height = 8;
    result.width = 6;
    result.colour = fallback_colour;

    const auto attributes = find_object(context.object_tree, font_attributes_id);
    if ((attributes == nullptr) || (attributes->get_object_type() != isobus::VirtualTerminalObjectType::FontAttributes))
    {
        return result;
    }

    const auto font = std::static_pointer_cast<isobus::FontAttributes>(attributes);
    result = font_shape(*font);
    result.colour = colour(context, font->get_colour());
    return result;
}

// Proprietary width of a Button's border area in VT pixels. The 4 px match the
// ISO-Designer preview, where a 72 x 72 child fills the face of an 80 x 80 Button.
constexpr int BUTTON_BORDER_WIDTH = 4;

void draw_outline(int x, int y, int width, int height, std::uint16_t colour_value,
                  int thickness = 2, std::uint8_t suppressed_edges = 0)
{
    if ((width <= 0) || (height <= 0) || (thickness <= 0))
    {
        return;
    }
    const int edge = std::min({ thickness, width, height });
    // ISO OutputRectangle LineSuppression: top, right, bottom, left.
    if ((suppressed_edges & 0x01U) == 0U)
        lcd_panel::fill_rect(x, y, width, edge, colour_value);
    if ((suppressed_edges & 0x04U) == 0U)
        lcd_panel::fill_rect(x, y + height - edge, width, edge, colour_value);
    if ((suppressed_edges & 0x08U) == 0U)
        lcd_panel::fill_rect(x, y, edge, height, colour_value);
    if ((suppressed_edges & 0x02U) == 0U)
        lcd_panel::fill_rect(x + width - edge, y, edge, height, colour_value);
}

template <typename String>
String clipped_text(const String &text, int width, int character_width)
{
    if ((width <= 0) || (character_width <= 0))
    {
        return {};
    }
    // Keep a partly visible last character; the caller clips it pixel-wise.
    const std::size_t capacity = static_cast<std::size_t>((width + character_width - 1) / character_width);
    return text.substr(0, capacity);
}

// Button border as in the Pool Maker preview: the outer 2 VT pixels lit from the
// top left, the inner ones in the border colour. Light and shadow are the border
// colour 40 of 255 lighter and darker, so black has no shadow and white no light.
// The bottom left and top right corners belong to the bottom and right edges.
// Sunken (held or latched) swaps light and shadow.
constexpr int BUTTON_BORDER_LIT_WIDTH = 2;
constexpr int BUTTON_BORDER_SHADE = 40;

void draw_button_border(RenderContext &context, int x, int y, int width, int height, int border,
                        std::uint8_t colour_index, bool sunken)
{
    const std::uint16_t plain = colour(context, colour_index);
    const std::uint16_t top_left = colour(context, colour_index, sunken ? -BUTTON_BORDER_SHADE : BUTTON_BORDER_SHADE);
    const std::uint16_t bottom_right = colour(context, colour_index, sunken ? BUTTON_BORDER_SHADE : -BUTTON_BORDER_SHADE);
    const std::uint8_t alpha = colour_alpha(context, colour_index);
    for (int ring = 0; ring < border; ++ring)
    {
        const bool lit = ring < BUTTON_BORDER_LIT_WIDTH;
        const int left = x + ring;
        const int top = y + ring;
        const int ring_width = width - (2 * ring);
        const int ring_height = height - (2 * ring);
        // The four sides don't overlap: a non-opaque border must not blend twice
        lcd_panel::blend_rect(left, top, ring_width - 1, 1, lit ? top_left : plain, alpha);
        lcd_panel::blend_rect(left, top + 1, 1, ring_height - 2, lit ? top_left : plain, alpha);
        lcd_panel::blend_rect(left, top + ring_height - 1, ring_width, 1, lit ? bottom_right : plain, alpha);
        lcd_panel::blend_rect(left + ring_width - 1, top, 1, ring_height - 1, lit ? bottom_right : plain, alpha);
    }
}

// Proprietary 3D look of held Keys in VT pixels: a bevel lit from the top
// left. Raised: light top and left edges, dark bottom and right edges. Sunken:
// the other way round, and the content moves right and down (also that of a held
// or latched Button). Light doubles and dark halves the base colour, so the hue
// stays (navy gets blue and dark navy); a base without a bright channel (black or
// nearly) is mixed with white instead.
constexpr int BEVEL_WIDTH = 3;
constexpr int BEVEL_OFFSET_WHEN_SUNKEN = 2;

void draw_bevel(int x, int y, int width, int height, std::uint16_t base, bool sunken)
{
    const int edge = std::min({ BEVEL_WIDTH, width / 2, height / 2 });
    if (edge <= 0)
    {
        return;
    }
    std::uint16_t light = scale_colour(base, 2U, 1U);
    if (contrasting_text_colour(light) == 0xFFFF)
    {
        light = mix_colour(base, 0xFFFF, 50U);
    }
    const std::uint16_t dark = scale_colour(base, 1U, 2U);
    const std::uint16_t top_left = sunken ? dark : light;
    const std::uint16_t bottom_right = sunken ? light : dark;
    for (int step = 0; step < edge; ++step)
    {
        // One ring per step, so the corners meet diagonally
        lcd_panel::fill_rect(x + step, y + step, width - (2 * step), 1, top_left);
        lcd_panel::fill_rect(x + step, y + step + 1, 1, height - (2 * step) - 1, top_left);
        lcd_panel::fill_rect(x + step + 1, y + height - 1 - step, width - (2 * step) - 1, 1, bottom_right);
        lcd_panel::fill_rect(x + width - 1 - step, y + step + 1, 1, height - (2 * step) - 2, bottom_right);
    }
}

// Non-printing characters (ISO 11783-6 4.6.19.6, scissors in Annex K): BS and
// the other C0 controls, DEL and the C1 controls. They are not drawn and take
// no space, so justification and wrapping ignore them. CR and LF stay: they end
// a line. WideStrings also drop the Unicode format controls this renderer does
// not support (zero width space and joiners, direction marks and embeddings,
// word joiner, BOM), which 4.6.19 asks not to take space either.
constexpr bool is_non_printing(std::uint32_t character)
{
    if ((character == '\r') || (character == '\n'))
    {
        return false;
    }
    return (character < 0x20U) ||
           ((character >= 0x7FU) && (character <= 0x9FU)) ||
           ((character >= 0x200BU) && (character <= 0x200FU)) ||
           ((character >= 0x2028U) && (character <= 0x202EU)) ||
           ((character >= 0x2060U) && (character <= 0x2064U)) ||
           (character == 0xFEFFU);
}

template <typename Character>
constexpr std::uint32_t character_code(Character character)
{
    return static_cast<std::uint32_t>(static_cast<std::make_unsigned_t<Character>>(character));
}

template <typename String>
String without_non_printing(String text)
{
    text.erase(std::remove_if(text.begin(),
                              text.end(),
                              [](typename String::value_type character) {
                                  return is_non_printing(character_code(character));
                              }),
               text.end());
    return text;
}

template <typename String>
std::vector<String> split_text_lines(const String &raw_text)
{
    const String text = without_non_printing(raw_text);
    std::vector<String> lines(1);
    for (std::size_t index = 0; index < text.size(); ++index)
    {
        const auto character = text[index];
        if ((character == '\r') || (character == '\n'))
        {
            // CR, LF and CR LF are one line break each; LF CR are two
            // (AEF UT 11_1 data mask 3d expects a blank row from LF CR)
            if ((character == '\r') && ((index + 1) < text.size()) && (text[index + 1] == '\n'))
            {
                ++index;
            }
            lines.emplace_back();
        }
        else
        {
            lines.back().push_back(character);
        }
    }
    return lines;
}

// Soft hyphen of the ISO 8859 fonts: invisible, a break point whenever auto
// wrap is on (4.6.19.5, independent of wrap on hyphen), and drawn as '-' only
// where the line breaks there.
// U+00AD in UTF-16 text, 0xAD in all ISO 8859 code pages of ISO 11783-6.
template <typename String>
constexpr typename String::value_type SOFT_HYPHEN = static_cast<typename String::value_type>(0xAD);

template <typename String>
String without_soft_hyphens(String line)
{
    line.erase(std::remove(line.begin(), line.end(), SOFT_HYPHEN<String>), line.end());
    return line;
}

// Auto wrap (4.6.19.5): breaks at spaces and soft hyphens, after hyphens only
// with wrap on hyphen, and inside a word only where a row has no break point. Spaces at a break are dropped; leading spaces at the start of
// the text or after a line break of the text stay (AEF UT 11_1 data mask 3).
// capacity is the row width in the unit of measure(character): characters for
// fixed fonts (every character 1), VT pixels for proportional fonts. A row
// always takes at least one character.
template <typename String, typename Measure>
std::vector<String> wrap_text_lines(const String &text,
                                    float capacity,
                                    bool auto_wrap,
                                    bool wrap_on_hyphen,
                                    Measure measure)
{
    auto source_lines = split_text_lines(text);
    if (!auto_wrap || (capacity <= 0.0F))
    {
        for (auto &line : source_lines)
        {
            line = without_soft_hyphens(line);
        }
        return source_lines;
    }

    std::vector<String> result;
    for (const auto &source : source_lines)
    {
        std::size_t offset = 0;
        bool first = true;
        while (first || (offset < source.size()))
        {
            if (!first)
            {
                while ((offset < source.size()) && (source[offset] == ' '))
                {
                    ++offset;
                }
                if (offset >= source.size())
                {
                    break;
                }
            }
            first = false;

            // Scan as far as the visible characters fit and remember the last break point
            float width = 0.0F;
            std::size_t index = offset;
            std::size_t break_end = String::npos; // end of the line's text
            std::size_t break_next = 0; // where the next line starts
            bool break_at_soft_hyphen = false;
            while (index < source.size())
            {
                const auto character = source[index];
                if (character == ' ')
                {
                    break_end = index;
                    break_next = index;
                    break_at_soft_hyphen = false;
                }
                else if (character == SOFT_HYPHEN<String>)
                {
                    if ((width + measure('-')) <= capacity)
                    {
                        break_end = index;
                        break_next = index + 1;
                        break_at_soft_hyphen = true;
                    }
                    ++index;
                    continue;
                }
                const float character_width = measure(character);
                if (((width + character_width) > capacity) && (width > 0.0F))
                {
                    break;
                }
                width += character_width;
                ++index;
                if ((character == '-') && wrap_on_hyphen)
                {
                    break_end = index;
                    break_next = index;
                    break_at_soft_hyphen = false;
                }
            }

            if (index >= source.size())
            {
                result.push_back(without_soft_hyphens(source.substr(offset)));
                break;
            }
            String line;
            if ((break_end != String::npos) && (break_end > offset))
            {
                line = without_soft_hyphens(source.substr(offset, break_end - offset));
                if (break_at_soft_hyphen)
                {
                    line.push_back('-');
                }
                offset = break_next;
            }
            else
            {
                // No break point in a full row: split the word
                line = without_soft_hyphens(source.substr(offset, index - offset));
                offset = index;
            }
            while (!line.empty() && (line.back() == ' '))
            {
                line.pop_back();
            }
            result.push_back(std::move(line));
        }
    }
    return result.empty() ? std::vector<String>{ String() } : result;
}

std::uint8_t unicode_to_iso8859_2(std::uint16_t value)
{
    if (value < 0x80U)
    {
        return static_cast<std::uint8_t>(value);
    }
    switch (value)
    {
        case 0x0104: return 0xA1; // A ogonek
        case 0x0141: return 0xA3; // L stroke
        case 0x015A: return 0xA6; // S acute
        case 0x0179: return 0xAC; // Z acute
        case 0x017B: return 0xAF; // Z dot
        case 0x0105: return 0xB1;
        case 0x0142: return 0xB3;
        case 0x015B: return 0xB6;
        case 0x017A: return 0xBC;
        case 0x017C: return 0xBF;
        case 0x0106: return 0xC6;
        case 0x0118: return 0xCA;
        case 0x0143: return 0xD1;
        case 0x00D3: return 0xD3;
        case 0x0107: return 0xE6;
        case 0x0119: return 0xEA;
        case 0x0144: return 0xF1;
        case 0x00F3: return 0xF3;
        default: return static_cast<std::uint8_t>('?');
    }
}

std::string display_text(const std::string &value, lcd_panel::TextEncoding &encoding)
{
    if ((value.size() < 2) ||
        (static_cast<std::uint8_t>(value[0]) != 0xFFU) ||
        (static_cast<std::uint8_t>(value[1]) != 0xFEU))
    {
        // VT strings have a fixed declared length and may contain padding after
        // their terminator. Do not render those bytes as garbage characters.
        const auto terminator = value.find('\0');
        return value.substr(0, terminator);
    }

    std::string decoded;
    decoded.reserve((value.size() - 2) / 2);
    for (std::size_t index = 2; (index + 1) < value.size(); index += 2)
    {
        const auto codepoint = static_cast<std::uint16_t>(
            static_cast<std::uint8_t>(value[index]) |
            (static_cast<std::uint16_t>(static_cast<std::uint8_t>(value[index + 1])) << 8));
        if (codepoint == 0U)
        {
            break;
        }
        decoded.push_back(static_cast<char>(unicode_to_iso8859_2(codepoint)));
    }
    encoding = lcd_panel::TextEncoding::ISO8859_2;
    return decoded;
}

// Text of a textual object as UTF-16 code units: WideStrings (BOM FF FE) as
// they are, single-byte text through the code page of its font type. Stops at
// the terminator; VT strings may carry padding after it. Characters outside
// the BMP (surrogate pairs) show as one '?'.
std::u16string unicode_text(const std::string &value, lcd_panel::TextEncoding encoding)
{
    std::u16string result;
    if ((value.size() >= 2) &&
        (static_cast<std::uint8_t>(value[0]) == 0xFFU) &&
        (static_cast<std::uint8_t>(value[1]) == 0xFEU))
    {
        result.reserve((value.size() - 2) / 2);
        for (std::size_t index = 2; (index + 1) < value.size(); index += 2)
        {
            const auto unit = static_cast<char16_t>(
                static_cast<std::uint8_t>(value[index]) |
                (static_cast<std::uint16_t>(static_cast<std::uint8_t>(value[index + 1])) << 8));
            if (unit == 0)
            {
                break;
            }
            if (((unit >= 0xDC00) && (unit <= 0xDFFF)) || is_non_printing(unit))
            {
                continue; // a low surrogate's high surrogate already gave the '?'
            }
            result.push_back(((unit >= 0xD800) && (unit <= 0xDBFF)) ? u'?' : unit);
        }
        return result;
    }
    result.reserve(value.size());
    for (const auto character : value)
    {
        if (character == '\0')
        {
            break;
        }
        if (is_non_printing(static_cast<std::uint8_t>(character)))
        {
            continue; // the code pages would show the C1 controls as '?'
        }
        result.push_back(static_cast<char16_t>(
            lcd_panel::decode_iso8859(static_cast<std::uint8_t>(character), encoding)));
    }
    return result;
}

std::string to_utf8(const std::u16string &text)
{
    std::string result;
    result.reserve(text.size());
    for (const auto unit : text)
    {
        const auto codepoint = static_cast<std::uint16_t>(unit);
        if (codepoint < 0x80U)
        {
            result.push_back(static_cast<char>(codepoint));
        }
        else if (codepoint < 0x800U)
        {
            result.push_back(static_cast<char>(0xC0U | (codepoint >> 6)));
            result.push_back(static_cast<char>(0x80U | (codepoint & 0x3FU)));
        }
        else
        {
            result.push_back(static_cast<char>(0xE0U | (codepoint >> 12)));
            result.push_back(static_cast<char>(0x80U | ((codepoint >> 6) & 0x3FU)));
            result.push_back(static_cast<char>(0x80U | (codepoint & 0x3FU)));
        }
    }
    return result;
}

// Notes where a flashing object is shown on the LCD, so the next flash phase
// redraws it. A full render notes every place; a partial render adds objects
// that started to flash.
void note_flashing(const std::shared_ptr<isobus::VTObject> &object, int x, int y)
{
    if (static_drawing)
    {
        return;
    }
    const auto rect = lcd_panel::to_lcd_rect(x, y, object->get_width(), object->get_height());
    if ((rect.width <= 0) || (rect.height <= 0))
    {
        return;
    }
    auto &rects = flash_rects[rect_key(rect_owner, object->get_id())];
    if (recording_object_rects || rects.empty())
    {
        rects.push_back(rect);
    }
}

void draw_textual_object(RenderContext &context,
                         const std::shared_ptr<isobus::VTObject> &object,
                         int x,
                         int y,
                         const std::string &text,
                         std::uint16_t font_attributes_id = NULL_OBJECT_ID,
                         bool transparent = false)
{
    const int width = object->get_width();
    const int height = object->get_height();
    // Pools may contain zero-sized text objects, which show nothing.
    // A CAN thread can resize the object during rendering, so use only these
    // values from here on.
    if ((width <= 0) || (height <= 0))
    {
        return;
    }
    std::uint16_t background = colour(context, object->get_background_color());
    auto font = font_info(context, height, font_attributes_id, contrasting_text_colour(background));
    // Style bits 4-6 (Table B.46): inverted exchanges background and pen colours,
    // transparency staying as it is (footnote c); hidden draws nothing at all.
    if (vt_flash::text_flashes(font.style))
    {
        note_flashing(object, x, y);
    }
    const auto look = vt_flash::text_look(font.style, frame_flash_phase, static_drawing);
    if (look.hidden)
    {
        return;
    }
    if (look.inverted)
    {
        std::swap(background, font.colour);
    }
    if (!transparent && (paint_part != PaintPart::Foreground))
    {
        lcd_panel::fill_rect(x, y, width, height, background);
    }
    if (paint_part == PaintPart::Background)
    {
        return;
    }

    const std::u16string shown_text = unicode_text(text, font.encoding);
    bool auto_wrap = false;
    bool wrap_on_hyphen = false;
    if ((object->get_object_type() == isobus::VirtualTerminalObjectType::InputString) ||
        (object->get_object_type() == isobus::VirtualTerminalObjectType::OutputString))
    {
        const auto string_object = std::static_pointer_cast<isobus::StringVTObject>(object);
        auto_wrap = string_object->get_option(isobus::StringVTObject::Options::AutoWrap);
        wrap_on_hyphen = string_object->get_option(isobus::StringVTObject::Options::WrapOnHyphen);
    }
    // Fixed fonts measure in characters, proportional fonts in VT pixels
    const auto measure = [&font](char16_t character) {
        return font.proportional ? lcd_panel::proportional_advance(static_cast<std::uint16_t>(character), font.height) :
                                   1.0F;
    };
    const auto line_width = [&measure](const std::u16string &line) {
        float sum = 0.0F;
        for (const auto character : line)
        {
            sum += measure(character);
        }
        return sum;
    };
    const float line_capacity = font.proportional ?
                                    static_cast<float>(width) :
                                    static_cast<float>(std::max(1, width / std::max(1, font.width)));
    auto lines = wrap_text_lines(shown_text, line_capacity, auto_wrap, wrap_on_hyphen, measure);
    // Text that doesn't fit is justified like text that fits and then clipped to
    // the object: bottom justification clips the top rows, right justification
    // the start of a line, middle both sides (AEF UT 11_1 data mask 3). Rows and
    // characters past the end are cut early only where the start stays put.
    const auto textual = std::static_pointer_cast<isobus::TextualVTObject>(object);
    const bool top_justified = textual->get_vertical_justification() ==
                               isobus::TextualVTObject::VerticalJustification::PositionTop;
    const bool left_justified = textual->get_horizontal_justification() ==
                                isobus::TextualVTObject::HorizontalJustification::PositionLeft;
    const std::size_t maximum_lines = static_cast<std::size_t>(std::max(1, (height + font.height - 1) / font.height));
    if (top_justified && (lines.size() > maximum_lines))
    {
        lines.resize(maximum_lines);
    }
    if (left_justified)
    {
        for (auto &line : lines)
        {
            if (font.proportional)
            {
                // Keep a partly visible last character; the panel clips it pixel-wise
                float shown = 0.0F;
                std::size_t count = 0;
                while ((count < line.size()) && (shown < static_cast<float>(width)))
                {
                    shown += measure(line[count]);
                    ++count;
                }
                line.resize(count);
            }
            else
            {
                line = clipped_text(line, width, font.width);
            }
        }
    }

    const int text_block_height = static_cast<int>(lines.size()) * font.height;
    int text_y = y;
    if (textual->get_vertical_justification() == isobus::TextualVTObject::VerticalJustification::PositionMiddle)
    {
        text_y += (height - text_block_height) / 2;
    }
    else if (textual->get_vertical_justification() == isobus::TextualVTObject::VerticalJustification::PositionBottom)
    {
        text_y += height - text_block_height;
    }

    const auto outer_clip = lcd_panel::get_clip_rect();
    lcd_panel::intersect_clip_rect(x, y, width, height);
    for (const auto &line : lines)
    {
        // Middle and right justification trim the spaces at both ends of a row
        // before measuring; left justification keeps leading spaces (AEF UT 11_1
        // data mask 3a/3c)
        std::u16string shown_line = line;
        if (!left_justified)
        {
            const auto first_visible = shown_line.find_first_not_of(u' ');
            const auto last_visible = shown_line.find_last_not_of(u' ');
            shown_line = (first_visible == std::u16string::npos) ?
                             std::u16string() :
                             shown_line.substr(first_visible, last_visible - first_visible + 1);
        }
        const int text_width = font.proportional ?
                                   static_cast<int>(std::lround(line_width(shown_line))) :
                                   static_cast<int>(shown_line.size()) * font.width;
        int text_x = x;
        if (textual->get_horizontal_justification() == isobus::TextualVTObject::HorizontalJustification::PositionMiddle)
        {
            text_x += (width - text_width) / 2;
        }
        else if (textual->get_horizontal_justification() == isobus::TextualVTObject::HorizontalJustification::PositionRight)
        {
            text_x += width - text_width;
        }

        if (font.proportional)
        {
            lcd_panel::draw_text_proportional(text_x,
                                              text_y,
                                              font.height,
                                              to_utf8(shown_line).c_str(),
                                              font.colour,
                                              font.bold,
                                              font.underlined,
                                              font.crossed_out,
                                              font.italic);
            text_y += font.height;
            continue;
        }
        lcd_panel::draw_text_sized(text_x,
                                   text_y,
                                   font.width,
                                   font.height,
                                   to_utf8(shown_line).c_str(),
                                   font.colour,
                                   font.bold,
                                   font.underlined,
                                   font.crossed_out,
                                   lcd_panel::TextEncoding::UTF8,
                                   font.italic);
        text_y += font.height;
    }
    lcd_panel::restore_clip_rect(outer_clip);
}

std::string format_number(RenderContext &context,
                          const std::shared_ptr<isobus::NumberVTObject> &number)
{
    char buffer[64];
    // ISO 11783-6 allows 0 to 7 decimals (AEF UT 12_1 data mask 3 uses 5 and 7)
    const int decimals = std::min<int>(number->get_number_of_decimals(), 7);
    std::uint32_t raw_value = number->get_value();
    const auto variable = find_object(context.object_tree, number->get_variable_reference());
    if (variable && (variable->get_object_type() == isobus::VirtualTerminalObjectType::NumberVariable))
    {
        raw_value = std::static_pointer_cast<isobus::NumberVariable>(variable)->get_value();
    }
    double displayed = (static_cast<double>(raw_value) + number->get_offset()) * number->get_scale();
    if (number->get_option(isobus::NumberVTObject::Options::DisplayZeroAsBlank) && (displayed == 0.0))
    {
        return {};
    }
    const bool truncate = number->get_option(isobus::NumberVTObject::Options::Truncate);
    if (truncate && !number->get_format())
    {
        // The 32-bit scale is not exact (2.5e-05f is 2.49999994e-05), so the
        // product can lie just below the decimal result. Lift its magnitude by
        // a few float32 ulps, capped far below the last shown decimal, before
        // truncating: AEF IVA 34900 shows 897952 * 2.5e-05f as 22.4488. A value
        // that really ends in ...79 still truncates down. This contradicts the
        // AEF UT 12_1 reference (2e-06f * 1122440 as 2.24487); the IVA tests
        // and the norm's "minimise rounding errors" decide (Franz, 2026-12-04).
        const double factor = std::pow(10.0, decimals);
        const double lift = std::min(std::fabs(displayed) * std::ldexp(1.0, -21), 0.01 / factor);
        displayed = std::trunc((displayed + std::copysign(lift, displayed)) * factor) / factor;
    }

    // Leading zeros fill the field (object width in characters of its font) up
    // to its width, after the sign; justification applies afterwards.
    int field_width = 0;
    if (number->get_option(isobus::NumberVTObject::Options::DisplayLeadingZeros))
    {
        int character_width = 6;
        const auto attributes = find_object(context.object_tree, number->get_font_attributes());
        if (attributes && (attributes->get_object_type() == isobus::VirtualTerminalObjectType::FontAttributes))
        {
            character_width = font_cell_width(*std::static_pointer_cast<isobus::FontAttributes>(attributes));
        }
        // The padded text is built as a string, so the field is not limited by
        // the conversion buffer (a 480 px field of 6 px characters holds 80)
        constexpr int MAX_FIELD_CHARACTERS = 1024;
        field_width = std::min(MAX_FIELD_CHARACTERS, number->get_width() / character_width);
    }
    if (number->get_format() && truncate)
    {
        // Exponential and truncated: format the mantissa with at least 7
        // significant digits, then cut it to the decimals (AEF UT 12_1 reference:
        // 224.488 -> 2.244E+02, 2.24487999 -> 2.24488E+00)
        std::snprintf(buffer, sizeof(buffer), "%.*E", std::max(decimals, 6), displayed);
        std::string mantissa_and_exponent = buffer;
        const auto exponent = mantissa_and_exponent.find('E');
        const auto point = mantissa_and_exponent.find('.');
        if ((exponent != std::string::npos) && (point != std::string::npos) && (point < exponent))
        {
            const std::size_t keep = (decimals > 0) ? (point + 1 + static_cast<std::size_t>(decimals)) : point;
            mantissa_and_exponent = mantissa_and_exponent.substr(0, keep) + mantissa_and_exponent.substr(exponent);
        }
        std::snprintf(buffer, sizeof(buffer), "%s", mantissa_and_exponent.c_str());
    }
    else if (number->get_format())
    {
        std::snprintf(buffer, sizeof(buffer), "%.*E", decimals, displayed);
    }
    else
    {
        std::snprintf(buffer, sizeof(buffer), "%.*f", decimals, displayed);
    }
    std::string text = buffer;
    if (field_width > 0)
    {
        const std::size_t sign = ((!text.empty()) && (text[0] == '-')) ? 1U : 0U;
        if (text.size() < static_cast<std::size_t>(field_width))
        {
            text.insert(sign, static_cast<std::size_t>(field_width) - text.size(), '0');
        }
    }
    // The decimal mark the VT announces in its language command (AEF UT 12_1)
    if (terminal_settings.decimal_comma)
    {
        std::replace(text.begin(), text.end(), '.', ',');
    }
    return text;
}

void add_target(RenderContext &context,
                int x,
                int y,
                int width,
                int height,
                vt_scene_renderer::HitKind kind,
                std::uint16_t object_id,
                std::uint8_t key_code = 0,
                std::uint16_t parent_id = NULL_OBJECT_ID);
void render_object(RenderContext &context,
                   const std::shared_ptr<isobus::VTObject> &object,
                   int x,
                   int y,
                   int depth);

std::uint16_t selected_list_index(RenderContext &context,
                                  const std::shared_ptr<isobus::ListVTObject> &list)
{
    const auto variable = find_object(context.object_tree, list->get_variable_reference());
    if (variable && (variable->get_object_type() == isobus::VirtualTerminalObjectType::NumberVariable))
    {
        return static_cast<std::uint16_t>(std::static_pointer_cast<isobus::NumberVariable>(variable)->get_value());
    }
    return list->get_value();
}

void render_list_object(RenderContext &context,
                        const std::shared_ptr<isobus::ListVTObject> &list,
                        int x,
                        int y,
                        int depth,
                        bool interactive)
{
    const std::uint16_t selected = selected_list_index(context, list);
    if (selected < list->get_number_children())
    {
        render_object(context,
                      find_object(context.object_tree, list->get_child_id(selected)),
                      x,
                      y,
                      depth + 1);
    }
    if (interactive)
    {
        add_target(context,
                   x,
                   y,
                   list->get_width(),
                   list->get_height(),
                   vt_scene_renderer::HitKind::InputList,
                   list->get_id());
    }
}

void render_children(RenderContext &context,
                     const std::shared_ptr<isobus::VTObject> &parent,
                     int parent_x,
                     int parent_y,
                     int depth);

// Fills an area with a colour of the working set, blended if it is not opaque
void fill_with_colour(RenderContext &context, int x, int y, int width, int height, std::uint8_t index)
{
    lcd_panel::blend_rect(x, y, width, height, colour(context, index), colour_alpha(context, index));
}

// A Working Set, Auxiliary Function or Auxiliary Input Type 2 shown as a
// designator: its background and children in a soft key designator cell. A
// Data Mask may show its Working Set object this way (AEF IVA 32559).
void draw_designator(RenderContext &context, const std::shared_ptr<isobus::VTObject> &object, int x, int y, int depth)
{
    const int size = current_layout().soft_key_designator_size;
    const auto outer_clip = lcd_panel::get_clip_rect();
    lcd_panel::intersect_clip_rect(x, y, size, size);
    fill_with_colour(context, x, y, size, size, object->get_background_color());
    // depth + 1: a designator whose children point back to it ends at the
    // depth limit
    render_children(context, object, x, y, depth + 1);
    lcd_panel::restore_clip_rect(outer_clip);
}

// Auxiliary Control Designator Type 2 Object Pointer (ISO 11783-6 B.22): shows
// the designator of an Auxiliary Function or Input Type 2 of this pool
// (pointer type 0) or of the Working Set object (pointer type 2), drawn in a
// soft key designator cell like the object itself shows it. Pointer types 1
// and 3 show the assigned object of another pool, which this VT does not draw
// yet, so they show nothing, like an unassigned function.
void draw_auxiliary_designator(RenderContext &context,
                               const std::shared_ptr<isobus::AuxiliaryControlDesignatorType2> &designator,
                               int x,
                               int y,
                               int depth)
{
    using Type = isobus::VirtualTerminalObjectType;
    std::shared_ptr<isobus::VTObject> target;
    switch (designator->get_pointer_type())
    {
        case 0:
        {
            target = find_object(context.object_tree, designator->get_auxiliary_object_id());
            if ((target != nullptr) && (target->get_object_type() != Type::AuxiliaryFunctionType2) &&
                (target->get_object_type() != Type::AuxiliaryInputType2))
            {
                target.reset();
            }
            break;
        }
        case 2:
            target = context.working_set ? context.working_set->get_working_set_object() : nullptr;
            break;
        default:
            break;
    }
    if (target != nullptr)
    {
        draw_designator(context, target, x, y, depth);
    }
}

bool first_child_covers_data_mask(RenderContext &context,
                                  const std::shared_ptr<isobus::VTObject> &data_mask,
                                  int data_mask_size)
{
    if (!data_mask || (data_mask->get_number_children() == 0))
    {
        return false;
    }
    const auto first_child = find_object(context.object_tree, data_mask->get_child_id(0));
    if (!first_child ||
        (first_child->get_object_type() != isobus::VirtualTerminalObjectType::OutputRectangle) ||
        (data_mask->get_child_x(0) > 0) ||
        (data_mask->get_child_y(0) > 0) ||
        (first_child->get_width() < data_mask_size) ||
        (first_child->get_height() < data_mask_size) ||
        has_alpha_colours(context))
    {
        return false;
    }
    const auto rectangle = std::static_pointer_cast<isobus::OutputRectangle>(first_child);
    std::uint16_t ignored_colour = 0;
    return fill_colour(context,
                       rectangle->get_fill_attributes(),
                       line_colour(context, rectangle->get_line_attributes(), 0),
                       0,
                       ignored_colour);
}

void add_target(RenderContext &context,
                int x,
                int y,
                int width,
                int height,
                vt_scene_renderer::HitKind kind,
                std::uint16_t object_id,
                std::uint8_t key_code,
                std::uint16_t parent_id)
{
    // The part of a child outside its container is not shown, so it is not touchable
    const long long left = std::max<long long>(x, context.target_clip_left);
    const long long top = std::max<long long>(y, context.target_clip_top);
    const long long right = std::min<long long>(static_cast<long long>(x) + width, context.target_clip_right);
    const long long bottom = std::min<long long>(static_cast<long long>(y) + height, context.target_clip_bottom);
    if ((right <= left) || (bottom <= top))
    {
        return;
    }
    x = static_cast<int>(left);
    y = static_cast<int>(top);
    width = static_cast<int>(right - left);
    height = static_cast<int>(bottom - top);
    context.targets.push_back({
        .x = screen_x(x),
        .y = screen_y(y),
        .width = screen_width(x, width),
        .height = screen_height(y, height),
        .target = {
            .kind = kind,
            .object_id = object_id,
            .parent_id = parent_id == NULL_OBJECT_ID ? context.data_mask_id : parent_id,
            .key_code = key_code,
            .working_set_name = context.user_layout ? working_set_name(context.working_set) : 0,
        },
    });
}

void draw_picture(RenderContext &context,
                  const std::shared_ptr<isobus::PictureGraphic> &picture,
                  int x,
                  int y)
{
    const int source_width = picture->get_actual_width();
    const int source_height = picture->get_actual_height();
    const int target_width = picture->get_width();
    const int target_height = picture->get_height();
    const auto &pixels = picture->get_raw_data();
    if ((source_width <= 0) || (source_height <= 0) || (target_width <= 0) || (target_height <= 0) ||
        (pixels.size() < static_cast<std::size_t>(source_width * source_height)))
    {
        return;
    }

    // Flashing (Table B.41 option bit 1): shown and hidden
    const bool flashing = picture->get_option(isobus::PictureGraphic::Options::Flashing);
    if (flashing)
    {
        note_flashing(picture, x, y);
    }
    if (vt_flash::graphic_hidden(flashing, frame_flash_phase, static_drawing))
    {
        return;
    }

    const bool transparent = picture->get_option(isobus::PictureGraphic::Options::Transparent);
    const std::uint8_t transparent_colour = picture->get_transparency_colour();
    std::vector<std::uint16_t> row(static_cast<std::size_t>(target_width));

    for (int target_y = 0; target_y < target_height; ++target_y)
    {
        const int source_y = (target_y * source_height) / target_height;
        for (int target_x = 0; target_x < target_width; ++target_x)
        {
            const int source_x = (target_x * source_width) / target_width;
            row[static_cast<std::size_t>(target_x)] =
                colour(context, pixels[static_cast<std::size_t>(source_y * source_width + source_x)]);
        }

        if (!transparent)
        {
            lcd_panel::draw_rgb565(x, y + target_y, target_width, 1, row.data());
            continue;
        }

        int run_start = -1;
        for (int target_x = 0; target_x <= target_width; ++target_x)
        {
            const bool opaque = (target_x < target_width) &&
                                (pixels[static_cast<std::size_t>(
                                     source_y * source_width + ((target_x * source_width) / target_width))] != transparent_colour);
            if (opaque && (run_start < 0))
            {
                run_start = target_x;
            }
            else if (!opaque && (run_start >= 0))
            {
                lcd_panel::draw_rgb565(x + run_start,
                                       y + target_y,
                                       target_x - run_start,
                                       1,
                                       row.data() + run_start);
                run_start = -1;
            }
        }
    }
}

// Scaled Graphic (B.28): a Graphic Data or Picture Graphic, also through Object
// Pointers, scaled from its own size and placed in the field of the object.
void draw_scaled_graphic(RenderContext &context,
                         const std::shared_ptr<isobus::ScaledGraphicObject> &object,
                         int x,
                         int y)
{
    const auto graphic = resolve_object_pointer_chain(context.object_tree,
                                                      find_object(context.object_tree, object->get_graphic_id()));
    if (graphic == nullptr)
    {
        return;
    }
    const bool is_picture = (graphic->get_object_type() == isobus::VirtualTerminalObjectType::PictureGraphic);
    const auto picture = is_picture ? std::static_pointer_cast<isobus::PictureGraphic>(graphic) : nullptr;
    const bool flashing = object->get_option(isobus::ScaledGraphicObject::Options::Flashing) ||
                          (is_picture && picture->get_option(isobus::PictureGraphic::Options::Flashing));
    if (flashing)
    {
        note_flashing(object, x, y);
    }
    if (vt_flash::graphic_hidden(flashing, frame_flash_phase, static_drawing))
    {
        return;
    }

    const auto draw = [&](const std::uint32_t *pixels, int width, int height) {
        const auto area = scaled_graphic::place(object->get_scale_type(), object->get_width(), object->get_height(), width, height);
        lcd_panel::draw_rgba(x + area.x, y + area.y, area.width, area.height, pixels, width, height);
    };
    if (graphic->get_object_type() == isobus::VirtualTerminalObjectType::GraphicData)
    {
        const auto image = vt_graphic_cache::image_of(std::static_pointer_cast<isobus::GraphicDataObject>(graphic));
        if (image.pixels != nullptr)
        {
            draw(image.pixels, image.width, image.height);
        }
        return;
    }
    if (!is_picture)
    {
        return;
    }

    const int width = picture->get_actual_width();
    const int height = picture->get_actual_height();
    const auto &indices = picture->get_raw_data();
    const std::size_t count = static_cast<std::size_t>(std::max(0, width)) * static_cast<std::size_t>(std::max(0, height));
    if ((count == 0U) || (indices.size() < count))
    {
        return;
    }
    std::unique_ptr<std::uint32_t, decltype(&heap_caps_free)> pixels(
        static_cast<std::uint32_t *>(heap_caps_malloc_prefer(count * sizeof(std::uint32_t), 2, MALLOC_CAP_SPIRAM, MALLOC_CAP_DEFAULT)),
        heap_caps_free);
    if (!pixels)
    {
        return;
    }
    std::array<std::uint32_t, 256> palette;
    for (std::size_t index = 0; index < palette.size(); ++index)
    {
        const auto entry = context.working_set->get_colour(static_cast<std::uint8_t>(index));
        const auto byte = [](float value) {
            return static_cast<std::uint32_t>(std::clamp(value, 0.0F, 1.0F) * 255.0F + 0.5F);
        };
        palette[index] = byte(entry.r) | (byte(entry.g) << 8U) | (byte(entry.b) << 16U) | (byte(entry.a) << 24U);
    }
    if (picture->get_option(isobus::PictureGraphic::Options::Transparent))
    {
        palette[picture->get_transparency_colour()] = 0;
    }
    std::transform(indices.begin(), indices.begin() + static_cast<std::ptrdiff_t>(count), pixels.get(),
                   [&palette](std::uint8_t index) { return palette[index]; });
    draw(pixels.get(), width, height);
}

// A Picture Graphic has only a width attribute; its height follows from the
// width and the raw image aspect (B.12). The stack derives the height when it
// parses the pool, but Change Attribute width (AID 1) sets only the width, so
// the height is brought in line before the picture is laid out (AEF 35734).
void sync_picture_height(const std::shared_ptr<isobus::VTObject> &object)
{
    if ((object == nullptr) || (object->get_object_type() != isobus::VirtualTerminalObjectType::PictureGraphic))
    {
        return;
    }
    auto &picture = static_cast<isobus::PictureGraphic &>(*object);
    const std::uint32_t actual_width = picture.get_actual_width();
    if (actual_width == 0U)
    {
        return;
    }
    const std::uint32_t height = std::min<std::uint32_t>(
        static_cast<std::uint32_t>(picture.get_actual_height()) * picture.get_width() / actual_width, 0xFFFFU);
    if (picture.get_height() != height)
    {
        picture.set_height(static_cast<std::uint16_t>(height));
    }
}

// A line with line art: one pen square per bit, the squares a pen width apart
// along the longer axis, bit 15 at the start point, centred on the line (AEF
// UT 13_1 data mask 4: 0xAA66 with pen 10 gives 16 blocks of 10 px)
void draw_line_art(int x0, int y0, int x1, int y1, std::uint16_t line_color, int width_pixels, std::uint16_t line_art)
{
    const int thickness_offset = width_pixels / 2;
    const int delta_x = x1 - x0;
    const int delta_y = y1 - y0;
    const int length = std::max(std::abs(delta_x), std::abs(delta_y));
    for (int along = 0, bit = 0; along <= length; along += width_pixels, ++bit)
    {
        if ((line_art & (0x8000U >> (bit % 16))) == 0U)
        {
            continue;
        }
        const auto position = [&](int start, int delta) {
            if (length == 0)
            {
                return start;
            }
            const int scaled = delta * along;
            return start + ((scaled >= 0) ? (scaled + length / 2) : (scaled - length / 2)) / length;
        };
        lcd_panel::fill_rect(position(x0, delta_x) - thickness_offset,
                             position(y0, delta_y) - thickness_offset,
                             width_pixels,
                             width_pixels,
                             line_color);
    }
}

void draw_polygon(RenderContext &context,
                  const std::shared_ptr<isobus::OutputPolygon> &polygon,
                  int x,
                  int y)
{
    const auto point_count = polygon->get_number_of_points();
    if (point_count < 2)
    {
        return;
    }

    const std::uint16_t edge_colour = line_colour(context, polygon->get_line_attributes(), fixed_colour(0xFFFF));
    const int edge_width = (line_art_pattern(context, polygon->get_line_attributes()) != 0U) ?
                               line_width(context, polygon->get_line_attributes()) :
                               0;
    if (polygon->get_type() != isobus::OutputPolygon::PolygonType::Open)
    {
        std::uint16_t body_colour = edge_colour;
        if (fill_colour(context, polygon->get_fill_attributes(), edge_colour, edge_colour, body_colour))
        {
            const auto pattern = fill_pattern(context, polygon->get_fill_attributes());
            for (int scan_y = 0; scan_y < polygon->get_height(); ++scan_y)
            {
                std::vector<int> intersections;
                intersections.reserve(point_count);
                for (std::uint8_t index = 0; index < point_count; ++index)
                {
                    const auto first = polygon->get_point(index);
                    const auto second = polygon->get_point(static_cast<std::uint8_t>((index + 1) % point_count));
                    if (((first.yValue <= scan_y) && (second.yValue > scan_y)) ||
                        ((second.yValue <= scan_y) && (first.yValue > scan_y)))
                    {
                        const int intersection = first.xValue +
                                                 ((scan_y - first.yValue) *
                                                  (static_cast<int>(second.xValue) - static_cast<int>(first.xValue))) /
                                                     (static_cast<int>(second.yValue) - static_cast<int>(first.yValue));
                        intersections.push_back(intersection);
                    }
                }
                std::sort(intersections.begin(), intersections.end());
                for (std::size_t index = 0; index + 1 < intersections.size(); index += 2)
                {
                    const int length = std::max(1, intersections[index + 1] - intersections[index] + 1);
                    if (pattern != nullptr)
                    {
                        fill_pattern_span(context, *pattern, x, y, intersections[index], scan_y, length);
                    }
                    else
                    {
                        lcd_panel::fill_rect(x + intersections[index], y + scan_y, length, 1, body_colour);
                    }
                }
            }
        }
    }

    if (edge_width <= 0)
    {
        return;
    }

    // Line art restarts with bit 15 at the first point of each edge
    const std::uint16_t line_art = line_art_pattern(context, polygon->get_line_attributes());
    const auto draw_edge = [&](const auto &first, const auto &second) {
        if (line_art == 0xFFFF)
        {
            lcd_panel::draw_line(x + first.xValue, y + first.yValue, x + second.xValue, y + second.yValue, edge_colour, edge_width);
        }
        else
        {
            draw_line_art(x + first.xValue, y + first.yValue, x + second.xValue, y + second.yValue, edge_colour, edge_width, line_art);
        }
    };
    for (std::uint8_t index = 0; index + 1 < point_count; ++index)
    {
        draw_edge(polygon->get_point(index), polygon->get_point(static_cast<std::uint8_t>(index + 1)));
    }
    if (polygon->get_type() != isobus::OutputPolygon::PolygonType::Open)
    {
        draw_edge(polygon->get_point(static_cast<std::uint8_t>(point_count - 1)), polygon->get_point(0));
    }
}

// Angles of ellipses, meters and arched bar graphs (ISO 11783-6 B.10.3,
// B.11.2, B.11.4): stored as degrees / 2, 0 degrees at 3 o'clock, counted
// anticlockwise. The arc runs from start to end in the deflection direction;
// start == end is the closed 360 degree arc.
struct ArcRange
{
    double start = 0.0;
    double sweep = 360.0;
    int direction = 1; // 1 anticlockwise, -1 clockwise
    bool full = true;
};

ArcRange arc_range(std::uint8_t raw_start, std::uint8_t raw_end, bool clockwise)
{
    ArcRange range;
    range.start = raw_start * 2.0;
    const double end = raw_end * 2.0;
    range.direction = clockwise ? -1 : 1;
    double sweep = std::fmod((clockwise ? (range.start - end) : (end - range.start)) + 720.0, 360.0);
    range.full = (sweep == 0.0);
    range.sweep = range.full ? 360.0 : sweep;
    return range;
}

// The start and end angles fix where a meter's or arched bar graph's arc
// lies: anticlockwise from the start angle to the end angle (B.11.2, B.11.4).
// The deflection direction only says which way the value runs along it:
// anticlockwise from the start angle, or clockwise from the end angle. The
// AEF IVA expects start 0, end 180 degrees clockwise with the minimum at
// 9 o'clock (meter 43220, arched bar graphs 37540, 37542), and the arched bar
// graph from 60 to 220 degrees clockwise in its place over the left side
// (37585, 37589), which a mirror image about the vertical axis moved to the
// right side.
ArcRange deflection_range(std::uint8_t raw_start, std::uint8_t raw_end, bool clockwise)
{
    return clockwise ? arc_range(raw_end, raw_start, true) : arc_range(raw_start, raw_end, false);
}

// The angle a fraction (0 = start, 1 = end) along the arc
double arc_angle(const ArcRange &range, double fraction)
{
    return range.start + range.direction * range.sweep * fraction;
}

// Whether a direction (degrees, anticlockwise from 3 o'clock) lies on the
// first fraction of the arc
bool in_arc(const ArcRange &range, double degrees, double fraction = 1.0)
{
    if (range.full && (fraction >= 1.0))
    {
        return true;
    }
    const double offset = std::fmod((range.direction > 0 ? (degrees - range.start) : (range.start - degrees)) + 720.0, 360.0);
    return offset <= range.sweep * fraction + 1e-9;
}

// Direction of a point relative to the centre, dy counted upwards
double polar_degrees(double dx, double dy)
{
    constexpr double PI = 3.14159265358979323846;
    const double degrees = std::atan2(dy, dx) * 180.0 / PI;
    return degrees < 0.0 ? degrees + 360.0 : degrees;
}

// Point of an ellipse with radii rx, ry in a direction (dy counted upwards)
void ellipse_point(double rx, double ry, double degrees, double &dx, double &dy)
{
    constexpr double PI = 3.14159265358979323846;
    const double radians = degrees * PI / 180.0;
    const double c = std::cos(radians);
    const double s = std::sin(radians);
    const double denominator = std::sqrt((ry * c) * (ry * c) + (rx * s) * (rx * s));
    const double radius = (denominator > 0.0) ? (rx * ry / denominator) : 0.0;
    dx = radius * c;
    dy = radius * s;
}

bool inside_ellipse(double dx, double dy, double rx, double ry)
{
    if ((rx <= 0.0) || (ry <= 0.0))
    {
        return false;
    }
    return ((dx / rx) * (dx / rx) + (dy / ry) * (dy / ry)) <= 1.0;
}

// Distance of a point from the ray from the centre in a direction
double distance_to_ray(double dx, double dy, double degrees)
{
    constexpr double PI = 3.14159265358979323846;
    const double ux = std::cos(degrees * PI / 180.0);
    const double uy = std::sin(degrees * PI / 180.0);
    if ((dx * ux + dy * uy) < 0.0)
    {
        return std::hypot(dx, dy);
    }
    return std::fabs(dx * uy - dy * ux);
}

// Fast versions of the tests above for paint_pixels(). The ESP32-P4 has only
// a single-precision FPU: double maths, atan2 above all, runs in software,
// and one large Arched Bar Graph took over a second per frame. These answer
// in float and fall back to the double test only for points within rounding
// distance of a boundary, so every pixel comes out as before.
struct EllipseTest
{
    EllipseTest(double rx_value, double ry_value) :
      rx(rx_value),
      ry(ry_value),
      empty((rx_value <= 0.0) || (ry_value <= 0.0)),
      inverse_rx2(empty ? 0.0F : static_cast<float>(1.0 / (rx_value * rx_value))),
      inverse_ry2(empty ? 0.0F : static_cast<float>(1.0 / (ry_value * ry_value)))
    {
    }

    // Same as inside_ellipse(dx, dy, rx, ry)
    bool contains(float dx, float dy) const
    {
        if (empty)
        {
            return false;
        }
        const float value = dx * dx * inverse_rx2 + dy * dy * inverse_ry2;
        if (value < 1.0F - 1e-4F)
        {
            return true;
        }
        if (value > 1.0F + 1e-4F)
        {
            return false;
        }
        return inside_ellipse(dx, dy, rx, ry);
    }

    double rx;
    double ry;
    bool empty;
    float inverse_rx2;
    float inverse_ry2;
};

// Same as in_arc(range, polar_degrees(dx, dy), fraction), with cross
// products against the start and end directions instead of atan2
struct ArcTest
{
    explicit ArcTest(const ArcRange &range_value, double fraction_value = 1.0) :
      range(range_value),
      fraction(fraction_value),
      all(range_value.full && (fraction_value >= 1.0)),
      wide(range_value.sweep * fraction_value > 180.0),
      direction(static_cast<float>(range_value.direction))
    {
        constexpr double PI = 3.14159265358979323846;
        const double start = range.start * PI / 180.0;
        const double end = arc_angle(range, fraction) * PI / 180.0;
        start_x = static_cast<float>(std::cos(start));
        start_y = static_cast<float>(std::sin(start));
        end_x = static_cast<float>(std::cos(end));
        end_y = static_cast<float>(std::sin(end));
    }

    bool contains(float dx, float dy) const
    {
        if (all)
        {
            return true;
        }
        // > 0: the point lies less than 180 degrees past the start, or before the end
        const float past_start = direction * (start_x * dy - start_y * dx);
        const float before_end = direction * (dx * end_y - dy * end_x);
        const float tolerance = 1e-3F * (std::fabs(dx) + std::fabs(dy));
        if ((std::fabs(past_start) <= tolerance) || (std::fabs(before_end) <= tolerance))
        {
            return in_arc(range, polar_degrees(dx, dy), fraction);
        }
        return wide ? ((past_start > 0.0F) || (before_end > 0.0F)) : ((past_start > 0.0F) && (before_end > 0.0F));
    }

    ArcRange range;
    double fraction;
    bool all;
    bool wide;
    float direction;
    float start_x = 0.0F;
    float start_y = 0.0F;
    float end_x = 0.0F;
    float end_y = 0.0F;
};

// Same as distance_to_ray(dx, dy, degrees) < limit
struct RayTest
{
    explicit RayTest(double degrees_value) :
      degrees(degrees_value)
    {
        constexpr double PI = 3.14159265358979323846;
        ux = static_cast<float>(std::cos(degrees * PI / 180.0));
        uy = static_cast<float>(std::sin(degrees * PI / 180.0));
    }

    bool closer_than(float dx, float dy, float limit) const
    {
        const float along = dx * ux + dy * uy;
        const float distance = (along < 0.0F) ? std::sqrt(dx * dx + dy * dy) : std::fabs(dx * uy - dy * ux);
        const float tolerance = 1e-3F * (1.0F + std::fabs(dx) + std::fabs(dy));
        if ((std::fabs(along) <= tolerance) || (std::fabs(distance - limit) <= tolerance))
        {
            return distance_to_ray(dx, dy, degrees) < limit;
        }
        return distance < limit;
    }

    double degrees;
    float ux = 0.0F;
    float uy = 0.0F;
};

// Same as std::hypot(dx, dy) <= radius
struct CircleTest
{
    explicit CircleTest(double radius_value) :
      radius(radius_value),
      radius2(static_cast<float>(radius_value * radius_value))
    {
    }

    bool contains(float dx, float dy) const
    {
        const float distance2 = dx * dx + dy * dy;
        const float tolerance = 1e-4F * (1.0F + radius2);
        if (std::fabs(distance2 - radius2) <= tolerance)
        {
            return std::hypot(static_cast<double>(dx), static_cast<double>(dy)) <= radius;
        }
        return (radius >= 0.0) && (distance2 < radius2);
    }

    double radius;
    float radius2;
};

// Paints a width x height VT pixel area at x, y row by row, each pixel in the
// colour classify(dx, dy, column, row) returns for its centre (dx right, dy
// up from the area's centre), or nothing for -1. Runs of one colour are one
// fill_rect. dx and dy are halves, exact in float. A frame that has to stop
// (frame_should_stop()) stops here between rows, so the CAN thread waits for
// one row and not for the whole object.
template <typename Classify>
void paint_pixels(int x, int y, int width, int height, Classify classify)
{
    const float half_width = width / 2.0F;
    const float half_height = height / 2.0F;
    for (int row = 0; row < height; ++row)
    {
        if (frame_should_stop())
        {
            return;
        }
        const float dy = half_height - (row + 0.5F);
        int run_start = 0;
        std::int32_t run_colour = -1;
        for (int column = 0; column <= width; ++column)
        {
            const std::int32_t pixel_colour = (column < width) ? classify(column + 0.5F - half_width, dy, column, row) : -1;
            if (pixel_colour != run_colour)
            {
                if (run_colour >= 0)
                {
                    lcd_panel::fill_rect(x + run_start, y + row, column - run_start, 1, static_cast<std::uint16_t>(run_colour));
                }
                run_start = column;
                run_colour = pixel_colour;
            }
        }
    }
}

// Output Ellipse (ISO 11783-6 B.10.3): closed, open (the arc only), closed
// segment (arc and chord) or closed section (arc and two radii). The edge
// grows inwards, so it fits in the object without being clipped (B.10.1).
void draw_ellipse(RenderContext &context,
                  const std::shared_ptr<isobus::OutputEllipse> &ellipse,
                  int x,
                  int y)
{
    const int width = ellipse->get_width();
    const int height = ellipse->get_height();
    if ((width <= 1) || (height <= 1))
    {
        return;
    }

    const double rx = width / 2.0;
    const double ry = height / 2.0;
    const std::uint16_t background = colour(context, ellipse->get_background_color());
    const std::uint16_t edge_colour = line_colour(context, ellipse->get_line_attributes(), contrasting_text_colour(background));
    std::uint16_t body_colour = background;
    const bool has_fill = fill_colour(context, ellipse->get_fill_attributes(), edge_colour, background, body_colour);
    // LineArt 0x0000: every position no-paint, so no edge (as for rectangles)
    const int edge_width = (line_art_pattern(context, ellipse->get_line_attributes()) != 0U) ?
                               line_width(context, ellipse->get_line_attributes()) :
                               0;

    using EllipseType = isobus::OutputEllipse::EllipseType;
    const EllipseType type = ellipse->get_ellipse_type();
    const ArcRange range = arc_range(ellipse->get_start_angle(), ellipse->get_end_angle(), false);
    const bool partial = (type != EllipseType::Closed) && !range.full;
    // The chord of a segment, and the side of it the arc lies on
    double chord_ax = 0.0, chord_ay = 0.0, chord_bx = 0.0, chord_by = 0.0, middle_x = 0.0, middle_y = 0.0;
    ellipse_point(rx, ry, arc_angle(range, 0.0), chord_ax, chord_ay);
    ellipse_point(rx, ry, arc_angle(range, 1.0), chord_bx, chord_by);
    ellipse_point(rx, ry, arc_angle(range, 0.5), middle_x, middle_y);
    const double chord_x = chord_bx - chord_ax;
    const double chord_y = chord_by - chord_ay;
    const double chord_length = std::max(1e-9, std::hypot(chord_x, chord_y));
    const double arc_side = chord_x * (middle_y - chord_ay) - chord_y * (middle_x - chord_ax);
    const bool fills = has_fill && (type != EllipseType::OpenDefinedByStartEndAngles);
    const auto pattern = fills ? fill_pattern(context, ellipse->get_fill_attributes()) : nullptr;

    const EllipseTest outer(rx, ry);
    const EllipseTest inner_edge(rx - edge_width, ry - edge_width);
    const ArcTest in_range(range);
    const RayTest start_ray(arc_angle(range, 0.0));
    const RayTest end_ray(arc_angle(range, 1.0));
    // The segment's side of the chord in float, the double sum near the chord or its edge
    const float chord_tolerance = 1e-4F * static_cast<float>((std::fabs(chord_x) + std::fabs(chord_y)) *
                                                             (1.0 + rx + ry + std::fabs(chord_ax) + std::fabs(chord_ay)));
    const float chord_edge = static_cast<float>(edge_width * chord_length);
    const float arc_side_sign = (arc_side < 0.0) ? -1.0F : ((arc_side > 0.0) ? 1.0F : 0.0F);
    paint_pixels(x, y, width, height, [&](float dx, float dy, int, int) -> std::int32_t {
        if (!outer.contains(dx, dy))
        {
            return -1;
        }
        bool on_chord_edge = false;
        if (partial)
        {
            if (type == EllipseType::ClosedEllipseSegment)
            {
                const float side = static_cast<float>(chord_x) * (dy - static_cast<float>(chord_ay)) -
                                   static_cast<float>(chord_y) * (dx - static_cast<float>(chord_ax));
                if ((std::fabs(side) <= chord_tolerance) || (std::fabs(std::fabs(side) - chord_edge) <= chord_tolerance))
                {
                    const double exact = chord_x * (dy - chord_ay) - chord_y * (dx - chord_ax);
                    if ((exact * arc_side) < 0.0)
                    {
                        return -1;
                    }
                    on_chord_edge = (std::fabs(exact) / chord_length) < edge_width;
                }
                else
                {
                    if ((side * arc_side_sign) < 0.0F)
                    {
                        return -1;
                    }
                    on_chord_edge = std::fabs(side) < chord_edge;
                }
            }
            else if (!in_range.contains(dx, dy))
            {
                return -1;
            }
        }
        if (edge_width > 0)
        {
            bool edge = !inner_edge.contains(dx, dy);
            if (partial && (type == EllipseType::ClosedEllipseSection))
            {
                edge = edge || start_ray.closer_than(dx, dy, static_cast<float>(edge_width)) ||
                       end_ray.closer_than(dx, dy, static_cast<float>(edge_width));
            }
            else if (partial && (type == EllipseType::ClosedEllipseSegment))
            {
                edge = edge || on_chord_edge;
            }
            if (edge)
            {
                return edge_colour;
            }
        }
        if (fills && (pattern != nullptr))
        {
            return pattern_pixel(context,
                                 *pattern,
                                 static_cast<int>(std::floor(dx + rx)),
                                 static_cast<int>(std::floor(ry - dy)));
        }
        return fills ? static_cast<std::int32_t>(body_colour) : -1;
    });
}

// Graphics Context object, overlays: Draw Text and Draw VT Object results
// drawn at LCD resolution, the region as it was before (or filled with the text
// background), then the text with the screen font rasterizer or the object
// rendered like on a mask, so they are as sharp as an Output String instead
// of the VT-pixel canvas scaled up. Canvas pixel (cx, cy) is at VT position
// (origin_x + cx, origin_y + cy); drawing stays inside the viewport
// (x, y, width, height) and the current clip.
void render_drawable(RenderContext &context, const std::shared_ptr<isobus::VTObject> &object, int x, int y, int width, int height);

void draw_overlays(RenderContext &context,
                   const vt_graphics_context::CanvasBuffer &buffer,
                   const std::array<std::uint16_t, 256> &palette,
                   int origin_x,
                   int origin_y,
                   int x,
                   int y,
                   int width,
                   int height)
{
    if (buffer.overlays.empty())
    {
        return;
    }
    const auto saved_clip = lcd_panel::get_clip_rect();
    std::vector<std::uint16_t> pixels;
    for (const auto &overlay : buffer.overlays)
    {
        lcd_panel::restore_clip_rect(saved_clip);
        lcd_panel::intersect_clip_rect(x, y, width, height);
        const int left = origin_x + overlay.x;
        const int top = origin_y + overlay.y;
        lcd_panel::intersect_clip_rect(left, top, overlay.width, overlay.height);
        if (overlay.background != gc_canvas::NO_COLOUR)
        {
            lcd_panel::fill_rect(left, top, overlay.width, overlay.height,
                                 palette[static_cast<std::uint8_t>(overlay.background)]);
        }
        else
        {
            pixels.resize(overlay.before.size());
            for (std::size_t index = 0; index < overlay.before.size(); ++index)
            {
                pixels[index] = palette[overlay.before[index]];
            }
            lcd_panel::draw_rgb565(left, top, overlay.width, overlay.height, pixels.data());
        }
        const int text_x = origin_x + overlay.text_x;
        const int text_y = origin_y + overlay.text_y;
        if (overlay.object_id != 0xFFFF)
        {
            const auto object = find_object(context.object_tree, overlay.object_id);
            if (!object)
            {
                continue;
            }
            // Not a part of the screen: no touch targets and no partial-redraw
            // areas; static drawing like on the canvas (Table F.1)
            std::vector<ScreenRect> ignored_targets;
            RenderContext object_context = {
                .working_set = context.working_set,
                .object_tree = context.object_tree,
                .data_mask_id = NULL_OBJECT_ID,
                .targets = ignored_targets,
            };
            const bool recording = recording_object_rects;
            const bool was_static = static_drawing;
            recording_object_rects = false;
            static_drawing = true;
            render_drawable(object_context, object, text_x, text_y, overlay.object_width, overlay.object_height);
            static_drawing = was_static;
            recording_object_rects = recording;
            continue;
        }
        const std::uint16_t colour = palette[static_cast<std::uint8_t>(overlay.text_colour)];
        if (overlay.proportional)
        {
            lcd_panel::draw_text_proportional(text_x, text_y, overlay.character_height, overlay.text.c_str(), colour,
                                              overlay.bold, overlay.underlined, overlay.crossed_out, overlay.italic);
        }
        else
        {
            lcd_panel::draw_text_sized(text_x, text_y, overlay.character_width, overlay.character_height,
                                       overlay.text.c_str(), colour, overlay.bold, overlay.underlined,
                                       overlay.crossed_out, lcd_panel::TextEncoding::UTF8, overlay.italic);
        }
    }
    lcd_panel::restore_clip_rect(saved_clip);
}

// Graphics Context object (ISO 11783-6 B.18): its viewport, width x height
// VT pixels at the object's position, shows the canvas from Viewport X/Y on,
// zoomed per F.56 (gc_canvas::magnification()). Viewport pixels outside the
// canvas are transparent (AEFIE 082), and a zero, negative or NaN zoom shows
// nothing (AEFIE 054). With Options bit 0, pixels of the transparency colour
// show what lies underneath.
void draw_graphics_context(RenderContext &context,
                           const std::shared_ptr<isobus::GraphicsContext> &object,
                           int x,
                           int y)
{
    const int width = object->get_width();
    const int height = object->get_height();
    if ((width <= 0) || (height <= 0) || !(object->get_viewport_zoom() > 0.0F))
    {
        return;
    }
    // Only the viewport pixels inside the clip are computed: a viewport can be
    // up to 32767 pixels wide.
    const auto area = lcd_panel::to_lcd_rect(x, y, width, height);
    const auto clip = lcd_panel::get_clip_rect();
    const int left = std::max(area.x, clip.x);
    const int top = std::max(area.y, clip.y);
    const int right = std::min(area.x + area.width, clip.x + clip.width);
    const int bottom = std::min(area.y + area.height, clip.y + clip.height);
    if ((area.width <= 0) || (area.height <= 0) || (left >= right) || (top >= bottom))
    {
        return;
    }
    const auto visible = [](int from, int to, int origin, int lcd_size, int size, int &first, int &last) {
        first = std::max(0, static_cast<int>((static_cast<std::int64_t>(from - origin) * size) / lcd_size) - 1);
        last = std::min(size,
                        static_cast<int>((static_cast<std::int64_t>(to - origin) * size + lcd_size - 1) / lcd_size) + 1);
    };
    int first_column = 0;
    int last_column = 0;
    int first_row = 0;
    int last_row = 0;
    visible(left, right, area.x, area.width, width, first_column, last_column);
    visible(top, bottom, area.y, area.height, height, first_row, last_row);
    const int columns = last_column - first_column;
    if ((columns <= 0) || (first_row >= last_row))
    {
        return;
    }

    std::array<std::uint16_t, 256> palette{};
    for (int index = 0; index < 256; ++index)
    {
        palette[static_cast<std::size_t>(index)] = colour(context, static_cast<std::uint8_t>(index));
    }
    const auto buffer = vt_graphics_context::canvas_of(object, context.working_set);
    const gc_canvas::Canvas empty;
    const gc_canvas::Canvas &canvas = buffer ? buffer->canvas : empty;
    const double scale = gc_canvas::magnification(object->get_viewport_zoom());
    const int viewport_x = object->get_viewport_x();
    const int viewport_y = object->get_viewport_y();
    const std::uint8_t background = object->get_background_color();
    const bool transparent = object->get_option(isobus::GraphicsContext::Options::Transparent);
    const std::uint8_t transparent_colour = object->get_transparency_colour();

    std::vector<int> canvas_columns(static_cast<std::size_t>(columns));
    for (int column = 0; column < columns; ++column)
    {
        canvas_columns[static_cast<std::size_t>(column)] =
            gc_canvas::viewport_to_canvas(viewport_x, first_column + column, scale);
    }
    std::vector<std::uint16_t> row(static_cast<std::size_t>(columns));
    std::vector<bool> opaque(static_cast<std::size_t>(columns));
    for (int viewport_row = first_row; viewport_row < last_row; ++viewport_row)
    {
        const int canvas_y = gc_canvas::viewport_to_canvas(viewport_y, viewport_row, scale);
        const bool row_on_canvas = (canvas.pixels != nullptr) && (canvas_y >= 0) && (canvas_y < canvas.height);
        bool all_opaque = true;
        for (int column = 0; column < columns; ++column)
        {
            const int canvas_x = canvas_columns[static_cast<std::size_t>(column)];
            const bool on_canvas = row_on_canvas && (canvas_x >= 0) && (canvas_x < canvas.width);
            // Without a canvas (out of memory) the viewport shows its background
            const std::uint8_t index = on_canvas ?
                                           canvas.pixels[static_cast<std::size_t>(canvas_y) * canvas.width + canvas_x] :
                                           background;
            row[static_cast<std::size_t>(column)] = palette[index];
            const bool shown = (on_canvas || (canvas.pixels == nullptr)) && (!transparent || (index != transparent_colour));
            opaque[static_cast<std::size_t>(column)] = shown;
            all_opaque = all_opaque && shown;
        }
        if (all_opaque)
        {
            lcd_panel::draw_rgb565(x + first_column, y + viewport_row, columns, 1, row.data());
            continue;
        }
        int run_start = -1;
        for (int column = 0; column <= columns; ++column)
        {
            const bool shown = (column < columns) && opaque[static_cast<std::size_t>(column)];
            if (shown && (run_start < 0))
            {
                run_start = column;
            }
            else if (!shown && (run_start >= 0))
            {
                lcd_panel::draw_rgb565(x + first_column + run_start,
                                       y + viewport_row,
                                       column - run_start,
                                       1,
                                       row.data() + run_start);
                run_start = -1;
            }
        }
    }
    // The overlays hold finished pixels, which a layer cannot take
    if (buffer && (scale == 1.0) && !transparent && (alpha_pass == AlphaPass::None))
    {
        draw_overlays(context, *buffer, palette, x - viewport_x, y - viewport_y, x, y, width, height);
    }
}

std::uint16_t referenced_u16_value(RenderContext &context, std::uint16_t reference, std::uint16_t fallback)
{
    const auto variable = find_object(context.object_tree, reference);
    if (variable && (variable->get_object_type() == isobus::VirtualTerminalObjectType::NumberVariable))
    {
        return static_cast<std::uint16_t>(std::static_pointer_cast<isobus::NumberVariable>(variable)->get_value());
    }
    return fallback;
}

double normalized_value(std::uint16_t value, std::uint16_t minimum, std::uint16_t maximum)
{
    if (maximum <= minimum)
    {
        return 0.0;
    }
    return std::clamp((static_cast<double>(value) - minimum) / (maximum - minimum), 0.0, 1.0);
}

void draw_linear_bar_graph(RenderContext &context,
                           const std::shared_ptr<isobus::OutputLinearBarGraph> &bar,
                           int x,
                           int y)
{
    const int width = bar->get_width();
    const int height = bar->get_height();
    const std::uint16_t bar_colour = colour(context, bar->get_colour());
    const std::uint16_t value = referenced_u16_value(context, bar->get_variable_reference(), bar->get_value());
    const double ratio = normalized_value(value, bar->get_min_value(), bar->get_max_value());
    const bool horizontal = bar->get_option(isobus::OutputLinearBarGraph::Options::AxisOrientation);
    const bool positive = bar->get_option(isobus::OutputLinearBarGraph::Options::Direction);
    const bool outline_only = bar->get_option(isobus::OutputLinearBarGraph::Options::BarGraphType);
    if (bar->get_option(isobus::OutputLinearBarGraph::Options::DrawBorder))
    {
        draw_outline(x, y, width, height, bar_colour);
    }
    // 2 px value and target lines across the bar, moved inside it at the ends:
    // the bar graph cannot exceed its rectangle (ISO 11783-6 B.11.3)
    const auto vertical_mark = [&](int centre_x, std::uint16_t mark_colour) {
        lcd_panel::fill_rect(std::clamp(centre_x - 1, x, std::max(x, x + width - 2)), y, std::min(2, width), height, mark_colour);
    };
    const auto horizontal_mark = [&](int centre_y, std::uint16_t mark_colour) {
        lcd_panel::fill_rect(x, std::clamp(centre_y - 1, y, std::max(y, y + height - 2)), width, std::min(2, height), mark_colour);
    };
    // Filled part in VT pixels (empty if outline only or nothing to fill)
    int fill_x = x, fill_y = y, fill_width = 0, fill_height = 0;
    if (horizontal)
    {
        const int amount = std::clamp(static_cast<int>(std::lround(width * ratio)), 0, width);
        const int value_x = positive ? x : x + width - amount;
        if (outline_only)
        {
            vertical_mark(value_x + (positive ? amount : 0), bar_colour);
        }
        else if (amount > 0)
        {
            lcd_panel::fill_rect(value_x, y, amount, height, bar_colour);
            fill_x = value_x;
            fill_width = amount;
            fill_height = height;
        }
    }
    else
    {
        const int amount = std::clamp(static_cast<int>(std::lround(height * ratio)), 0, height);
        const int value_y = positive ? y + height - amount : y;
        if (outline_only)
        {
            horizontal_mark(value_y, bar_colour);
        }
        else if (amount > 0)
        {
            lcd_panel::fill_rect(x, value_y, width, amount, bar_colour);
            fill_y = value_y;
            fill_width = width;
            fill_height = amount;
        }
    }
    // Ticks, one in the middle or one at each end and the
    // rest evenly between (ISO 11783-6 Table B.37), placed in LCD pixels so
    // the end ticks are the outermost pixel columns (rows) of the object (AEF
    // IVA 37637 to 37701 look for them at i * (size - 1) / (ticks - 1)).
    // Length is free (ISO 11783-6 4.6.20). Like the AEF reference image of
    // the linear bar graph test pool, each tick is two marks running in from
    // both long edges, a third of the bar thickness each, so the middle third
    // stays free. Over the filled part they are drawn inverted so they stay
    // visible; in every row the inverted ticks inside the fill then balance
    // the ticks outside it (AEF IVA 37695 counts fill pixels per row).
    const int ticks = bar->get_option(isobus::OutputLinearBarGraph::Options::DrawTicks) ? bar->get_number_of_ticks() : 0;
    if (ticks > 0)
    {
        const auto area = lcd_panel::to_lcd_rect(x, y, width, height);
        const int length = horizontal ? area.width : area.height;
        // About one VT pixel wide: 2 LCD pixels when scaled up
        const double lcd_per_vt = horizontal ? static_cast<double>(area.width) / std::max(1, width) :
                                               static_cast<double>(area.height) / std::max(1, height);
        const int thickness = std::min((lcd_per_vt > 1.5) ? 2 : 1, std::max(1, length));
        const int across = horizontal ? area.height : area.width;
        const int mark = (across < 3) ? across : across / 3;
        // Filled part along the axis, in LCD pixels relative to the object
        int fill_begin = 0, fill_end = 0;
        if ((fill_width > 0) && (fill_height > 0))
        {
            const auto fill = lcd_panel::to_lcd_rect(fill_x, fill_y, fill_width, fill_height);
            fill_begin = horizontal ? fill.x - area.x : fill.y - area.y;
            fill_end = fill_begin + (horizontal ? fill.width : fill.height);
        }
        const std::uint16_t inverted = static_cast<std::uint16_t>(bar_colour ^ 0xFFFFU);
        for (int tick = 0; tick < ticks; ++tick)
        {
            const double fraction = (ticks == 1) ? 0.5 : static_cast<double>(tick) / (ticks - 1);
            const int centre = static_cast<int>(std::lround(fraction * (length - 1)));
            const int start = std::clamp(centre - (thickness - 1) / 2, 0, std::max(0, length - thickness));
            for (int line = start; line < start + thickness; ++line)
            {
                const std::uint16_t tick_colour = ((line >= fill_begin) && (line < fill_end)) ? inverted : bar_colour;
                if (horizontal)
                {
                    lcd_panel::fill_lcd_rect(area.x + line, area.y, 1, mark, tick_colour);
                    lcd_panel::fill_lcd_rect(area.x + line, area.y + area.height - mark, 1, mark, tick_colour);
                }
                else
                {
                    lcd_panel::fill_lcd_rect(area.x, area.y + line, mark, 1, tick_colour);
                    lcd_panel::fill_lcd_rect(area.x + area.width - mark, area.y + line, mark, 1, tick_colour);
                }
            }
        }
    }
    if (bar->get_option(isobus::OutputLinearBarGraph::Options::DrawTargetLine))
    {
        const std::uint16_t target = referenced_u16_value(context, bar->get_target_value_reference(), bar->get_target_value());
        const double target_ratio = normalized_value(target, bar->get_min_value(), bar->get_max_value());
        const std::uint16_t target_colour = colour(context, bar->get_target_line_colour());
        if (horizontal)
        {
            vertical_mark(x + static_cast<int>(std::lround((positive ? target_ratio : 1.0 - target_ratio) * width)), target_colour);
        }
        else
        {
            horizontal_mark(y + static_cast<int>(std::lround((positive ? 1.0 - target_ratio : target_ratio) * height)), target_colour);
        }
    }
}

// Radial line in a direction between two ellipses centred in the width x
// height area at x, y, from the inner to the outer one
void draw_radial_line(int x, int y, int width, int height, double rx, double ry, double inner_rx, double inner_ry,
                      double degrees, std::uint16_t line_colour_value, int thickness)
{
    double inner_x = 0.0, inner_y = 0.0;
    ellipse_point(std::max(0.0, inner_rx), std::max(0.0, inner_ry), degrees, inner_x, inner_y);
    // The outer end stays half a pen inside the outer ellipse
    const auto to_x = [&](double dx) { return x + static_cast<int>(std::floor(width / 2.0 + dx)); };
    const auto to_y = [&](double dy) { return y + static_cast<int>(std::floor(height / 2.0 - dy)); };
    const double pull = thickness / 2.0 + 0.5;
    double pulled_x = 0.0, pulled_y = 0.0;
    ellipse_point(std::max(0.0, rx - pull), std::max(0.0, ry - pull), degrees, pulled_x, pulled_y);
    lcd_panel::draw_line(to_x(inner_x), to_y(inner_y), to_x(pulled_x), to_y(pulled_y), line_colour_value, thickness);
}

// Output Meter (ISO 11783-6 B.11.2): a circle of diameter Width. The arc and
// needle run from the start angle (minimum) to the end angle (maximum) in the
// deflection direction. Ticks: one in the middle, or one at each end and the
// rest evenly between, 10 % of the width long. The border is a circle.
void draw_meter(RenderContext &context,
                const std::shared_ptr<isobus::OutputMeter> &meter,
                int x,
                int y)
{
    const int width = meter->get_width();
    if (width <= 1)
    {
        return;
    }
    const double radius = width / 2.0;
const ArcRange range = deflection_range(meter->get_start_angle(),
                                           meter->get_end_angle(),
                                           meter->get_option(isobus::OutputMeter::Options::DeflectionDirection));
    const std::uint16_t value = referenced_u16_value(context, meter->get_variable_reference(), meter->get_value());
    const double ratio = normalized_value(value, meter->get_min_value(), meter->get_max_value());
    const std::uint16_t arc_colour = colour(context, meter->get_arc_and_tick_colour());
    const std::uint16_t border_colour = colour(context, meter->get_border_colour());
    const bool border = meter->get_option(isobus::OutputMeter::Options::DrawBorder);
    const bool arc = meter->get_option(isobus::OutputMeter::Options::DrawArc);
    constexpr int BORDER_WIDTH = 1;
    const int arc_width = std::max(1, std::min(2, width / 40));
    // The arc runs just inside the border
    const double arc_radius = border ? radius - BORDER_WIDTH : radius;

    // The border is a square frame around the meter's area: the AEF IVA finds
    // it as a rectangle of the object size (34755) and checks the clipped
    // object's right edge for it (33361, 33367); a circle fails both.
    if (border)
    {
        draw_outline(x, y, width, width, border_colour, BORDER_WIDTH);
    }
    if (arc)
    {
        const CircleTest arc_outside(arc_radius);
        const CircleTest arc_inside(arc_radius - arc_width);
        const ArcTest in_range(range);
        paint_pixels(x, y, width, width, [&](float dx, float dy, int, int) -> std::int32_t {
            if (arc_outside.contains(dx, dy) && !arc_inside.contains(dx, dy) && in_range.contains(dx, dy))
            {
                return arc_colour;
            }
            return -1;
        });
    }
    // Needle from the centre to the arc
    draw_radial_line(x, y, width, width, arc_radius, arc_radius, 0.0, 0.0, arc_angle(range, ratio), colour(context, meter->get_needle_colour()), 2);
    // Ticks over the needle: at the minimum value the needle lies on the
    // first tick, which must stay visible (AEF IVA 34789 to 34795 found
    // every tick but the one at the start angle, under a white needle)
    const int ticks = meter->get_option(isobus::OutputMeter::Options::DrawTicks) ? meter->get_number_of_ticks() : 0;
    const double tick_length = std::max(1.0, std::round(width * 0.1));
    for (int tick = 0; tick < ticks; ++tick)
    {
        const double fraction = (ticks == 1) ? 0.5 : static_cast<double>(tick) / (ticks - 1);
        draw_radial_line(x, y, width, width, arc_radius, arc_radius, arc_radius - tick_length, arc_radius - tick_length,
                         arc_angle(range, fraction), arc_colour, 1);
    }
}

// Output Arched Bar Graph (ISO 11783-6 B.11.4): a band between the W x H
// ellipse and one Bar Graph Width smaller on each side, from the start angle
// (minimum) to the end angle (maximum) in the deflection direction. Filled
// from the start to the value, or only a line at the value. The border
// outlines the band, its start and end lines included; nothing outside the
// start to end range is drawn.
void draw_arched_bar_graph(RenderContext &context,
                           const std::shared_ptr<isobus::OutputArchedBarGraph> &bar,
                           int x,
                           int y)
{
    const int width = bar->get_width();
    const int height = bar->get_height();
    if ((width <= 1) || (height <= 1))
    {
        return;
    }
    const double rx = width / 2.0;
    const double ry = height / 2.0;
    // A width of half the size or more is drawn as the whole ellipse (B.11.4)
    const double band = std::min(static_cast<double>(std::max<std::uint16_t>(1, bar->get_bar_graph_width())), std::min(rx, ry));
    const double inner_rx = rx - band;
    const double inner_ry = ry - band;
    const ArcRange range = deflection_range(bar->get_start_angle(),
                                           bar->get_end_angle(),
                                           bar->get_option(isobus::OutputArchedBarGraph::Options::Deflection));
    const std::uint16_t value = referenced_u16_value(context, bar->get_variable_reference(), bar->get_value());
    const double ratio = normalized_value(value, bar->get_min_value(), bar->get_max_value());
    const std::uint16_t graph_colour = colour(context, bar->get_colour());
    const bool filled = !bar->get_option(isobus::OutputArchedBarGraph::Options::BarGraphType);
    const bool border = bar->get_option(isobus::OutputArchedBarGraph::Options::DrawBorder);

    const EllipseTest outer(rx, ry);
    const EllipseTest inner(inner_rx, inner_ry);
    const ArcTest in_range(range);
    const ArcTest in_value(range, ratio);
    const auto in_band = [&](float dx, float dy) {
        return outer.contains(dx, dy) && !inner.contains(dx, dy) && in_range.contains(dx, dy);
    };
    // For the border each pixel needs its four neighbours: keep the band of
    // the rows above, at and below the current one (column + 1; pixels
    // outside the area lie outside the ellipse, so the margins stay 0)
    const int stride = width + 2;
    std::vector<std::uint8_t> band_rows(border ? static_cast<std::size_t>(3 * stride) : 0U, 0U);
    int band_row = -2;
    const auto fill_band_row = [&](int row, std::uint8_t *out) {
        const float dy = height / 2.0F - (row + 0.5F);
        for (int column = 0; column < width; ++column)
        {
            out[column + 1] = ((row >= 0) && (row < height) && in_band(column + 0.5F - width / 2.0F, dy)) ? 1U : 0U;
        }
    };
    paint_pixels(x, y, width, height, [&](float dx, float dy, int column, int row) -> std::int32_t {
        if (!border)
        {
            if (!in_band(dx, dy))
            {
                return -1;
            }
        }
        else
        {
            std::uint8_t *above = band_rows.data();
            std::uint8_t *current = above + stride;
            std::uint8_t *below = current + stride;
            if (row != band_row)
            {
                if (row == band_row + 1)
                {
                    std::copy(current, current + 2 * stride, above);
                    fill_band_row(row + 1, below);
                }
                else
                {
                    fill_band_row(row - 1, above);
                    fill_band_row(row, current);
                    fill_band_row(row + 1, below);
                }
                band_row = row;
            }
            const int at = column + 1;
            if (current[at] == 0U)
            {
                return -1;
            }
            if ((current[at - 1] == 0U) || (current[at + 1] == 0U) || (above[at] == 0U) || (below[at] == 0U))
            {
                return graph_colour;
            }
        }
        if (filled && (ratio > 0.0) && in_value.contains(dx, dy))
        {
            return graph_colour;
        }
        return -1;
    });
    if (!filled)
    {
        draw_radial_line(x, y, width, height, rx, ry, inner_rx, inner_ry, arc_angle(range, ratio), graph_colour, 2);
    }
    if (bar->get_option(isobus::OutputArchedBarGraph::Options::DrawTargetLine))
    {
        const std::uint16_t target = referenced_u16_value(context, bar->get_target_value_reference(), bar->get_target_value());
        draw_radial_line(x, y, width, height, rx, ry, inner_rx, inner_ry,
                         arc_angle(range, normalized_value(target, bar->get_min_value(), bar->get_max_value())),
                         colour(context, bar->get_target_line_colour()), 2);
    }
}

void record_rect(std::uint16_t object_id, const lcd_panel::Rect &rect)
{
    if ((object_id != NULL_OBJECT_ID) && (rect.width > 0) && (rect.height > 0))
    {
        object_rects[rect_key(rect_owner, object_id)].push_back(rect);
    }
}

// Records where an object is drawn during a full render, also for the variable and
// attribute objects whose change shows there.
void record_object_rect(RenderContext &context, const std::shared_ptr<isobus::VTObject> &object, int x, int y)
{
    if (!recording_object_rects)
    {
        return;
    }
    const auto rect = lcd_panel::to_lcd_rect(x, y, object->get_width(), object->get_height());
    record_rect(object->get_id(), rect);

    using Type = isobus::VirtualTerminalObjectType;
    switch (object->get_object_type())
    {
        case Type::InputString:
        case Type::OutputString:
        case Type::InputNumber:
        case Type::OutputNumber:
        {
            const auto textual = std::static_pointer_cast<isobus::TextualVTObject>(object);
            record_rect(textual->get_variable_reference(), rect);
            record_rect(textual->get_font_attributes(), rect);
            break;
        }

        case Type::InputBoolean:
        {
            const auto input = std::static_pointer_cast<isobus::InputBoolean>(object);
            record_rect(input->get_variable_reference(), rect);
            record_rect(input->get_foreground_colour_object_id(), rect);
            break;
        }

        case Type::InputList:
        case Type::OutputList:
        case Type::OutputMeter:
        case Type::OutputLinearBarGraph:
        case Type::OutputArchedBarGraph:
            record_rect(std::static_pointer_cast<isobus::VTObjectWithVariableReference>(object)->get_variable_reference(), rect);
            break;

        case Type::OutputLine:
            record_rect(std::static_pointer_cast<isobus::OutputLine>(object)->get_line_attributes(), rect);
            break;

        case Type::OutputRectangle:
        {
            const auto shape = std::static_pointer_cast<isobus::OutputRectangle>(object);
            record_rect(shape->get_line_attributes(), rect);
            record_rect(shape->get_fill_attributes(), rect);
            break;
        }

        case Type::OutputEllipse:
        {
            const auto shape = std::static_pointer_cast<isobus::OutputEllipse>(object);
            record_rect(shape->get_line_attributes(), rect);
            record_rect(shape->get_fill_attributes(), rect);
            break;
        }

        case Type::OutputPolygon:
        {
            const auto shape = std::static_pointer_cast<isobus::OutputPolygon>(object);
            record_rect(shape->get_line_attributes(), rect);
            record_rect(shape->get_fill_attributes(), rect);
            break;
        }

        case Type::ScaledGraphic:
        {
            // The graphic and the Object Pointers that lead to it
            std::uint16_t id = std::static_pointer_cast<isobus::ScaledGraphicObject>(object)->get_graphic_id();
            for (int depth = 0; (depth < 20) && (id != isobus::NULL_OBJECT_ID); ++depth)
            {
                record_rect(id, rect);
                const auto graphic = find_object(context.object_tree, id);
                id = (graphic && (graphic->get_object_type() == Type::ObjectPointer)) ?
                         std::static_pointer_cast<isobus::ObjectPointer>(graphic)->get_value() :
                         isobus::NULL_OBJECT_ID;
            }
            break;
        }

        default:
            break;
    }
}

// Proprietary look of a disabled input field or Button: grey diagonal hatching
// over the object, so the operator sees why touching it does nothing.
constexpr std::uint16_t DISABLED_HATCH_COLOUR = 0x8410;
constexpr int DISABLED_HATCH_SPACING = 6;

bool disabled_hatch_pending = false; ///< Asked for in a layer, drawn over it

void draw_disabled_hatch(int x, int y, int width, int height)
{
    if (paint_part == PaintPart::Background)
    {
        return; // Drawn over the foreground
    }
    if (alpha_pass != AlphaPass::None)
    {
        disabled_hatch_pending = true;
        return;
    }
    // Only the visible part is visited, so a huge clipped field stays cheap
    lcd_panel::hatch_rect(x, y, width, height, DISABLED_HATCH_SPACING, DISABLED_HATCH_COLOUR);
}

// The selected (focused) input field or Button gets a frame the operator can
// see on any background (ISO 11783-6 4.6.17): a dotted black and white frame
// along the inside of the object's edge. Nothing may show outside the object
// (4.6.15; AEF IVA clipping tests such as 88843 paint the object's own area
// and then expect the whole picture in the background colour), so the frame
// covers the outer 2 px of the object, which on a Button is the border band.
// Open for input is shown by the editor instead.
void draw_focus_frame_if_focused(RenderContext &context, const std::shared_ptr<isobus::VTObject> &object, int x, int y)
{
    using Type = isobus::VirtualTerminalObjectType;
    const auto type = object->get_object_type();
    // Draw VT Object draws no focus indicator (Table F.1)
    if (static_drawing || !context.working_set || (object->get_id() != context.working_set->get_object_focus()) ||
        ((type != Type::InputBoolean) && (type != Type::InputString) && (type != Type::InputNumber) &&
         (type != Type::InputList) && (type != Type::Button)))
    {
        return;
    }
    // Dotted 2 px frame on the object's own edge, its dots alternating black
    // and white so it shows on any background (4.6.17 leaves the look open)
    constexpr int DOT = 2;
    const int left = x;
    const int top = y;
    const int width = object->get_width();
    const int height = object->get_height();
    if ((width < 2 * DOT) || (height < 2 * DOT))
    {
        return;
    }
    // What lies behind each corner, read before the frame covers it
    const std::array<std::uint16_t, 4> behind_corners = {
        lcd_panel::read_pixel(left, top, 0xFFFF),
        lcd_panel::read_pixel(left + width - 1, top, 0xFFFF),
        lcd_panel::read_pixel(left, top + height - 1, 0xFFFF),
        lcd_panel::read_pixel(left + width - 1, top + height - 1, 0xFFFF),
    };
    int dot = 0;
    for (int offset = 0; offset < width; offset += DOT, ++dot)
    {
        const std::uint16_t colour_value = (dot % 2 == 0) ? 0x0000 : 0xFFFF;
        const int length = std::min(DOT, width - offset);
        lcd_panel::fill_rect(left + offset, top, length, DOT, colour_value);
        lcd_panel::fill_rect(left + offset, top + height - DOT, length, DOT, colour_value);
    }
    dot = 0;
    for (int offset = DOT; offset < height - DOT; offset += DOT, ++dot)
    {
        const std::uint16_t colour_value = (dot % 2 == 0) ? 0xFFFF : 0x0000;
        const int length = std::min(DOT, height - DOT - offset);
        lcd_panel::fill_rect(left, top + offset, DOT, length, colour_value);
        lcd_panel::fill_rect(left + width - DOT, top + offset, DOT, length, colour_value);
    }
    // Solid L-shaped corners in the colour that contrasts with what is behind
    // each corner (luminance of the background pixel there)
    constexpr int LEG = 6;
    const auto contrast = [](std::uint16_t behind) {
        const int red = ((behind >> 11U) & 0x1FU) * 255 / 31;
        const int green = ((behind >> 5U) & 0x3FU) * 255 / 63;
        const int blue = (behind & 0x1FU) * 255 / 31;
        return ((299 * red + 587 * green + 114 * blue) / 1000 >= 128) ? std::uint16_t{ 0x0000 } : std::uint16_t{ 0xFFFF };
    };
    const int right = left + width - DOT;
    const int bottom = top + height - DOT;
    const std::uint16_t top_left = contrast(behind_corners[0]);
    const std::uint16_t top_right = contrast(behind_corners[1]);
    const std::uint16_t bottom_left = contrast(behind_corners[2]);
    const std::uint16_t bottom_right = contrast(behind_corners[3]);
    lcd_panel::fill_rect(left, top, LEG, DOT, top_left);
    lcd_panel::fill_rect(left, top, DOT, LEG, top_left);
    lcd_panel::fill_rect(right + DOT - LEG, top, LEG, DOT, top_right);
    lcd_panel::fill_rect(right, top, DOT, LEG, top_right);
    lcd_panel::fill_rect(left, bottom, LEG, DOT, bottom_left);
    lcd_panel::fill_rect(left, bottom + DOT - LEG, DOT, LEG, bottom_left);
    lcd_panel::fill_rect(right + DOT - LEG, bottom, LEG, DOT, bottom_right);
    lcd_panel::fill_rect(right, bottom + DOT - LEG, DOT, LEG, bottom_right);
}

// ISO 11783-6 4.6.15: the VT clips everything an object draws to its own
// width x height (B.7 to B.12 repeat it per object), and its children to it:
// list items to the list, Button children to the Button face, Container
// children to the Container. Objects without an area of their own (Object
// Pointer) pass the clip of their parent on.
bool clips_to_own_area(isobus::VirtualTerminalObjectType type)
{
    using Type = isobus::VirtualTerminalObjectType;
    switch (type)
    {
        case Type::Container:
        case Type::Button:
        case Type::InputBoolean:
        case Type::InputString:
        case Type::InputNumber:
        case Type::InputList:
        case Type::OutputString:
        case Type::OutputNumber:
        case Type::OutputList:
        case Type::Animation:
        case Type::OutputLine:
        case Type::OutputRectangle:
        case Type::OutputEllipse:
        case Type::OutputPolygon:
        case Type::OutputMeter:
        case Type::OutputLinearBarGraph:
        case Type::OutputArchedBarGraph:
        case Type::PictureGraphic:
        case Type::ScaledGraphic:
        case Type::GraphicsContext:
            return true;
        default:
            return false;
    }
}

// Narrows the LCD clip and the touch-target clip to an area in VT coordinates
// for its lifetime, nested inside the clip already set, and restores both.
class ObjectClip
{
public:
    ObjectClip(RenderContext &context, int x, int y, int width, int height) :
      context(context),
      outer_clip(lcd_panel::get_clip_rect()),
      outer_target_clip{ context.target_clip_left, context.target_clip_top,
                         context.target_clip_right, context.target_clip_bottom }
    {
        lcd_panel::intersect_clip_rect(x, y, width, height);
        context.target_clip_left = std::max(context.target_clip_left, x);
        context.target_clip_top = std::max(context.target_clip_top, y);
        context.target_clip_right = std::min(context.target_clip_right, x + width);
        context.target_clip_bottom = std::min(context.target_clip_bottom, y + height);
    }
    ~ObjectClip()
    {
        context.target_clip_left = outer_target_clip[0];
        context.target_clip_top = outer_target_clip[1];
        context.target_clip_right = outer_target_clip[2];
        context.target_clip_bottom = outer_target_clip[3];
        lcd_panel::restore_clip_rect(outer_clip);
    }
    ObjectClip(const ObjectClip &) = delete;
    ObjectClip &operator=(const ObjectClip &) = delete;

private:
    RenderContext &context;
    const lcd_panel::Rect outer_clip;
    const int outer_target_clip[4];
};

// Button Face (ISO 11783-6 B.7, Table B.14): the area inside the Button Area
// that holds the background colour and the children, which are placed relative
// to it and clipped to it. It is 8 px smaller than the Button in both
// directions, at 4/4 px (its position is proprietary), also with Suppress
// Border, which only leaves the border band undrawn; with No Border it is the
// whole Button. A Button under 8 px has no face, only (part of) its border.
// The only place that defines the face size.
struct ButtonFace
{
    int border = 0; // drawn width of the border band
    lcd_panel::Rect face;
};

ButtonFace button_face(const isobus::Button &button, int x, int y)
{
    const int width = button.get_width();
    const int height = button.get_height();
    if (button.get_option(isobus::Button::Options::NoBorder))
    {
        return ButtonFace{ 0, lcd_panel::Rect{ x, y, width, height } };
    }
    return ButtonFace{ std::min({ BUTTON_BORDER_WIDTH, width / 2, height / 2 }),
                       lcd_panel::Rect{ x + BUTTON_BORDER_WIDTH,
                                        y + BUTTON_BORDER_WIDTH,
                                        std::max(0, width - (2 * BUTTON_BORDER_WIDTH)),
                                        std::max(0, height - (2 * BUTTON_BORDER_WIDTH)) } };
}

// Draws an object inside the clip render_object() set to its area.
// Render time per object, to find what makes a frame slow. Only the render
// task uses these, with scene_mutex held. Each object's own time excludes
// its children's.
struct ObjectCost
{
    std::uint16_t id = 0xFFFF;
    std::uint8_t type = 0;
    std::int64_t microseconds = 0;
};
std::array<ObjectCost, 3> frame_costliest{};
std::int64_t children_microseconds = 0;

class ObjectTiming
{
public:
    explicit ObjectTiming(const std::shared_ptr<isobus::VTObject> &object) :
      object_(object), started_(esp_timer_get_time()), outer_children_(children_microseconds)
    {
        children_microseconds = 0;
    }
    ~ObjectTiming()
    {
        const std::int64_t total = esp_timer_get_time() - started_;
        const std::int64_t own = total - children_microseconds;
        children_microseconds = outer_children_ + total;
        auto cheapest = std::min_element(frame_costliest.begin(), frame_costliest.end(), [](const auto &a, const auto &b) {
            return a.microseconds < b.microseconds;
        });
        if (own > cheapest->microseconds)
        {
            *cheapest = ObjectCost{ object_->get_id(), static_cast<std::uint8_t>(object_->get_object_type()), own };
        }
    }
    ObjectTiming(const ObjectTiming &) = delete;
    ObjectTiming &operator=(const ObjectTiming &) = delete;

private:
    const std::shared_ptr<isobus::VTObject> &object_;
    std::int64_t started_;
    std::int64_t outer_children_;
};

FrameTiming::FrameTiming() : started(esp_timer_get_time())
{
    frame_costliest = {};
    children_microseconds = 0;
}

FrameTiming::~FrameTiming()
{
    const std::int64_t total = esp_timer_get_time() - started;
    if (total < 200000)
    {
        return;
    }
    auto costliest = frame_costliest;
    std::sort(costliest.begin(), costliest.end(), [](const auto &a, const auto &b) {
        return a.microseconds > b.microseconds;
    });
    ESP_LOGI(TAG,
             "Slow frame: %lld ms; costliest objects (type/id/ms): %u/%u/%lld %u/%u/%lld %u/%u/%lld",
             static_cast<long long>(total / 1000),
             costliest[0].type, costliest[0].id, static_cast<long long>(costliest[0].microseconds / 1000),
             costliest[1].type, costliest[1].id, static_cast<long long>(costliest[1].microseconds / 1000),
             costliest[2].type, costliest[2].id, static_cast<long long>(costliest[2].microseconds / 1000));
}

// Marks the objects drawn during its lifetime as those of an external owner
class ExternalOwnerScope
{
public:
    explicit ExternalOwnerScope(const std::shared_ptr<isobus::VirtualTerminalServerManagedWorkingSet> &owner) :
      previous(rect_owner)
    {
        const auto control_function = owner->get_control_function();
        rect_owner = ((owner.get() == frame_main_working_set) || !control_function) ? 0U : control_function->get_address() + 1U;
    }
    ~ExternalOwnerScope() { rect_owner = previous; }
    ExternalOwnerScope(const ExternalOwnerScope &) = delete;
    ExternalOwnerScope &operator=(const ExternalOwnerScope &) = delete;

private:
    const std::uint32_t previous;
};

// The object of another working set that an External Object Pointer shows
// (ISO 11783-6 4.6.11.6). False: its default object is shown.
bool find_external_object(const RenderContext &context,
                          const isobus::ExternalObjectPointer &pointer,
                          isobus::VirtualTerminalObjectType parent_type,
                          isobus::VirtualTerminalServer::ExternalObject &external)
{
    const auto reference = find_object(context.object_tree, pointer.get_external_reference_name_id());
    if (reference && (reference->get_object_type() == isobus::VirtualTerminalObjectType::ExternalReferenceNAME))
    {
        // Its changes can make the reference valid, so they are looked at also while it is not
        const std::uint64_t name = std::static_pointer_cast<isobus::ExternalReferenceNAME>(reference)->get_name();
        for (const auto &owner : frame_object_owners)
        {
            if (owner && owner->get_control_function() && (working_set_name(owner) == name))
            {
                external_addresses.insert(owner->get_control_function()->get_address());
            }
        }
    }
    if (!isobus::VirtualTerminalServer::get_external_object(context.working_set, pointer, parent_type, frame_object_owners, external))
    {
        return false;
    }
    if (!static_drawing)
    {
        external_objects.emplace(working_set_name(external.workingSet), external.object->get_id());
    }
    return true;
}

// The context to draw an external object in: everything comes from its owner,
// which also gets the messages about it, with the External Object Definition as
// their parent object. external has to outlive the context.
RenderContext external_context(const RenderContext &context, const isobus::VirtualTerminalServer::ExternalObject &external)
{
    return RenderContext{
        .working_set = external.workingSet,
        .object_tree = external.workingSet->get_object_tree(),
        .data_mask_id = external.definitionObjectID,
        .targets = context.targets,
        .user_layout = true,
        .target_clip_left = context.target_clip_left,
        .target_clip_top = context.target_clip_top,
        .target_clip_right = context.target_clip_right,
        .target_clip_bottom = context.target_clip_bottom,
    };
}

void render_external_object(RenderContext &context,
                            const std::shared_ptr<isobus::ExternalObjectPointer> &pointer,
                            int x,
                            int y,
                            int depth)
{
    isobus::VirtualTerminalServer::ExternalObject external;
    if (!find_external_object(context, *pointer, isobus::VirtualTerminalObjectType::DataMask, external))
    {
        render_object(context, find_object(context.object_tree, pointer->get_default_object_id()), x, y, depth + 1);
        return;
    }
    const ExternalOwnerScope scope(external.workingSet);
    auto owner_context = external_context(context, external);
    render_object(owner_context, external.object, x, y, depth + 1);
}

void render_object_content(RenderContext &context,
                           const std::shared_ptr<isobus::VTObject> &object,
                           int x,
                           int y,
                           int depth)
{
    using Type = isobus::VirtualTerminalObjectType;
    switch (object->get_object_type())
    {
        case Type::Container:
        {
            // Children are clipped to the container (AEF UT 11_1 data mask 4: a
            // 12432 px tall string scrolled inside a 353 px container)
            if (!std::static_pointer_cast<isobus::Container>(object)->get_hidden())
            {
                render_children(context, object, x, y, depth + 1);
            }
            break;
        }

        case Type::Button:
        {
            const auto button = std::static_pointer_cast<isobus::Button>(object);
            const int width = object->get_width();
            const int height = object->get_height();
            // Read once: the target and the hatching must agree within a frame
            const bool disabled = button->get_option(isobus::Button::Options::Disabled);
            if (!disabled)
            {
                add_target(context, x, y, width, height, vt_scene_renderer::HitKind::Button, object->get_id(), button->get_key_code());
            }
            // ISO 11783-6 Button: a border area around the face (left out with
            // No Border), the face filled with the background colour unless it is
            // transparent, and the proprietary border unless it is suppressed.
            // Children are placed relative to the face. The border is drawn sunken
            // while the Button is held or latched.
            const bool draw_border = !button->get_option(isobus::Button::Options::NoBorder) &&
                                     !button->get_option(isobus::Button::Options::SuppressBorder);
            const ButtonFace geometry = button_face(*button, x, y);
            const int border = geometry.border;
            const bool sunken = is_pressed(context, object->get_id()) ||
                                (button->get_option(isobus::Button::Options::Latchable) &&
                                 button->get_option(isobus::Button::Options::CurrentButtonStateIfLatchable));
            const int face_x = geometry.face.x;
            const int face_y = geometry.face.y;
            const int face_width = geometry.face.width;
            const int face_height = geometry.face.height;
            if (!button->get_option(isobus::Button::Options::TransparentBackground))
            {
                fill_with_colour(context, face_x, face_y, face_width, face_height, object->get_background_color());
            }
            if (draw_border)
            {
                draw_button_border(context, x, y, width, height, border, button->get_border_colour(), sunken);
            }
            const int offset = sunken ? BEVEL_OFFSET_WHEN_SUNKEN : 0;
            const std::size_t first_child_target = context.targets.size();
            if ((face_width > 0) && (face_height > 0))
            {
                // Children are clipped to the Button face (B.7), also while
                // they are shifted with the sunken face
                const ObjectClip face_clip(context, face_x, face_y, face_width, face_height);
                render_children(context, object, face_x + offset, face_y + offset, depth + 1);
            }
            if (disabled)
            {
                // Nothing inside a disabled Button reacts to touch either
                context.targets.resize(first_child_target);
                draw_disabled_hatch(x, y, width, height);
            }
            break;
        }

        case Type::InputBoolean:
        {
            const auto input = std::static_pointer_cast<isobus::InputBoolean>(object);
            const int width = object->get_width();
            const int height = object->get_height();
            const std::uint16_t background = colour(context, object->get_background_color());
            if (paint_part != PaintPart::Foreground)
            {
                lcd_panel::fill_rect(x, y, width, height, background);
            }

            bool checked = input->get_value() != 0U;
            const auto variable = find_object(context.object_tree, input->get_variable_reference());
            if (variable && (variable->get_object_type() == Type::NumberVariable))
            {
                checked = std::static_pointer_cast<isobus::NumberVariable>(variable)->get_value() != 0U;
            }
            if (checked && (paint_part != PaintPart::Background))
            {
                std::uint16_t foreground = contrasting_text_colour(background);
                const auto foreground_attributes = find_object(context.object_tree,
                                                               input->get_foreground_colour_object_id());
                // The foreground colour of an Input Boolean is the font colour of
                // its Font Attributes object, not that object's background.
                if (foreground_attributes &&
                    (foreground_attributes->get_object_type() == Type::FontAttributes))
                {
                    foreground = colour(context,
                                        std::static_pointer_cast<isobus::FontAttributes>(foreground_attributes)->get_colour());
                }
                const int thickness = std::max(1, std::min(width, height) / 12);
                lcd_panel::draw_line(x,
                                     y + height / 2,
                                     x + width / 2,
                                     y + height - 1,
                                     foreground,
                                     thickness);
                lcd_panel::draw_line(x + width / 2,
                                     y + height - 1,
                                     x + width - 1,
                                     y,
                                     foreground,
                                     thickness);
            }
            if (input->get_enabled())
            {
                add_target(context, x, y, width, height, vt_scene_renderer::HitKind::InputBoolean, object->get_id());
            }
            else
            {
                draw_disabled_hatch(x, y, width, height);
            }
            break;
        }

        case Type::InputString:
        {
            const auto input = std::static_pointer_cast<isobus::InputString>(object);
            draw_textual_object(context,
                                object,
                                x,
                                y,
                                input->displayed_value(context.object_tree),
                                input->get_font_attributes(),
                                input->get_option(isobus::StringVTObject::Options::Transparent));
            if (input->get_enabled())
            {
                add_target(context, x, y, object->get_width(), object->get_height(), vt_scene_renderer::HitKind::Input, object->get_id());
            }
            else
            {
                draw_disabled_hatch(x, y, object->get_width(), object->get_height());
            }
            break;
        }

        case Type::InputNumber:
        {
            const auto input = std::static_pointer_cast<isobus::InputNumber>(object);
            draw_textual_object(context,
                                object,
                                x,
                                y,
                                format_number(context, input),
                                input->get_font_attributes(),
                                input->get_option(isobus::NumberVTObject::Options::Transparent));
            if (input->get_option2(isobus::InputNumber::Options2::Enabled))
            {
                add_target(context, x, y, object->get_width(), object->get_height(), vt_scene_renderer::HitKind::Input, object->get_id());
            }
            else
            {
                draw_disabled_hatch(x, y, object->get_width(), object->get_height());
            }
            break;
        }

        case Type::InputList:
        {
            const auto list = std::static_pointer_cast<isobus::InputList>(object);
            // Read once: the target and the hatching must agree within a frame
            const bool enabled = list->get_option(isobus::InputList::Options::Enabled);
            const std::size_t first_item_target = context.targets.size();
            render_list_object(context, list, x, y, depth, enabled);
            if (!enabled)
            {
                // Nothing inside a disabled Input List reacts to touch either
                context.targets.resize(first_item_target);
                draw_disabled_hatch(x, y, object->get_width(), object->get_height());
            }
            break;
        }

        case Type::OutputString:
        {
            const auto output = std::static_pointer_cast<isobus::OutputString>(object);
            draw_textual_object(context,
                                object,
                                x,
                                y,
                                output->displayed_value(context.object_tree),
                                output->get_font_attributes(),
                                output->get_option(isobus::StringVTObject::Options::Transparent));
            break;
        }

        case Type::OutputNumber:
        {
            const auto output = std::static_pointer_cast<isobus::OutputNumber>(object);
            draw_textual_object(context,
                                object,
                                x,
                                y,
                                format_number(context, output),
                                output->get_font_attributes(),
                                output->get_option(isobus::NumberVTObject::Options::Transparent));
            break;
        }

        case Type::OutputList:
            render_list_object(context,
                               std::static_pointer_cast<isobus::OutputList>(object),
                               x,
                               y,
                               depth,
                               false);
            break;

        case Type::Animation:
        {
            // One item of the list, at its own position (B.25)
            const auto animation = std::static_pointer_cast<isobus::Animation>(object);
            const std::uint8_t shown = animation->get_shown_child_index();
            if (shown < animation->get_number_children())
            {
                render_object(context,
                              find_object(context.object_tree, animation->get_child_id(shown)),
                              x + animation->get_child_x(shown),
                              y + animation->get_child_y(shown),
                              depth + 1);
            }
            break;
        }

        case Type::OutputMeter:
            draw_meter(context, std::static_pointer_cast<isobus::OutputMeter>(object), x, y);
            break;

        case Type::OutputLinearBarGraph:
            draw_linear_bar_graph(context, std::static_pointer_cast<isobus::OutputLinearBarGraph>(object), x, y);
            break;

        case Type::OutputArchedBarGraph:
            draw_arched_bar_graph(context, std::static_pointer_cast<isobus::OutputArchedBarGraph>(object), x, y);
            break;

        case Type::OutputRectangle:
        {
            const auto rectangle = std::static_pointer_cast<isobus::OutputRectangle>(object);
            const int width = object->get_width();
            const int height = object->get_height();
            const std::uint16_t background = colour(context, object->get_background_color());
            const std::uint16_t edge_colour = line_colour(context,
                                                          rectangle->get_line_attributes(),
                                                          contrasting_text_colour(background));
            std::uint16_t body_colour = background;
            if (fill_colour(context,
                            rectangle->get_fill_attributes(),
                            edge_colour,
                            background,
                            body_colour))
            {
                const auto pattern = fill_pattern(context, rectangle->get_fill_attributes());
                if (pattern != nullptr)
                {
                    for (int row = 0; row < height; ++row)
                    {
                        fill_pattern_span(context, *pattern, x, y, 0, row, width);
                    }
                }
                else
                {
                    lcd_panel::fill_rect(x, y, width, height, body_colour);
                }
            }
            // Every bit in LineArt is a paint/no-paint position. In particular,
            // 0x0000 means that the edge is invisible, which is used around the
            // icon graphics in several Kverneland object pools.
            const int edge_width = line_width(context, rectangle->get_line_attributes());
            if ((edge_width > 0) && (line_art_pattern(context, rectangle->get_line_attributes()) != 0U))
            {
                draw_outline(x,
                             y,
                             width,
                             height,
                             edge_colour,
                             edge_width,
                             rectangle->get_line_suppression_bitfield());
            }
            break;
        }

        case Type::OutputLine:
        {
            const auto line = std::static_pointer_cast<isobus::OutputLine>(object);
            const int width = object->get_width();
            const int height = object->get_height();
            const std::uint16_t line_color = line_colour(context, line->get_line_attributes(), fixed_colour(0xFFFF));
            const int width_pixels = line_width(context, line->get_line_attributes());
            // A line with width or height 0 is invisible (render_object()); any
            // other line is drawn with its full pen and clipped to its object
            // (AEF UT 13_1 data mask 1)
            if (width_pixels <= 0)
            {
                break;
            }
            // The line runs through the first and last pixel of its object, not one
            // pixel past it: a 1 px wide vertical line drawn to x + width came out
            // slanted, so grids looked broken (AEF UT 11_1 data mask 2).
            const int last_x = x + std::max(0, width - 1);
            const int last_y = y + std::max(0, height - 1);
            // The pen reaches pen/2 pixels before the centre and (pen-1)/2 after it; for
            // an even pen the extra pixel is before (AEF UT 13_1 data mask 2, pen 10)
            const int thickness_offset = width_pixels / 2;
            // Line art: one bit per VT pixel along the line, bit 15 first, repeating
            // (0xAAAA dotted grid in AEF UT 11_1 data mask 2)
            const std::uint16_t line_art = line_art_pattern(context, line->get_line_attributes());
            const auto draw_run = [&](bool horizontal, int length) {
                if (line_art == 0xFFFF)
                {
                    if (horizontal)
                    {
                        lcd_panel::fill_rect(x, y - thickness_offset, length, width_pixels, line_color);
                    }
                    else
                    {
                        lcd_panel::fill_rect(x - thickness_offset, y, width_pixels, length, line_color);
                    }
                    return;
                }
                // One bit per pen width along the line
                for (int step = 0, bit = 0; step < length; step += width_pixels, ++bit)
                {
                    if ((line_art & (0x8000U >> (bit % 16))) == 0U)
                    {
                        continue;
                    }
                    const int run = std::min(width_pixels, length - step);
                    if (horizontal)
                    {
                        lcd_panel::fill_rect(x + step, y - thickness_offset, run, width_pixels, line_color);
                    }
                    else
                    {
                        lcd_panel::fill_rect(x - thickness_offset, y + step, width_pixels, run, line_color);
                    }
                }
            };
            if (height <= 1)
            {
                // Horizontal: fill whole VT pixels, so it lines up with rectangles
                draw_run(true, std::max(1, width));
            }
            else if (width <= 1)
            {
                draw_run(false, std::max(1, height));
            }
            else
            {
                // Square pen centred on the line: its end squares lie inside the
                // object, so the ends are moved in by half the pen (AEF UT 13_1 data
                // mask 2: the thick line lies symmetric around a 1 px marker that
                // starts in the middle of its end squares). Where the pen is wider
                // than the object, the line runs through the middle and the clip
                // fills the object (data mask 1).
                const auto inset = [&](int start, int last, int &first_centre, int &last_centre) {
                    first_centre = start + thickness_offset;
                    last_centre = last - ((width_pixels - 1) / 2);
                    if (first_centre > last_centre)
                    {
                        first_centre = (start + last) / 2;
                        last_centre = first_centre;
                    }
                };
                int x0 = x;
                int x1 = last_x;
                int y0 = y;
                int y1 = last_y;
                inset(x, last_x, x0, x1);
                inset(y, last_y, y0, y1);
                if (line->get_line_direction() != isobus::OutputLine::LineDirection::TopLeftToBottomRight)
                {
                    std::swap(y0, y1);
                }
                if (line_art == 0xFFFF)
                {
                    // The ends cover their whole pen square also at a fractional scale
                    lcd_panel::draw_line_covering_ends(x0, y0, x1, y1, line_color, width_pixels);
                }
                else
                {
                    draw_line_art(x0, y0, x1, y1, line_color, width_pixels, line_art);
                }
            }
            break;
        }

        case Type::OutputEllipse:
            draw_ellipse(context, std::static_pointer_cast<isobus::OutputEllipse>(object), x, y);
            break;

        case Type::OutputPolygon:
            draw_polygon(context, std::static_pointer_cast<isobus::OutputPolygon>(object), x, y);
            break;

        case Type::PictureGraphic:
            draw_picture(context, std::static_pointer_cast<isobus::PictureGraphic>(object), x, y);
            break;

        case Type::ScaledGraphic:
            draw_scaled_graphic(context, std::static_pointer_cast<isobus::ScaledGraphicObject>(object), x, y);
            break;

        case Type::GraphicsContext:
            draw_graphics_context(context, std::static_pointer_cast<isobus::GraphicsContext>(object), x, y);
            break;

        case Type::ObjectPointer:
        {
            const auto pointer = std::static_pointer_cast<isobus::ObjectPointer>(object);
            render_object(context, find_object(context.object_tree, pointer->get_value()), x, y, depth + 1);
            break;
        }

        case Type::ExternalObjectPointer:
            render_external_object(context, std::static_pointer_cast<isobus::ExternalObjectPointer>(object), x, y, depth);
            break;

        case Type::WorkingSet:
        case Type::AuxiliaryFunctionType2:
        case Type::AuxiliaryInputType2:
            // A Working Set or Auxiliary Function/Input Type 2 placed in a
            // mask, Container, Button, Key or list shows as its designator
            draw_designator(context, object, x, y, depth);
            break;

        case Type::AuxiliaryControlDesignatorType2:
            draw_auxiliary_designator(context, std::static_pointer_cast<isobus::AuxiliaryControlDesignatorType2>(object), x, y, depth);
            break;

        default:
            break;
    }
}

// Objects that draw with palette colours and have no children. Scaled Graphic
// blends its own pixels.
bool draws_palette_colours(isobus::VirtualTerminalObjectType type)
{
    using Type = isobus::VirtualTerminalObjectType;
    switch (type)
    {
        case Type::InputBoolean:
        case Type::InputString:
        case Type::InputNumber:
        case Type::OutputString:
        case Type::OutputNumber:
        case Type::OutputLine:
        case Type::OutputRectangle:
        case Type::OutputEllipse:
        case Type::OutputPolygon:
        case Type::OutputMeter:
        case Type::OutputLinearBarGraph:
        case Type::OutputArchedBarGraph:
        case Type::PictureGraphic:
        case Type::GraphicsContext:
            return true;
        default:
            return false;
    }
}

// A background with text or a check mark on it
bool has_foreground(isobus::VirtualTerminalObjectType type)
{
    using Type = isobus::VirtualTerminalObjectType;
    return (type == Type::InputBoolean) || (type == Type::InputString) || (type == Type::InputNumber) ||
           (type == Type::OutputString) || (type == Type::OutputNumber);
}

// Draws an object's content; with non-opaque colours it is blended as a whole
// over the objects below it (4.6.13): where two parts of it overlap, only the
// upper one counts, like the border of a shape, which its fill leaves out
// (4.6.21). area is the visible part of the object in LCD pixels.
void draw_blended(RenderContext &context,
                  const std::shared_ptr<isobus::VTObject> &object,
                  int x,
                  int y,
                  int depth,
                  const lcd_panel::Rect &area)
{
    const std::size_t first_target = context.targets.size();
    lcd_panel::Rect band = area;
    while ((band.height > 0) && lcd_panel::begin_layer(band))
    {
        disabled_hatch_pending = false;
        alpha_colour_used = false;
        alpha_pass = AlphaPass::Colour;
        render_object_content(context, object, x, y, depth);
        if (!alpha_colour_used && (band.height == area.height))
        {
            // All opaque after all: drawn directly below. Not decided from one
            // band of several, as another one can hold the non-opaque part.
            alpha_pass = AlphaPass::None;
            lcd_panel::end_layer(false);
            break;
        }
        context.targets.resize(first_target);
        lcd_panel::next_layer_plane();
        alpha_pass = AlphaPass::Transmittance;
        render_object_content(context, object, x, y, depth);
        alpha_pass = AlphaPass::None;
        lcd_panel::end_layer(true);
        const int next = band.y + band.height;
        band = lcd_panel::Rect{ area.x, next, area.width, area.y + area.height - next };
        if (band.height <= 0)
        {
            if (disabled_hatch_pending)
            {
                draw_disabled_hatch(x, y, object->get_width(), object->get_height());
            }
            return;
        }
        context.targets.resize(first_target);
    }
    // Opaque, not visible, or no memory for the layer
    context.targets.resize(first_target);
    render_object_content(context, object, x, y, depth);
}

void render_object(RenderContext &context,
                   const std::shared_ptr<isobus::VTObject> &object,
                   int x,
                   int y,
                   int depth)
{
    if ((object == nullptr) || (depth > 20) || frame_should_stop())
    {
        return;
    }
    sync_picture_height(object);
    record_object_rect(context, object, x, y);
    const ObjectTiming timing(object);

    // An object with width or height 0 shows nothing: no background, border,
    // children, disabled hatching or focus frame (4.6.15, 4.6.17; AEF tests
    // 45079, 88185 and 91079). An input object stays navigable (4.6.17).
    const bool own_area = clips_to_own_area(object->get_object_type());
    if (own_area && ((object->get_width() == 0) || (object->get_height() == 0)))
    {
        return;
    }
    // The focus frame lies inside the object, so it is clipped like the rest
    if (own_area)
    {
        const ObjectClip clip(context, x, y, object->get_width(), object->get_height());
        if (!static_drawing && draws_palette_colours(object->get_object_type()) && has_alpha_colours(context))
        {
            const auto area = lcd_panel::get_clip_rect();
            if (has_foreground(object->get_object_type()))
            {
                const std::size_t first_target = context.targets.size();
                paint_part = PaintPart::Background;
                draw_blended(context, object, x, y, depth, area);
                context.targets.resize(first_target);
                paint_part = PaintPart::Foreground;
            }
            draw_blended(context, object, x, y, depth, area);
            paint_part = PaintPart::All;
        }
        else
        {
            render_object_content(context, object, x, y, depth);
        }
        draw_focus_frame_if_focused(context, object, x, y);
    }
    else
    {
        render_object_content(context, object, x, y, depth);
        draw_focus_frame_if_focused(context, object, x, y);
    }
}

void render_children(RenderContext &context,
                     const std::shared_ptr<isobus::VTObject> &parent,
                     int parent_x,
                     int parent_y,
                     int depth)
{
    for (std::uint16_t index = 0; index < parent->get_number_children(); ++index)
    {
        const auto child = find_object(context.object_tree, parent->get_child_id(index));
        render_object(context,
                      child,
                      parent_x + parent->get_child_x(index),
                      parent_y + parent->get_child_y(index),
                      depth);
    }
}

// Graphics Context drawing (ISO 11783-6 F.56) that needs the renderer: Draw
// Text and Draw VT Object. Both draw with the panel functions into an RGB565
// buffer of the affected canvas area and convert the result to palette indices.

struct PsramPixels
{
    explicit PsramPixels(std::size_t count) :
      pixels(static_cast<std::uint16_t *>(
        heap_caps_malloc_prefer(count * sizeof(std::uint16_t), 2, MALLOC_CAP_SPIRAM, MALLOC_CAP_DEFAULT)))
    {
    }
    ~PsramPixels()
    {
        heap_caps_free(pixels);
    }
    PsramPixels(const PsramPixels &) = delete;
    PsramPixels &operator=(const PsramPixels &) = delete;
    std::uint16_t *pixels;
};

// Area of a width x height rectangle at x, y that lies on the canvas.
bool canvas_region(const gc_canvas::Canvas &canvas, int x, int y, int width, int height, lcd_panel::Rect &region)
{
    const std::int64_t left = std::max<std::int64_t>(0, x);
    const std::int64_t top = std::max<std::int64_t>(0, y);
    const std::int64_t right = std::min<std::int64_t>(canvas.width, static_cast<std::int64_t>(x) + width);
    const std::int64_t bottom = std::min<std::int64_t>(canvas.height, static_cast<std::int64_t>(y) + height);
    if ((left >= right) || (top >= bottom))
    {
        return false;
    }
    region = { static_cast<int>(left), static_cast<int>(top), static_cast<int>(right - left), static_cast<int>(bottom - top) };
    return true;
}

// RGB565 colour back to a palette index of the canvas. A colour of the
// palette maps to its lowest index; that index is transparent when the canvas
// format cannot hold it (Table F.1, Draw VT Object). Other colours, from
// anti-aliased edges, take the closest colour the canvas can hold.
class PaletteMatcher
{
public:
    PaletteMatcher(const std::array<std::uint16_t, 256> &palette, int colour_limit) :
      palette_(palette), limit_(std::max(1, std::min(colour_limit, 256)))
    {
        for (int index = 255; index >= 0; --index)
        {
            cache_[palette_[static_cast<std::size_t>(index)]] = (index < limit_) ? index : gc_canvas::NO_COLOUR;
        }
    }

    int index_of(std::uint16_t value)
    {
        const auto found = cache_.find(value);
        if (found != cache_.end())
        {
            return found->second;
        }
        const auto channels = [](std::uint16_t rgb, int &red, int &green, int &blue) {
            red = ((rgb >> 11U) & 0x1FU) << 3U;
            green = ((rgb >> 5U) & 0x3FU) << 2U;
            blue = (rgb & 0x1FU) << 3U;
        };
        int red = 0;
        int green = 0;
        int blue = 0;
        channels(value, red, green, blue);
        int best = 0;
        int best_distance = 0x7FFFFFFF;
        for (int index = 0; index < limit_; ++index)
        {
            int candidate_red = 0;
            int candidate_green = 0;
            int candidate_blue = 0;
            channels(palette_[static_cast<std::size_t>(index)], candidate_red, candidate_green, candidate_blue);
            const int distance = (red - candidate_red) * (red - candidate_red) +
                                 (green - candidate_green) * (green - candidate_green) +
                                 (blue - candidate_blue) * (blue - candidate_blue);
            if (distance < best_distance)
            {
                best = index;
                best_distance = distance;
            }
        }
        cache_[value] = best;
        return best;
    }

private:
    const std::array<std::uint16_t, 256> &palette_;
    int limit_;
    std::map<std::uint16_t, int> cache_;
};

std::array<std::uint16_t, 256> working_set_palette(RenderContext &context)
{
    std::array<std::uint16_t, 256> palette{};
    for (int index = 0; index < 256; ++index)
    {
        palette[static_cast<std::size_t>(index)] = colour(context, static_cast<std::uint8_t>(index));
    }
    return palette;
}

// Size a VT object is drawn with by Draw VT Object. Masks and designators have
// no size attribute; they take the size this VT shows them with.
void drawable_extent(const std::shared_ptr<isobus::VTObject> &object, int &width, int &height)
{
    using Type = isobus::VirtualTerminalObjectType;
    const auto layout = current_layout();
    width = object->get_width();
    height = object->get_height();
    switch (object->get_object_type())
    {
        case Type::DataMask:
        case Type::AlarmMask:
            width = layout.data_mask_size;
            height = layout.data_mask_size;
            break;
        case Type::WorkingSet:
        case Type::Key:
        case Type::AuxiliaryFunctionType2:
        case Type::AuxiliaryInputType2:
            width = layout.soft_key_designator_size;
            height = layout.soft_key_designator_size;
            break;
        case Type::SoftKeyMask:
            width = layout.soft_key_designator_size;
            height = std::max(1, static_cast<int>(object->get_number_children())) * layout.soft_key_designator_size;
            break;
        case Type::WindowMask:
            // One Window Cell: the User-Layout Data Mask has 2 x 6 of them (B.19)
            if ((width <= 0) || (height <= 0))
            {
                width = layout.data_mask_size / 2;
                height = layout.data_mask_size / 6;
            }
            break;
        default:
            break;
    }
}

// Draws a VT object as Draw VT Object places it: masks and designators with
// their background and children, everything else as on a mask.
void render_drawable(RenderContext &context, const std::shared_ptr<isobus::VTObject> &object, int x, int y, int width, int height)
{
    using Type = isobus::VirtualTerminalObjectType;
    switch (object->get_object_type())
    {
        case Type::WorkingSet:
        case Type::DataMask:
        case Type::AlarmMask:
        case Type::WindowMask:
        case Type::Key:
        case Type::AuxiliaryFunctionType2:
        case Type::AuxiliaryInputType2:
        {
            const auto outer_clip = lcd_panel::get_clip_rect();
            lcd_panel::intersect_clip_rect(x, y, width, height);
            lcd_panel::fill_rect(x, y, width, height, colour(context, object->get_background_color()));
            render_children(context, object, x, y, 1);
            lcd_panel::restore_clip_rect(outer_clip);
            break;
        }

        case Type::SoftKeyMask:
        {
            // The keys one below the other, each in a designator cell
            const int cell = current_layout().soft_key_designator_size;
            lcd_panel::fill_rect(x, y, width, height, colour(context, object->get_background_color()));
            for (std::uint16_t index = 0; index < object->get_number_children(); ++index)
            {
                auto key = find_object(context.object_tree, object->get_child_id(index));
                if (key && (key->get_object_type() == Type::ObjectPointer))
                {
                    key = find_object(context.object_tree, std::static_pointer_cast<isobus::ObjectPointer>(key)->get_value());
                }
                if (key && (key->get_object_type() == Type::Key))
                {
                    render_drawable(context, key, x, y + index * cell, cell, cell);
                }
            }
            break;
        }

        default:
            render_object(context, object, x, y, 0);
            break;
    }
}

// Overlays kept per canvas, and the largest region kept
constexpr std::size_t MAX_CANVAS_OVERLAYS = 32;
constexpr std::size_t MAX_CANVAS_OVERLAY_PIXELS = 64U * 1024U;

// Canvases with Draw VT Object overlays, checked before every frame
std::vector<std::weak_ptr<vt_graphics_context::CanvasBuffer>> object_overlay_canvases;

// Copies a canvas region, row by row
std::vector<std::uint8_t> copy_canvas_region(const gc_canvas::Canvas &canvas, int x, int y, int width, int height)
{
    std::vector<std::uint8_t> pixels(static_cast<std::size_t>(width) * height);
    for (int row = 0; row < height; ++row)
    {
        std::copy_n(canvas.pixels + static_cast<std::size_t>(y + row) * canvas.width + x,
                    width,
                    pixels.begin() + static_cast<std::ptrdiff_t>(row) * width);
    }
    return pixels;
}

// Renders object at VT resolution at (x, y) into pixels (width x height
// RGB565), which hold what lies underneath. Not a part of the screen: no touch
// targets and no partial-redraw areas. Static drawing: flashing objects in their
// normal look, flashing bitmaps shown (Table F.1).
bool render_object_offscreen(RenderContext &context,
                             const std::shared_ptr<isobus::VTObject> &object,
                             int x,
                             int y,
                             int object_width,
                             int object_height,
                             std::uint16_t *pixels,
                             int width,
                             int height)
{
    std::vector<ScreenRect> ignored_targets;
    RenderContext object_context = {
        .working_set = context.working_set,
        .object_tree = context.object_tree,
        .data_mask_id = NULL_OBJECT_ID,
        .targets = ignored_targets,
    };
    const bool recording = recording_object_rects;
    recording_object_rects = false;
    if (lcd_panel::begin_offscreen(pixels, width, height) != ESP_OK)
    {
        recording_object_rects = recording;
        return false;
    }
    static_drawing = true;
    render_drawable(object_context, object, x, y, object_width, object_height);
    static_drawing = false;
    lcd_panel::end_offscreen();
    recording_object_rects = recording;
    return true;
}

// Draw VT Object: the object drawn onto the canvas at the graphics cursor with
// its current values. Transparent parts of it keep the canvas.
void draw_object_into_canvas(const vt_graphics_context::Operation &operation,
                             const std::shared_ptr<vt_graphics_context::CanvasBuffer> &buffer_of_canvas)
{
    gc_canvas::Canvas &canvas = buffer_of_canvas->canvas;
    const auto &working_set = operation.working_set;
    const ObjectTree &tree = working_set->get_object_tree();
    const auto object = find_object(tree, operation.draw.objectID);
    if (!object)
    {
        return;
    }
    int width = 0;
    int height = 0;
    drawable_extent(object, width, height);
    const int x = operation.draw.cursorBefore.x;
    const int y = operation.draw.cursorBefore.y;
    lcd_panel::Rect region;
    if (!canvas_region(canvas, x, y, width, height, region))
    {
        return;
    }
    const std::size_t count = static_cast<std::size_t>(region.width) * region.height;
    PsramPixels buffer(count);
    if (buffer.pixels == nullptr)
    {
        ESP_LOGW(TAG, "Graphics Context: no memory to draw object %u", static_cast<unsigned>(operation.draw.objectID));
        return;
    }
    std::vector<ScreenRect> ignored_targets;
    RenderContext context = {
        .working_set = working_set,
        .object_tree = tree,
        .data_mask_id = NULL_OBJECT_ID,
        .targets = ignored_targets,
    };
    const auto palette = working_set_palette(context);
    for (int row = 0; row < region.height; ++row)
    {
        const std::uint8_t *source = canvas.pixels + static_cast<std::size_t>(region.y + row) * canvas.width + region.x;
        std::uint16_t *destination = buffer.pixels + static_cast<std::size_t>(row) * region.width;
        for (int column = 0; column < region.width; ++column)
        {
            destination[column] = palette[source[column]];
        }
    }
    if (!render_object_offscreen(context, object, x - region.x, y - region.y, width, height,
                                 buffer.pixels, region.width, region.height))
    {
        ESP_LOGW(TAG, "Graphics Context: panel busy, object %u not drawn", static_cast<unsigned>(operation.draw.objectID));
        return;
    }

    // An 8-bit canvas holds every colour the object has; on a 1- or 4-bit
    // canvas the LCD rendering would show colours the canvas drops
    const bool keep_overlay = (canvas.colour_limit == 256) && (count <= MAX_CANVAS_OVERLAY_PIXELS);
    std::vector<std::uint8_t> before;
    if (keep_overlay)
    {
        before = copy_canvas_region(canvas, region.x, region.y, region.width, region.height);
    }
    PaletteMatcher matcher(palette, canvas.colour_limit);
    for (int row = 0; row < region.height; ++row)
    {
        std::uint8_t *target = canvas.pixels + static_cast<std::size_t>(region.y + row) * canvas.width + region.x;
        const std::uint16_t *drawn = buffer.pixels + static_cast<std::size_t>(row) * region.width;
        for (int column = 0; column < region.width; ++column)
        {
            if (drawn[column] == palette[target[column]])
            {
                continue;
            }
            const int index = matcher.index_of(drawn[column]);
            if (index != gc_canvas::NO_COLOUR)
            {
                target[column] = static_cast<std::uint8_t>(index);
            }
        }
    }
    if (!keep_overlay)
    {
        return;
    }
    auto &overlays = buffer_of_canvas->overlays;
    if (overlays.size() >= MAX_CANVAS_OVERLAYS)
    {
        overlays.erase(overlays.begin());
    }
    vt_graphics_context::CanvasOverlay overlay;
    overlay.x = region.x;
    overlay.y = region.y;
    overlay.width = region.width;
    overlay.height = region.height;
    overlay.text_x = x;
    overlay.text_y = y;
    overlay.object_id = operation.draw.objectID;
    overlay.object_width = width;
    overlay.object_height = height;
    overlay.drawn.assign(buffer.pixels, buffer.pixels + count);
    overlay.before = std::move(before);
    overlay.after = copy_canvas_region(canvas, region.x, region.y, region.width, region.height);
    overlays.push_back(std::move(overlay));
    const bool listed = std::any_of(object_overlay_canvases.begin(), object_overlay_canvases.end(),
                                    [&buffer_of_canvas](const std::weak_ptr<vt_graphics_context::CanvasBuffer> &entry) {
                                        return entry.lock() == buffer_of_canvas;
                                    });
    if (!listed)
    {
        object_overlay_canvases.push_back(buffer_of_canvas);
    }
}

// Drops the Draw VT Object overlays whose object no longer looks like when it
// was drawn (a changed value, attribute or palette): the canvas keeps the old
// look, the overlay would show the new one.
void check_object_overlays()
{
    for (auto entry = object_overlay_canvases.begin(); entry != object_overlay_canvases.end();)
    {
        const auto buffer = entry->lock();
        const auto working_set = buffer ? buffer->working_set.lock() : nullptr;
        const bool has_objects = buffer && std::any_of(buffer->overlays.begin(), buffer->overlays.end(),
                                                       [](const vt_graphics_context::CanvasOverlay &overlay) {
                                                           return overlay.object_id != 0xFFFF;
                                                       });
        if (!working_set || !has_objects)
        {
            entry = object_overlay_canvases.erase(entry);
            continue;
        }
        ++entry;
        const object_tree_lock::Guard tree_lock(working_set);
        const ObjectTree &tree = working_set->get_object_tree();
        std::vector<ScreenRect> ignored_targets;
        RenderContext context = {
            .working_set = working_set,
            .object_tree = tree,
            .data_mask_id = NULL_OBJECT_ID,
            .targets = ignored_targets,
        };
        const auto palette = working_set_palette(context);
        auto &overlays = buffer->overlays;
        overlays.erase(std::remove_if(overlays.begin(),
                                      overlays.end(),
                                      [&](const vt_graphics_context::CanvasOverlay &overlay) {
                                          if (overlay.object_id == 0xFFFF)
                                          {
                                              return false;
                                          }
                                          const auto object = find_object(tree, overlay.object_id);
                                          if (!object)
                                          {
                                              return true;
                                          }
                                          PsramPixels pixels(overlay.drawn.size());
                                          if (pixels.pixels == nullptr)
                                          {
                                              return true;
                                          }
                                          for (std::size_t index = 0; index < overlay.before.size(); ++index)
                                          {
                                              pixels.pixels[index] = palette[overlay.before[index]];
                                          }
                                          if (!render_object_offscreen(context, object, overlay.text_x - overlay.x,
                                                                       overlay.text_y - overlay.y, overlay.object_width,
                                                                       overlay.object_height, pixels.pixels,
                                                                       overlay.width, overlay.height))
                                          {
                                              return true;
                                          }
                                          return !std::equal(overlay.drawn.begin(), overlay.drawn.end(), pixels.pixels);
                                      }),
                       overlays.end());
    }
}

// Draw Text: the text in the Font Attributes object's font at the graphics
// cursor. The glyphs are rasterized like on the screen and a pixel is set
// where they cover at least half of it; opaque text has the background colour
// behind it over the text extent. Flashing is ignored (Table F.1); inverted
// exchanges the text and background colours (Table B.46).
void draw_text_into_canvas(const vt_graphics_context::Operation &operation, vt_graphics_context::CanvasBuffer &buffer_of_canvas)
{
    gc_canvas::Canvas &canvas = buffer_of_canvas.canvas;
    if (!operation.font)
    {
        return;
    }
    const auto font = font_shape(*operation.font);
    const std::string text = to_utf8(unicode_text(operation.draw.text, font.encoding));
    const int width = font.proportional ? static_cast<int>(std::lround(lcd_panel::proportional_text_width(text.c_str(), font.height))) :
                                          lcd_panel::text_length(text.c_str()) * font.width;
    const int x = operation.draw.cursorBefore.x;
    const int y = operation.draw.cursorBefore.y;
    lcd_panel::Rect region;
    if ((width <= 0) || !canvas_region(canvas, x, y, width, font.height, region))
    {
        return;
    }
    const std::size_t count = static_cast<std::size_t>(region.width) * region.height;
    PsramPixels buffer(count);
    if (buffer.pixels == nullptr)
    {
        ESP_LOGW(TAG, "Graphics Context: no memory to draw text");
        return;
    }
    std::fill_n(buffer.pixels, count, 0x0000);
    if (lcd_panel::begin_offscreen(buffer.pixels, region.width, region.height) != ESP_OK)
    {
        ESP_LOGW(TAG, "Graphics Context: panel busy, text not drawn");
        return;
    }
    const int text_x = x - region.x;
    const int text_y = y - region.y;
    if (font.proportional)
    {
        lcd_panel::draw_text_proportional(text_x, text_y, font.height, text.c_str(), 0xFFFF,
                                          font.bold, font.underlined, font.crossed_out, font.italic);
    }
    else
    {
        lcd_panel::draw_text_sized(text_x, text_y, font.width, font.height, text.c_str(), 0xFFFF,
                                   font.bold, font.underlined, font.crossed_out, lcd_panel::TextEncoding::UTF8, font.italic);
    }
    lcd_panel::end_offscreen();

    // White on black: the green channel is the coverage
    std::vector<std::uint8_t> coverage(count);
    for (std::size_t index = 0; index < count; ++index)
    {
        coverage[index] = static_cast<std::uint8_t>((((buffer.pixels[index] >> 5U) & 0x3FU) * 255U) / 63U);
    }
    int text_colour = operation.text_colour;
    int text_background = operation.text_background;
    if (vt_flash::text_look(font.style, false, true).inverted)
    {
        std::swap(text_colour, text_background);
    }
    const int overlay_background = operation.draw.transparent ? gc_canvas::NO_COLOUR : text_background;
    const auto copy_region = [&canvas, &region]() {
        return copy_canvas_region(canvas, region.x, region.y, region.width, region.height);
    };
    std::vector<std::uint8_t> before = copy_region();
    gc_canvas::draw_coverage(canvas,
                             region.x,
                             region.y,
                             region.width,
                             region.height,
                             coverage.data(),
                             text_colour,
                             overlay_background);
    if ((text_colour == gc_canvas::NO_COLOUR) || (count > MAX_CANVAS_OVERLAY_PIXELS))
    {
        return;
    }
    auto &overlays = buffer_of_canvas.overlays;
    if (overlays.size() >= MAX_CANVAS_OVERLAYS)
    {
        overlays.erase(overlays.begin());
    }
    vt_graphics_context::CanvasOverlay overlay;
    overlay.x = region.x;
    overlay.y = region.y;
    overlay.width = region.width;
    overlay.height = region.height;
    overlay.text_x = x;
    overlay.text_y = y;
    overlay.text = text;
    overlay.character_width = font.width;
    overlay.character_height = font.height;
    overlay.proportional = font.proportional;
    overlay.bold = font.bold;
    overlay.underlined = font.underlined;
    overlay.crossed_out = font.crossed_out;
    overlay.italic = font.italic;
    overlay.text_colour = text_colour;
    overlay.background = overlay_background;
    overlay.before = std::move(before);
    overlay.after = copy_region();
    overlays.push_back(std::move(overlay));
}

// Drops the overlays whose canvas pixels were drawn over since.
void prune_overlays(vt_graphics_context::CanvasBuffer &buffer)
{
    const auto &canvas = buffer.canvas;
    auto &overlays = buffer.overlays;
    overlays.erase(std::remove_if(overlays.begin(),
                                  overlays.end(),
                                  [&canvas](const vt_graphics_context::CanvasOverlay &overlay) {
                                      if ((canvas.pixels == nullptr) ||
                                          (overlay.x + overlay.width > canvas.width) ||
                                          (overlay.y + overlay.height > canvas.height))
                                      {
                                          return true;
                                      }
                                      for (int row = 0; row < overlay.height; ++row)
                                      {
                                          if (!std::equal(overlay.after.begin() + static_cast<std::ptrdiff_t>(row) * overlay.width,
                                                          overlay.after.begin() + static_cast<std::ptrdiff_t>(row + 1) * overlay.width,
                                                          canvas.pixels + static_cast<std::size_t>(overlay.y + row) * canvas.width + overlay.x))
                                          {
                                              return true;
                                          }
                                      }
                                      return false;
                                  }),
                   overlays.end());
}

// Applies the queued Graphics Context drawing in order; scene_mutex is held.
void apply_graphics_context_operations_locked()
{
    vt_graphic_cache::purge();
    check_object_overlays();
    auto operations = vt_graphics_context::take_operations();
    for (const auto &operation : operations)
    {
        // The drawing working set need not be among those the render task locked
        const object_tree_lock::Guard tree(operation.working_set);
        const auto buffer = vt_graphics_context::canvas_of(operation.object, operation.working_set);
        if (!buffer)
        {
            continue;
        }
        if (vt_graphics_context::apply_raster_operation(operation, *buffer))
        {
            if (!buffer->overlays.empty())
            {
                prune_overlays(*buffer);
            }
            continue;
        }
        switch (operation.draw.subCommand)
        {
            case vt_graphics_context::SubCommand::DrawText:
                prune_overlays(*buffer);
                draw_text_into_canvas(operation, *buffer);
                continue;
            case vt_graphics_context::SubCommand::DrawVTObject:
                draw_object_into_canvas(operation, buffer);
                break;
            default:
                break;
        }
        prune_overlays(*buffer);
    }
}

// Previous/next page keys in the last two soft key slots (bottom of the left
// column). A key without a page in its direction is drawn disabled and has no
// touch target; it keeps its place (ISO 11783-6 4.5.3.5).
void render_soft_key_navigation(RenderContext &context,
                                std::uint16_t background,
                                std::uint16_t page,
                                std::uint16_t page_count)
{
    const auto layout = current_layout();
    for (int navigation = 0; navigation < SOFT_KEY_NAVIGATION_SLOTS; ++navigation)
    {
        const int slot = SOFT_KEY_PAGE_SIZE + navigation;
        const int logical_column = slot / SOFT_KEY_ROWS;
        const int row = slot % SOFT_KEY_ROWS;
        const int x = layout.soft_key_x + (SOFT_KEY_COLUMNS - 1 - logical_column) * layout.soft_key_width;
        const int y = row * layout.soft_key_height;
        const bool next = (navigation == 1);
        const bool enabled = next ? (page + 1U < page_count) : (page > 0U);
        const std::uint16_t face = enabled ? 0xC618 : 0x8410;
        const std::uint16_t arrow = enabled ? 0x0000 : 0x6B4D;
        (void)background;
        lcd_panel::fill_rect(x + CONTROL_PADDING,
                             y + CONTROL_PADDING,
                             layout.soft_key_width - 2 * CONTROL_PADDING,
                             layout.soft_key_height - 2 * CONTROL_PADDING,
                             face);
        draw_outline(x + CONTROL_PADDING,
                     y + CONTROL_PADDING,
                     layout.soft_key_width - 2 * CONTROL_PADDING,
                     layout.soft_key_height - 2 * CONTROL_PADDING,
                     0x0000,
                     1);
        // Triangle pointing up (previous page) or down (next page).
        const int centre_x = x + layout.soft_key_width / 2;
        const int half_height = layout.soft_key_height / 5;
        const int top = y + layout.soft_key_height / 2 - half_height;
        for (int line = 0; line < 2 * half_height; ++line)
        {
            const int half_width = next ? (2 * half_height - line) : (line + 1);
            lcd_panel::fill_rect(centre_x - half_width, top + line, 2 * half_width, 1, arrow);
        }
        if (enabled)
        {
            context.targets.push_back({
                .x = screen_x(x),
                .y = screen_y(y),
                .width = screen_width(x, layout.soft_key_width),
                .height = screen_height(y, layout.soft_key_height),
                .target = {
                    .kind = vt_scene_renderer::HitKind::Terminal,
                    .terminal_action = next ? vt_scene_renderer::TerminalAction::SoftKeyPageNext :
                                              vt_scene_renderer::TerminalAction::SoftKeyPagePrevious,
                },
            });
        }
    }
}

// Draws a Key in a soft key place (slot 0-5 right column top down, 6-11 left
// column) with its touch target. Its parent is the Soft Key Mask or, on the
// User-Layout Soft Key Mask, its Key Group.
// The soft key column keeps the rounded-down pixel grid it had before VT
// coordinates were rounded to the nearest pixel: the AEF IVA crops each soft
// key from the screen at that grid (key border at the crop origin, e.g.
// 1150,136 for the second key); one pixel further its OCR fails (32561,
// 32563, 64835).
class SoftKeyRounding
{
public:
    SoftKeyRounding() : previous(lcd_panel::set_view_rounding(false)) {}
    ~SoftKeyRounding() { lcd_panel::set_view_rounding(previous); }
    SoftKeyRounding(const SoftKeyRounding &) = delete;
    SoftKeyRounding &operator=(const SoftKeyRounding &) = delete;

private:
    const bool previous;
};

void draw_key(RenderContext &context,
              const std::shared_ptr<isobus::VTObject> &key,
              int slot,
              std::uint16_t parent_id,
              std::uint16_t key_background,
              std::uint16_t surround_background)
{
    const SoftKeyRounding rounding;
    const auto layout = current_layout();
    const int logical_column = slot / SOFT_KEY_ROWS;
    const int row = slot % SOFT_KEY_ROWS;
    const int visual_column = SOFT_KEY_COLUMNS - 1 - logical_column;
    const int x = layout.soft_key_x + visual_column * layout.soft_key_width;
    const int y = row * layout.soft_key_height;
    const int designator_x = x + (layout.soft_key_width - layout.soft_key_designator_size) / 2;
    const int designator_y = y + (layout.soft_key_height - layout.soft_key_designator_size) / 2;
    const auto key_object = std::static_pointer_cast<isobus::Key>(key);
    const bool key_pressed = is_pressed(context, key->get_id());
    // A Full designator covers the key up to the next one
    const int key_padding = (layout.soft_key_size == mask_layout::SoftKeySize::Full) ? 0 : CONTROL_PADDING;
    // The key face is laid out in screen pixels from the top left cell edge
    // on the scaled grid, CONTROL_PADDING screen pixels in, and has the same
    // size in every cell: the narrowest cell minus the padding on both sides.
    // The AEF IVA wants a 60 x 60 key at least 60 x 2.1167 = 127 px from its
    // first to its last pixel (90137) and detects it at no more than 127 + 1
    // (90140), so on the JC8012 every face is 129 px (128 from first to last
    // pixel), with 4 or 5 px between the faces.
    // The faces are set apart by the background around them. If that has the
    // key colour, the gap is drawn in black or white instead, whichever
    // contrasts more, so the keys stay visibly separate (90137 finds no
    // separation otherwise).
    {
        const int padding = key_padding;
        const int cell_left = screen_x(x);
        const int cell_top = screen_y(y);
        // Without padding the face ends where the next cell starts
        const int face_width = (padding == 0) ?
                                   screen_x(x + layout.soft_key_width) - cell_left :
                                   layout.soft_key_width * layout.scale_numerator / layout.scale_denominator - 2 * padding;
        const int face_height = (padding == 0) ?
                                    screen_y(y + layout.soft_key_height) - cell_top :
                                    layout.soft_key_height * layout.scale_numerator / layout.scale_denominator - 2 * padding;
        lcd_panel::set_view_transform(0, 0, 1, 1);
        if (key_background == surround_background)
        {
            lcd_panel::fill_rect(cell_left,
                                 cell_top,
                                 screen_x(x + layout.soft_key_width) - cell_left,
                                 screen_y(y + layout.soft_key_height) - cell_top,
                                 contrasting_text_colour(key_background));
        }
        lcd_panel::fill_rect(cell_left + padding, cell_top + padding, face_width, face_height, key_background);
        lcd_panel::set_view_transform(layout.screen_x, 0, layout.scale_numerator, layout.scale_denominator);
    }
    // A released Key is a plain area in its background colour, set apart from
    // its neighbours only by the soft key mask background in the padding: the
    // AEF IVA checks the keys for pure colours (90140, "Image is not pure BGR",
    // first with the bevel shades, then with the black outline). A held Key
    // gets the outline and the sunken bevel.
    if (key_pressed)
    {
        draw_outline(x + key_padding,
                     y + key_padding,
                     layout.soft_key_width - 2 * key_padding,
                     layout.soft_key_height - 2 * key_padding,
                     0x0000,
                     1);
        draw_bevel(x + key_padding + 1,
                   y + key_padding + 1,
                   layout.soft_key_width - 2 * key_padding - 2,
                   layout.soft_key_height - 2 * key_padding - 2,
                   key_background,
                   true);
    }
    add_target(context,
               x,
               y,
               layout.soft_key_width,
               layout.soft_key_height,
               vt_scene_renderer::HitKind::SoftKey,
               key->get_id(),
               key_object->get_key_code(),
               parent_id);
    if (!context.targets.empty() && (context.targets.back().target.kind == vt_scene_renderer::HitKind::SoftKey) &&
        (context.targets.back().target.object_id == key->get_id()))
    {
        context.targets.back().target.background = key_background;
    }
    if (recording_object_rects)
    {
        record_rect(key->get_id(), lcd_panel::to_lcd_rect(x, y, layout.soft_key_width, layout.soft_key_height));
    }
    set_logical_clip(x + key_padding,
                     y + key_padding,
                     layout.soft_key_width - 2 * key_padding,
                     layout.soft_key_height - 2 * key_padding);
    const int inner_screen_x = screen_x(x + key_padding);
    const int inner_screen_y = screen_y(y + key_padding);
    const int inner_screen_width = screen_width(x + key_padding,
                                                layout.soft_key_width - 2 * key_padding);
    const int inner_screen_height = screen_height(y + key_padding,
                                                  layout.soft_key_height - 2 * key_padding);
    const int designator_screen_size = std::max(1, std::min(inner_screen_width, inner_screen_height));
    const int designator_screen_x = inner_screen_x + (inner_screen_width - designator_screen_size) / 2;
    const int designator_screen_y = inner_screen_y + (inner_screen_height - designator_screen_size) / 2;
    // A held Key is drawn sunken; its designator moves right and down with it.
    const int sunken_offset = key_pressed ? std::max(1, screen_width(x, BEVEL_OFFSET_WHEN_SUNKEN)) : 0;
    const int designator_offset_x = designator_screen_x + sunken_offset -
                                    designator_x * designator_screen_size / layout.soft_key_designator_size;
    const int designator_offset_y = designator_screen_y + sunken_offset -
                                    designator_y * designator_screen_size / layout.soft_key_designator_size;
    if ((layout.soft_key_size == mask_layout::SoftKeySize::Small) && !layout.unscaled)
    {
        lcd_panel::set_view_transform(designator_offset_x,
                                      designator_offset_y,
                                      designator_screen_size,
                                      layout.soft_key_designator_size);
    }
    else
    {
        // Same scale as the data mask, 1:1 if the mask is
        lcd_panel::set_view_transform(layout.screen_x + sunken_offset,
                                      sunken_offset,
                                      layout.scale_numerator,
                                      layout.scale_denominator);
    }
    lcd_panel::set_clip_rect(inner_screen_x,
                             inner_screen_y,
                             inner_screen_width,
                             inner_screen_height);
    render_children(context, key, designator_x, designator_y, 1);
    lcd_panel::set_view_transform(layout.screen_x,
                                  0,
                                  layout.scale_numerator,
                                  layout.scale_denominator);
    set_logical_clip(layout.soft_key_x,
                     0,
                     SOFT_KEY_COLUMNS * layout.soft_key_width,
                     layout.data_mask_size);
}

// A child of a Soft Key Mask or Key Group: a Key of this working set, or one of
// another working set shown by an External Object Pointer
struct KeyReference
{
    std::shared_ptr<isobus::VTObject> key; ///< Null for an empty place
    isobus::VirtualTerminalServer::ExternalObject external; ///< Without object for an own Key
};

KeyReference find_key(const RenderContext &context, std::uint16_t object_id)
{
    KeyReference result;
    auto object = resolve_object_pointer_chain(context.object_tree, find_object(context.object_tree, object_id));
    if (object && (object->get_object_type() == isobus::VirtualTerminalObjectType::ExternalObjectPointer))
    {
        const auto pointer = std::static_pointer_cast<isobus::ExternalObjectPointer>(object);
        object = find_external_object(context, *pointer, isobus::VirtualTerminalObjectType::SoftKeyMask, result.external) ?
                   result.external.object :
                   resolve_object_pointer_chain(context.object_tree,
                                                find_object(context.object_tree, pointer->get_default_object_id()));
    }
    if (object && (object->get_object_type() == isobus::VirtualTerminalObjectType::Key))
    {
        result.key = object;
    }
    return result;
}

// Calls draw(context, parent object ID) with the context of the Key's owner
template <typename Draw>
void draw_in_key_context(RenderContext &context, const KeyReference &reference, std::uint16_t parent_id, const Draw &draw)
{
    if (!reference.external.object)
    {
        draw(context, parent_id);
        return;
    }
    const ExternalOwnerScope scope(reference.external.workingSet);
    auto owner_context = external_context(context, reference.external);
    draw(owner_context, reference.external.definitionObjectID);
}

void render_soft_keys(RenderContext &context, const std::shared_ptr<isobus::VTObject> &soft_key_mask)
{
    const SoftKeyRounding rounding;
    const auto layout = current_layout();
    static std::uint16_t logged_mask_id = NULL_OBJECT_ID;
    static std::uint16_t logged_visible_designators = 0;
    std::uint16_t visible_designators = 0;
    const std::uint16_t background = colour(context, soft_key_mask->get_background_color());
    lcd_panel::fill_rect(layout.soft_key_x,
                         0,
                         SOFT_KEY_COLUMNS * layout.soft_key_width,
                         layout.data_mask_size,
                         background);

    // A NULL reference keeps its place, except at the end of the list (ISO 11783-6 4.5.3.5).
    std::uint16_t count = std::min<std::uint16_t>(soft_key_mask->get_number_children(), MAXIMUM_VIRTUAL_SOFT_KEYS);
    while (count > 0)
    {
        if (find_key(context, soft_key_mask->get_child_id(count - 1U)).key)
        {
            break;
        }
        --count;
    }
    // Two working sets can use the same object ID for their Soft Key Masks
    const std::uint64_t owner = working_set_name(context.working_set);
    const bool other_owner = soft_key_page_owner.exchange(owner) != owner;
    if ((soft_key_page_mask_id.exchange(soft_key_mask->get_id()) != soft_key_mask->get_id()) || other_owner)
    {
        soft_key_page.store(0);
    }
    const bool paged = count > SOFT_KEY_SLOTS;
    const std::uint16_t page_size = paged ? SOFT_KEY_PAGE_SIZE : SOFT_KEY_SLOTS;
    const std::uint16_t page_count = paged ? static_cast<std::uint16_t>((count + page_size - 1U) / page_size) : 1U;
    const std::uint16_t page = std::min<std::uint16_t>(soft_key_page.load(), page_count - 1U);
    soft_key_page.store(page);
    for (std::uint16_t slot = 0; slot < page_size; ++slot)
    {
        const std::uint16_t index = static_cast<std::uint16_t>(page * page_size + slot);
        if (index >= count)
        {
            break;
        }
        const auto reference = find_key(context, soft_key_mask->get_child_id(index));
        if (!reference.key)
        {
            continue;
        }
        draw_in_key_context(context, reference, context.data_mask_id, [&](RenderContext &key_context, std::uint16_t parent_id) {
            const auto &key = reference.key;
            for (std::uint16_t child_index = 0; child_index < key->get_number_children(); ++child_index)
            {
                if (resolve_object_pointer_chain(key_context.object_tree,
                                                 find_object(key_context.object_tree, key->get_child_id(child_index))))
                {
                    ++visible_designators;
                }
            }
            draw_key(key_context, key, slot, parent_id, colour_over(key_context, key->get_background_color(), background), background);
        });
    }
    if (paged)
    {
        render_soft_key_navigation(context, background, page, page_count);
    }
    if ((logged_mask_id != soft_key_mask->get_id()) ||
        (logged_visible_designators != visible_designators))
    {
        ESP_LOGI(TAG, "Soft key mask %u: %u keys, %u visible designators",
                 soft_key_mask->get_id(),
                 static_cast<unsigned>(count),
                 static_cast<unsigned>(visible_designators));
        logged_mask_id = soft_key_mask->get_id();
        logged_visible_designators = visible_designators;
    }
}

int fitted_character_width(const char *text, int available)
{
    return std::clamp(available / std::max(1, lcd_panel::text_length(text)), 6, 12);
}

void draw_fitted_text(int x, int y, int character_width, const char *text, std::uint16_t color)
{
    // Same cell height and capital position as lcd_panel::draw_text() at scale 2.
    lcd_panel::draw_text_sized(x, y - 4, character_width, 23, text, color, false, false, false,
                               lcd_panel::TextEncoding::UTF8);
}

// Texts of the working set bar are in data mask pixels. On an 800 px mask the
// small cells would be hard to read, so there they are as wide as fits.
int bar_character_width(const VTLayout &layout, const char *text)
{
    return (layout.data_mask_size < 800) ? 6 :
                                           fitted_character_width(text, layout.working_set_bar_width - 4 * CONTROL_PADDING);
}

void draw_bar_text(const VTLayout &layout, int x, int y, const char *text, std::uint16_t color)
{
    if (layout.data_mask_size < 800)
    {
        lcd_panel::draw_text(x, y, 1, text, color);
    }
    else
    {
        draw_fitted_text(x, y, bar_character_width(layout, text), text, color);
    }
}

// The working set selector left of the data mask. After the working sets comes
// the slot that opens the User-Layout screen, if there is room for it.
void render_working_set_bar(
    std::vector<ScreenRect> &targets,
    std::uint64_t active_name,
    std::uint16_t data_mask_id,
    const std::vector<std::shared_ptr<isobus::VirtualTerminalServerManagedWorkingSet>> &working_sets,
    bool user_layout_active)
{
    const auto layout = current_layout();
    lcd_panel::fill_rect(VT_ORIGIN_X,
                         0,
                         layout.working_set_bar_width,
                         layout.data_mask_size,
                         CHROME_DARK);
    const std::size_t slots = static_cast<std::size_t>(layout.data_mask_size / layout.working_set_slot_height);
    const std::size_t count = std::min<std::size_t>(working_sets.size(), slots);
    for (std::size_t index = 0; index < count; ++index)
    {
        const auto &working_set = working_sets[index];
        if (!working_set || !working_set->get_control_function())
        {
            continue;
        }
        const int y = static_cast<int>(index) * layout.working_set_slot_height;
        const std::uint64_t name = working_set->get_control_function()->get_NAME().get_full_name();
        const bool active = name == active_name;
        // A suspended working set gets a red frame, never the green one of the active working set
        const bool suspended = static_cast<bool>(suspension_of(name));
        lcd_panel::fill_rect(VT_ORIGIN_X + CONTROL_PADDING,
                             y + CONTROL_PADDING,
                             layout.working_set_bar_width - 2 * CONTROL_PADDING,
                             layout.working_set_slot_height - 2 * CONTROL_PADDING,
                             CHROME_DARK);
        draw_outline(VT_ORIGIN_X + CONTROL_PADDING,
                     y + CONTROL_PADDING,
                     layout.working_set_bar_width - 2 * CONTROL_PADDING,
                     layout.working_set_slot_height - 2 * CONTROL_PADDING,
                     suspended ? CHROME_FAULT : (active ? CHROME_ACTIVE : CHROME_BORDER),
                     (suspended || active) ? 3 : 1);

        const auto working_set_object = working_set->get_working_set_object();
        if (suspended)
        {
            // Warning triangle with "!", drawn as lines, then the address and the short reason
            const int centre_x = VT_ORIGIN_X + layout.working_set_bar_width / 2;
            const int top = y + CONTROL_PADDING + 6;
            constexpr int TRIANGLE_HALF_WIDTH = 12;
            constexpr int TRIANGLE_HEIGHT = 20;
            lcd_panel::draw_line(centre_x, top, centre_x - TRIANGLE_HALF_WIDTH, top + TRIANGLE_HEIGHT, CHROME_WARNING, 2);
            lcd_panel::draw_line(centre_x, top, centre_x + TRIANGLE_HALF_WIDTH, top + TRIANGLE_HEIGHT, CHROME_WARNING, 2);
            lcd_panel::draw_line(centre_x - TRIANGLE_HALF_WIDTH, top + TRIANGLE_HEIGHT, centre_x + TRIANGLE_HALF_WIDTH, top + TRIANGLE_HEIGHT, CHROME_WARNING, 2);
            lcd_panel::fill_rect(centre_x - 1, top + 6, 2, 8, CHROME_WARNING);
            lcd_panel::fill_rect(centre_x - 1, top + 16, 2, 2, CHROME_WARNING);

            char address[16];
            std::snprintf(address,
                          sizeof(address),
                          "SA %u",
                          static_cast<unsigned>(working_set->get_control_function()->get_address()));
            const auto lines = suspension_short_lines();
            const int text_x = VT_ORIGIN_X + CONTROL_PADDING + 2;
            const int text_top = top + TRIANGLE_HEIGHT + 10;
            const int line_height = std::max(12, (layout.working_set_slot_height - (text_top - y) - CONTROL_PADDING) / 3);
            draw_bar_text(layout, text_x, text_top, address, CHROME_TEXT);
            draw_bar_text(layout, text_x, text_top + line_height, lines.first.c_str(), CHROME_FAULT);
            draw_bar_text(layout, text_x, text_top + 2 * line_height, lines.second.c_str(), CHROME_FAULT);
        }
        else if (working_set_object)
        {
            RenderContext icon_context = {
                .working_set = working_set,
                .object_tree = working_set->get_object_tree(),
                .data_mask_id = data_mask_id,
                .targets = targets,
            };
            set_logical_clip(VT_ORIGIN_X + CONTROL_PADDING,
                             y + CONTROL_PADDING,
                             layout.working_set_bar_width - 2 * CONTROL_PADDING,
                             layout.working_set_slot_height - 2 * CONTROL_PADDING);
            const int field_left = screen_x(VT_ORIGIN_X + CONTROL_PADDING);
            const int field_top = screen_y(y + CONTROL_PADDING);
            const int field_width = screen_width(VT_ORIGIN_X + CONTROL_PADDING,
                                                 layout.working_set_bar_width - 2 * CONTROL_PADDING);
            const int field_height = screen_height(y + CONTROL_PADDING,
                                                   layout.working_set_slot_height - 2 * CONTROL_PADDING);
            int icon_left = 0;
            int icon_top = 0;
            int icon_right = std::max(1, layout.soft_key_designator_size);
            int icon_bottom = icon_right;
            // A working-set picture can exceed the nominal soft-key canvas.
            // Fit its displayed dimensions, including the child offset.
            for (std::uint16_t child_index = 0; child_index < working_set_object->get_number_children(); ++child_index)
            {
                const auto child = resolve_object_pointer_chain(icon_context.object_tree,
                    find_object(icon_context.object_tree, working_set_object->get_child_id(child_index)));
                if (child && ((child->get_object_type() == isobus::VirtualTerminalObjectType::PictureGraphic) ||
                              (child->get_object_type() == isobus::VirtualTerminalObjectType::ScaledGraphic)))
                {
                    sync_picture_height(child);
                    const auto &picture = child;
                    const int x = working_set_object->get_child_x(child_index);
                    const int y = working_set_object->get_child_y(child_index);
                    icon_left = std::min(icon_left, x);
                    icon_top = std::min(icon_top, y);
                    icon_right = std::max(icon_right, x + static_cast<int>(picture->get_width()));
                    icon_bottom = std::max(icon_bottom, y + static_cast<int>(picture->get_height()));
                }
            }
            const int icon_canvas = std::max(icon_right - icon_left, icon_bottom - icon_top);
            // Keep a small physical-pixel safety margin. Some pools draw exactly on
            // the 60 x 60 designator boundary and bilinear scaling otherwise clips
            // the last row/column (visible as the missing edge of the machine icon).
            constexpr int ICON_SAFE_MARGIN = 10;
            const int icon_scale_numerator = std::max(1, std::min(field_width, field_height) - ICON_SAFE_MARGIN);
            const int icon_scale_denominator = icon_canvas;
            const int drawn_size = icon_canvas * icon_scale_numerator / icon_scale_denominator;
            const int icon_offset_x = field_left + (field_width - drawn_size) / 2;
            const int icon_offset_y = field_top + (field_height - drawn_size) / 2;

            fill_with_colour(icon_context,
                             VT_ORIGIN_X + CONTROL_PADDING,
                             y + CONTROL_PADDING,
                             layout.working_set_bar_width - 2 * CONTROL_PADDING,
                             layout.working_set_slot_height - 2 * CONTROL_PADDING,
                             working_set_object->get_background_color());
            lcd_panel::set_clip_rect(field_left, field_top, field_width, field_height);
            lcd_panel::set_view_transform_xy(icon_offset_x,
                                             icon_offset_y,
                                             icon_scale_numerator,
                                             icon_scale_denominator,
                                             icon_scale_numerator,
                                             icon_scale_denominator);
            render_children(icon_context, working_set_object,
                            -icon_left + (icon_canvas - (icon_right - icon_left)) / 2,
                            -icon_top + (icon_canvas - (icon_bottom - icon_top)) / 2, 1);
            lcd_panel::set_view_transform(layout.screen_x,
                                          0,
                                          layout.scale_numerator,
                                          layout.scale_denominator);
            set_logical_clip(VT_ORIGIN_X,
                             0,
                             layout.working_set_bar_width,
                             layout.data_mask_size);
        }
        else
        {
            char address[16];
            std::snprintf(address,
                          sizeof(address),
                          "SA %u",
                          static_cast<unsigned>(working_set->get_control_function()->get_address()));
            lcd_panel::draw_text(VT_ORIGIN_X + CONTROL_PADDING, y + 34, 2, address, CHROME_TEXT);
            draw_bar_text(layout, VT_ORIGIN_X + CONTROL_PADDING, y + 58, tr(Txt::WorkingSetNoPool), CHROME_BORDER);
        }

        // A suspended tile shows the reason when tapped
        if (working_set_object || suspended)
        {
            targets.push_back({
                .x = screen_x(VT_ORIGIN_X),
                .y = screen_y(y),
                .width = screen_width(VT_ORIGIN_X, layout.working_set_bar_width),
                .height = screen_height(y, layout.working_set_slot_height),
                .target = {
                    .kind = vt_scene_renderer::HitKind::WorkingSet,
                    .working_set_name = name,
                },
            });
        }
    }
    if (count < slots)
    {
        const int y = static_cast<int>(count) * layout.working_set_slot_height;
        const int inner_width = layout.working_set_bar_width - 2 * CONTROL_PADDING;
        const int inner_height = layout.working_set_slot_height - 2 * CONTROL_PADDING;
        lcd_panel::fill_rect(VT_ORIGIN_X + CONTROL_PADDING, y + CONTROL_PADDING, inner_width, inner_height,
                             CHROME_BACKGROUND);
        // A 2 x 3 grid of cells as the symbol of the User-Layout screen.
        const int symbol_width = inner_width / 2;
        const int symbol_height = inner_height / 2;
        const int symbol_x = VT_ORIGIN_X + CONTROL_PADDING + (inner_width - symbol_width) / 2;
        const int symbol_y = y + CONTROL_PADDING + inner_height / 8;
        for (int cell = 0; cell < 6; ++cell)
        {
            draw_outline(symbol_x + (cell % 2) * symbol_width / 2,
                         symbol_y + (cell / 2) * symbol_height / 3,
                         symbol_width / 2,
                         symbol_height / 3,
                         CHROME_TEXT,
                         1);
        }
        const char *label = tr(Txt::UserLayoutShort);
        const int label_width = lcd_panel::text_length(label) * bar_character_width(layout, label);
        draw_bar_text(layout,
                      VT_ORIGIN_X + CONTROL_PADDING + std::max(0, (inner_width - label_width) / 2),
                      symbol_y + symbol_height + inner_height / 12,
                      label,
                      CHROME_TEXT);
        draw_outline(VT_ORIGIN_X + CONTROL_PADDING, y + CONTROL_PADDING, inner_width, inner_height,
                     user_layout_active ? CHROME_ACTIVE : CHROME_BORDER, user_layout_active ? 3 : 1);
        if (!user_layout_active)
        {
            targets.push_back({
                .x = screen_x(VT_ORIGIN_X),
                .y = screen_y(y),
                .width = screen_width(VT_ORIGIN_X, layout.working_set_bar_width),
                .height = screen_height(y, layout.working_set_slot_height),
                .target = {
                    .kind = vt_scene_renderer::HitKind::Terminal,
                    .terminal_action = vt_scene_renderer::TerminalAction::OpenUserLayout,
                },
            });
        }
    }
}

std::shared_ptr<isobus::VTObject> active_data_mask(const ObjectTree &tree,
                                                    const std::shared_ptr<isobus::VirtualTerminalServerManagedWorkingSet> &working_set)
{
    const auto working_set_object = working_set->get_working_set_object();
    if ((working_set_object != nullptr) && (working_set_object->get_object_type() == isobus::VirtualTerminalObjectType::WorkingSet))
    {
        const auto mask = find_object(tree, std::static_pointer_cast<isobus::WorkingSet>(working_set_object)->get_active_mask());
        if ((mask != nullptr) && ((mask->get_object_type() == isobus::VirtualTerminalObjectType::DataMask) ||
                                  (mask->get_object_type() == isobus::VirtualTerminalObjectType::AlarmMask)))
        {
            return mask;
        }
    }

    for (const auto &[id, object] : tree)
    {
        (void)id;
        if ((object != nullptr) && (object->get_object_type() == isobus::VirtualTerminalObjectType::DataMask))
        {
            return object;
        }
    }
    return nullptr;
}

void add_screen_target(std::vector<ScreenRect> &targets,
                       int x,
                       int y,
                       int width,
                       int height,
                       vt_scene_renderer::TerminalAction action)
{
    targets.push_back({
        .x = lcd_panel::to_lcd_x(x),
        .y = lcd_panel::to_lcd_y(y),
        .width = lcd_panel::to_lcd_x(x + width) - lcd_panel::to_lcd_x(x),
        .height = lcd_panel::to_lcd_y(y + height) - lcd_panel::to_lcd_y(y),
        .target = {
            .kind = vt_scene_renderer::HitKind::Terminal,
            .terminal_action = action,
        },
    });
}

// Scale-2 UI text whose cells narrow from 12 px down to 6 px so long
// translations fit into `available` pixels. Returns the drawn width.
void draw_screen_button(std::vector<ScreenRect> &targets,
                        int x,
                        int y,
                        int width,
                        int height,
                        const char *label,
                        vt_scene_renderer::TerminalAction action,
                        bool active = false,
                        bool destructive = false)
{
    constexpr std::uint16_t BUTTON = 0x31A6;
    constexpr std::uint16_t BUTTON_ACTIVE = 0x05A8;
    constexpr std::uint16_t BUTTON_DANGER = 0xC1E7;
    const std::uint16_t background = destructive ? BUTTON_DANGER : (active ? BUTTON_ACTIVE : BUTTON);
    lcd_panel::fill_rect(x, y, width, height, background);
    draw_outline(x, y, width, height, active ? CHROME_TEXT : CHROME_BORDER, active ? 3 : 1);
    const int character_width = fitted_character_width(label, width - 16);
    const int text_width = lcd_panel::text_length(label) * character_width;
    draw_fitted_text(x + std::max(8, (width - text_width) / 2), y + (height - 14) / 2, character_width, label, CHROME_TEXT);
    add_screen_target(targets, x, y, width, height, action);
}

void draw_aux_button(std::vector<ScreenRect> &targets,
                     int x,
                     int y,
                     int width,
                     int height,
                     const char *label,
                     vt_scene_renderer::HitKind kind,
                     aux_n::Protocol protocol,
                     std::uint64_t working_set_name,
                     std::uint16_t object_id,
                     bool selected,
                     bool compatible,
                     bool active = false,
                     lcd_panel::TextEncoding encoding = lcd_panel::TextEncoding::ISO8859_1)
{
    constexpr std::uint16_t ACTIVE_INPUT = 0x07E0;
    const std::uint16_t background = active ? ACTIVE_INPUT : (selected ? 0x05A8 : (compatible ? 0x31A6 : 0x7BEF));
    lcd_panel::fill_rect(x, y, width, height, background);
    draw_outline(x, y, width, height, (selected || active) ? CHROME_TEXT : CHROME_BORDER,
                 active ? 4 : (selected ? 3 : 1));
    lcd_panel::draw_text_sized(x + 68, y + (height - 14) / 2, 12, 14, label,
                               (compatible || active) ? CHROME_TEXT : 0xBDF7,
                               false, false, false, encoding);
    targets.push_back({
        .x = x,
        .y = y,
        .width = width,
        .height = height,
        .target = {
            .kind = kind,
            .object_id = object_id,
            .working_set_name = working_set_name,
            .aux_protocol = static_cast<std::uint8_t>(protocol),
        },
    });
}

struct AuxDesignatorText
{
    std::string value;
    lcd_panel::TextEncoding encoding = lcd_panel::TextEncoding::ISO8859_1;
};

bool find_aux_designator_text(const ObjectTree &tree,
                              const std::shared_ptr<isobus::VTObject> &candidate,
                              AuxDesignatorText &result,
                              std::uint8_t depth = 0)
{
    constexpr std::uint8_t MAX_DEPTH = 16;
    if (!candidate || (depth >= MAX_DEPTH))
    {
        return false;
    }

    const auto object = resolve_object_pointer_chain(tree, candidate);
    if (!object)
    {
        return false;
    }
    if (object->get_object_type() == isobus::VirtualTerminalObjectType::OutputString)
    {
        const auto output = std::static_pointer_cast<isobus::OutputString>(object);
        const auto attributes = find_object(tree, output->get_font_attributes());
        if (attributes && (attributes->get_object_type() == isobus::VirtualTerminalObjectType::FontAttributes))
        {
            switch (std::static_pointer_cast<isobus::FontAttributes>(attributes)->get_type())
            {
                case isobus::FontAttributes::FontType::ISO8859_15: result.encoding = lcd_panel::TextEncoding::ISO8859_15; break;
                case isobus::FontAttributes::FontType::ISO8859_2: result.encoding = lcd_panel::TextEncoding::ISO8859_2; break;
                case isobus::FontAttributes::FontType::ISO8859_4: result.encoding = lcd_panel::TextEncoding::ISO8859_4; break;
                case isobus::FontAttributes::FontType::ISO8859_5: result.encoding = lcd_panel::TextEncoding::ISO8859_5; break;
                case isobus::FontAttributes::FontType::ISO8859_7: result.encoding = lcd_panel::TextEncoding::ISO8859_7; break;
                default: result.encoding = lcd_panel::TextEncoding::ISO8859_1; break;
            }
        }
        result.value = display_text(output->displayed_value(tree), result.encoding);
        while (!result.value.empty() &&
               ((result.value.back() == ' ') || (result.value.back() == '\0') ||
                (result.value.back() == '\r') || (result.value.back() == '\n') || (result.value.back() == '\t')))
        {
            result.value.pop_back();
        }
        if (!result.value.empty())
        {
            return true;
        }
    }

    for (std::uint16_t index = 0; index < object->get_number_children(); ++index)
    {
        if (find_aux_designator_text(tree, find_object(tree, object->get_child_id(index)), result, depth + 1U))
        {
            return true;
        }
    }
    return false;
}

AuxDesignatorText aux_designator_text(
    const std::vector<std::shared_ptr<isobus::VirtualTerminalServerManagedWorkingSet>> &working_sets,
    std::uint64_t name,
    std::uint16_t object_id)
{
    AuxDesignatorText result;
    const auto working_set = std::find_if(working_sets.begin(), working_sets.end(), [&](const auto &candidate) {
        return candidate && candidate->get_control_function() &&
               (candidate->get_control_function()->get_NAME().get_full_name() == name);
    });
    if (working_set != working_sets.end())
    {
        const auto tree = (*working_set)->get_object_tree();
        find_aux_designator_text(tree, find_object(tree, object_id), result);
    }
    return result;
}

void log_aux_designators_if_changed(
    const std::vector<std::shared_ptr<isobus::VirtualTerminalServerManagedWorkingSet>> &working_sets)
{
    const auto catalog = aux_n::get_catalog();
    if (catalog.functions.empty() && catalog.inputs.empty())
    {
        return;
    }

    struct Entry
    {
        bool input;
        std::uint16_t object_id;
        AuxDesignatorText designator;
    };
    std::vector<Entry> entries;
    entries.reserve(catalog.functions.size() + catalog.inputs.size());
    std::string signature;
    for (const auto &function : catalog.functions)
    {
        auto designator = aux_designator_text(working_sets, function.implement_name, function.object_id);
        signature += "F" + std::to_string(function.object_id) + ":" + designator.value + ";";
        entries.push_back({ false, function.object_id, std::move(designator) });
    }
    for (const auto &input : catalog.inputs)
    {
        auto designator = aux_designator_text(working_sets, input.device_name, input.object_id);
        signature += "I" + std::to_string(input.object_id) + ":" + designator.value + ";";
        entries.push_back({ true, input.object_id, std::move(designator) });
    }

    static std::string previous_signature;
    if (signature == previous_signature)
    {
        return;
    }
    previous_signature = std::move(signature);
    for (std::size_t index = 0; index < entries.size(); ++index)
    {
        const auto &entry = entries[index];
        ESP_LOGI(TAG, "AUX %s %u object=%u label='%s'%s",
                 entry.input ? "input" : "function",
                 static_cast<unsigned>(index + 1U),
                 static_cast<unsigned>(entry.object_id),
                 entry.designator.value.empty() ? "" : entry.designator.value.c_str(),
                 entry.designator.value.empty() ? " (fallback)" : "");
    }
}

void draw_aux_designator(
    const std::vector<std::shared_ptr<isobus::VirtualTerminalServerManagedWorkingSet>> &working_sets,
    std::uint64_t name,
    std::uint16_t object_id,
    int x,
    int y,
    int size)
{
    const auto working_set = std::find_if(working_sets.begin(), working_sets.end(), [&](const auto &candidate) {
        return candidate && candidate->get_control_function() &&
               (candidate->get_control_function()->get_NAME().get_full_name() == name);
    });
    if (working_set == working_sets.end())
    {
        return;
    }
    const auto object = (*working_set)->get_object_by_id(object_id);
    if (!object)
    {
        return;
    }

    std::vector<ScreenRect> ignored_targets;
    RenderContext icon_context = {
        .working_set = *working_set,
        .object_tree = (*working_set)->get_object_tree(),
        .data_mask_id = 0xFFFF,
        .targets = ignored_targets,
    };
    const int canvas = std::max(1, current_layout().soft_key_designator_size);
    lcd_panel::set_clip_rect(x, y, size, size);
    lcd_panel::set_view_transform_xy(x, y, size, canvas, size, canvas);
    render_children(icon_context, object, 0, 0, 1);
    lcd_panel::reset_view_transform();
    lcd_panel::reset_clip_rect();
}

void draw_value_row(int x, int y, int width, const char *label, const char *value, bool emphasized = false)
{
    constexpr std::uint16_t ROW = 0xE71C;
    constexpr std::uint16_t ROW_ALT = 0xD69A;
    constexpr std::uint16_t DARK = 0x1082;
    constexpr std::uint16_t ACCENT = 0x05A8;
    lcd_panel::fill_rect(x, y, width, 48, emphasized ? ROW_ALT : ROW);
    lcd_panel::fill_rect(x, y + 47, width, 1, 0xBDF7);
    const int column_width = width / 2 - 24;
    const int value_character_width = fitted_character_width(value, column_width);
    const int value_width = lcd_panel::text_length(value) * value_character_width;
    draw_fitted_text(x + 16, y + 17, fitted_character_width(label, column_width), label, DARK);
    draw_fitted_text(x + std::max(width / 2, width - value_width - 16),
                     y + 17,
                     value_character_width,
                     value,
                     emphasized ? ACCENT : DARK);
}

void draw_page_title(const char *title, const char *subtitle)
{
    constexpr std::uint16_t PAGE = 0xFFFF;
    constexpr std::uint16_t DARK = 0x1082;
    constexpr std::uint16_t MUTED = 0x52AA;
    lcd_panel::fill_rect(LEFT_INFO_WIDTH, 0, board::UI_WIDTH - LEFT_INFO_WIDTH, board::UI_HEIGHT, PAGE);
    lcd_panel::draw_text(LEFT_INFO_WIDTH + 28, 24, 3, title, DARK);
    lcd_panel::draw_text(LEFT_INFO_WIDTH + 30, 58, 2, subtitle, MUTED);
    lcd_panel::fill_rect(LEFT_INFO_WIDTH + 28, 88, board::UI_WIDTH - LEFT_INFO_WIDTH - 56, 3, 0x3C86);
}

void render_machine_page(
    std::vector<ScreenRect> &targets,
    const std::shared_ptr<isobus::VirtualTerminalServerManagedWorkingSet> &active_working_set,
    const std::vector<std::shared_ptr<isobus::VirtualTerminalServerManagedWorkingSet>> &working_sets)
{
    draw_page_title(tr(Txt::MenuMachines), tr(Txt::MachinesSubtitle));
    const std::uint64_t active_name = working_set_name(active_working_set);
    int y = 112;
    for (const auto &working_set : working_sets)
    {
        if (!working_set || !working_set->get_control_function() || (y > 380))
        {
            continue;
        }
        const auto control_function = working_set->get_control_function();
        const std::uint64_t name = control_function->get_NAME().get_full_name();
        const bool active = name == active_name;
        const bool suspended = static_cast<bool>(suspension_of(name));
        lcd_panel::fill_rect(LEFT_INFO_WIDTH + 28, y, 760, 66, active ? 0xCFF3 : 0xE71C);
        draw_outline(LEFT_INFO_WIDTH + 28, y, 760, 66,
                     suspended ? CHROME_FAULT : (active ? 0x05A8 : 0xBDF7), (suspended || active) ? 3 : 1);
        char title[80];
        char detail[96];
        std::snprintf(title, sizeof(title), tr(Txt::MachineController), active ? tr(Txt::MachineActive) : "",
                      static_cast<unsigned>(control_function->get_address()));
        std::snprintf(detail, sizeof(detail), tr(Txt::MachineDetail),
                      static_cast<unsigned long long>(name),
                      static_cast<unsigned>(object_pool_store::list_versions(name).size()));
        lcd_panel::draw_text(LEFT_INFO_WIDTH + 46, y + 12, 2, title, 0x1082);
        lcd_panel::draw_text(LEFT_INFO_WIDTH + 46, y + 38, 2, detail, 0x52AA);
        if (suspended)
        {
            lcd_panel::draw_text(LEFT_INFO_WIDTH + 470, y + 12, 2, tr(Txt::WorkingSetSuspendedShort), CHROME_FAULT);
        }
        targets.push_back({
            .x = lcd_panel::to_lcd_x(LEFT_INFO_WIDTH + 28),
            .y = lcd_panel::to_lcd_y(y),
            .width = lcd_panel::to_lcd_x(LEFT_INFO_WIDTH + 28 + 760) - lcd_panel::to_lcd_x(LEFT_INFO_WIDTH + 28),
            .height = lcd_panel::to_lcd_y(y + 66) - lcd_panel::to_lcd_y(y),
            .target = {
                .kind = vt_scene_renderer::HitKind::WorkingSet,
                .working_set_name = name,
            },
        });
        y += 78;
    }
    if (working_sets.empty())
    {
        lcd_panel::draw_text(LEFT_INFO_WIDTH + 44, 142, 2, tr(Txt::MachinesNone), 0x52AA);
    }

    const auto storage = object_pool_store::get_statistics();
    char storage_text[96];
    std::snprintf(storage_text, sizeof(storage_text), tr(Txt::MachinesStorage),
                  static_cast<unsigned>(storage.object_pool_count),
                  static_cast<unsigned>((storage.total_bytes - std::min(storage.total_bytes, storage.used_bytes)) / 1024U));
    lcd_panel::draw_text(LEFT_INFO_WIDTH + 36, 434, 2, storage_text, 0x52AA);
    draw_screen_button(targets, LEFT_INFO_WIDTH + 28, 478, 360, 72, tr(Txt::EraseActivePool), vt_scene_renderer::TerminalAction::EraseActivePool, false, true);
    draw_screen_button(targets, LEFT_INFO_WIDTH + 416, 478, 372, 72, tr(Txt::EraseAllPools), vt_scene_renderer::TerminalAction::EraseAllPools, false, true);
}

// Language names stay in their own language.
std::pair<const char *, const char *> language_names(vt_scene_renderer::TerminalLanguage language)
{
    switch (language)
    {
        case vt_scene_renderer::TerminalLanguage::English:
            return { "English", "GB" };
        case vt_scene_renderer::TerminalLanguage::German:
            return { "Deutsch", "DE" };
        case vt_scene_renderer::TerminalLanguage::French:
            return { "Français", "FR" };
        case vt_scene_renderer::TerminalLanguage::Hungarian:
            return { "Magyar", "HU" };
        case vt_scene_renderer::TerminalLanguage::Dutch:
            return { "Nederlands", "NL" };
        case vt_scene_renderer::TerminalLanguage::Russian:
            return { "Русский", "RU" };
        case vt_scene_renderer::TerminalLanguage::Lithuanian:
            return { "Lietuvių", "LT" };
        default:
            return { "Polski", "PL" };
    }
}

const char *date_format_label(vt_scene_renderer::TerminalDateFormat format)
{
    switch (format)
    {
        case vt_scene_renderer::TerminalDateFormat::MonthDayYear:
            return tr(Txt::DateMonthDayYear);
        case vt_scene_renderer::TerminalDateFormat::YearMonthDay:
            return tr(Txt::DateYearMonthDay);
        case vt_scene_renderer::TerminalDateFormat::DayYearMonth:
            return tr(Txt::DateDayYearMonth);
        case vt_scene_renderer::TerminalDateFormat::MonthYearDay:
            return tr(Txt::DateMonthYearDay);
        case vt_scene_renderer::TerminalDateFormat::YearDayMonth:
            return tr(Txt::DateYearDayMonth);
        default:
            return tr(Txt::DateDayMonthYear);
    }
}

const char *unit_quantity_label(vt_scene_renderer::UnitQuantity quantity)
{
    switch (quantity)
    {
        case vt_scene_renderer::UnitQuantity::Area:
            return tr(Txt::UnitArea);
        case vt_scene_renderer::UnitQuantity::Volume:
            return tr(Txt::UnitVolume);
        case vt_scene_renderer::UnitQuantity::Mass:
            return tr(Txt::UnitMass);
        case vt_scene_renderer::UnitQuantity::Temperature:
            return tr(Txt::UnitTemperature);
        case vt_scene_renderer::UnitQuantity::Pressure:
            return tr(Txt::UnitPressure);
        case vt_scene_renderer::UnitQuantity::Force:
            return tr(Txt::UnitForce);
        case vt_scene_renderer::UnitQuantity::Generic:
            return tr(Txt::UnitGeneric);
        default:
            return tr(Txt::UnitDistance);
    }
}

const char *unit_system_label(vt_scene_renderer::UnitQuantity quantity, std::uint8_t value)
{
    if (value == vt_scene_renderer::UNIT_IMPERIAL)
    {
        return (vt_scene_renderer::unit_system_count(quantity) == 3U) ? tr(Txt::UnitSystemImperial) :
                                                                       tr(Txt::UnitSystemImperialUs);
    }
    if (value == vt_scene_renderer::UNIT_US)
    {
        return tr(Txt::UnitSystemUs);
    }
    return tr(Txt::UnitSystemMetric);
}

// A drop-down list: the setting buttons open a page with all values; one tap
// chooses a value and closes the list.
enum class Picker : std::uint8_t
{
    None,
    Language,
    DateFormat,
    Unit,
    VtVersion,
};
Picker active_picker = Picker::None;
vt_scene_renderer::UnitQuantity picker_quantity = vt_scene_renderer::UnitQuantity::Distance;

void render_picker_page(std::vector<ScreenRect> &targets)
{
    struct Option
    {
        std::string label;
        bool current;
    };
    std::vector<Option> options;
    const char *title = tr(Txt::MenuTerminal);
    auto action = vt_scene_renderer::TerminalAction::PickerSelect;
    std::uint8_t first_value = 0;
    switch (active_picker)
    {
        case Picker::Language:
            for (std::uint8_t index = 0; index < static_cast<std::uint8_t>(vt_scene_renderer::TerminalLanguage::Count); ++index)
            {
                const auto language = static_cast<vt_scene_renderer::TerminalLanguage>(index);
                const auto names = language_names(language);
                options.push_back({ std::string(names.first) + " (" + names.second + ")", language == terminal_settings.language });
            }
            break;
        case Picker::DateFormat:
            for (std::uint8_t index = 0; index < static_cast<std::uint8_t>(vt_scene_renderer::TerminalDateFormat::Count); ++index)
            {
                const auto format = static_cast<vt_scene_renderer::TerminalDateFormat>(index);
                options.push_back({ date_format_label(format), format == terminal_settings.date_format });
            }
            break;
        case Picker::Unit:
            title = unit_quantity_label(picker_quantity);
            for (std::uint8_t value = 0; value < vt_scene_renderer::unit_system_count(picker_quantity); ++value)
            {
                options.push_back({ unit_system_label(picker_quantity, value),
                                    value == terminal_settings.units[static_cast<std::size_t>(picker_quantity)] });
            }
            break;
        case Picker::VtVersion:
            title = tr(Txt::InfoVtVersion);
            action = vt_scene_renderer::TerminalAction::SelectVtVersion;
            first_value = vt_scene_renderer::FIRST_VT_VERSION;
            for (std::uint8_t version = first_value; version <= vt_scene_renderer::LAST_VT_VERSION; ++version)
            {
                options.push_back({ "VT " + std::to_string(version) + ((version == 2) ? " (AUX-O)" : " (AUX-N)"),
                                    version == terminal_settings.vt_version });
            }
            break;
        default:
            break;
    }
    draw_page_title(title, "");
    // Two columns of up to eight rows (16 values).
    constexpr int COLUMN_WIDTH = 376;
    constexpr int ROW_HEIGHT = 50;
    constexpr int ROW_STEP = 56;
    for (std::size_t index = 0; index < options.size() && index < 16U; ++index)
    {
        const int column = static_cast<int>(index / 8U);
        const int row = static_cast<int>(index % 8U);
        draw_screen_button(targets,
                           LEFT_INFO_WIDTH + 28 + column * (COLUMN_WIDTH + 8),
                           80 + row * ROW_STEP,
                           COLUMN_WIDTH,
                           ROW_HEIGHT,
                           options[index].label.c_str(),
                           action,
                           options[index].current);
        targets.back().target.picker_value = static_cast<std::uint8_t>(first_value + index);
    }
    draw_screen_button(targets, LEFT_INFO_WIDTH + 28, 528, 760, 44, tr(Txt::MenuBack),
                       vt_scene_renderer::TerminalAction::PickerCancel);
}

bool units_match_preset(std::uint8_t preset)
{
    for (std::uint8_t index = 0; index < static_cast<std::uint8_t>(vt_scene_renderer::UnitQuantity::Count); ++index)
    {
        const auto quantity = static_cast<vt_scene_renderer::UnitQuantity>(index);
        const std::uint8_t expected = std::min<std::uint8_t>(preset, vt_scene_renderer::unit_system_count(quantity) - 1U);
        if (terminal_settings.units[index] != expected)
        {
            return false;
        }
    }
    return true;
}

const char *units_summary()
{
    if (units_match_preset(vt_scene_renderer::UNIT_METRIC))
    {
        return tr(Txt::UnitsMetric);
    }
    if (units_match_preset(vt_scene_renderer::UNIT_IMPERIAL))
    {
        return tr(Txt::UnitsImperial);
    }
    if (units_match_preset(vt_scene_renderer::UNIT_US))
    {
        return tr(Txt::UnitsUs);
    }
    return tr(Txt::UnitsMixed);
}

// One button per quantity of the Language Command, plus presets that set all
// quantities at once (ISO 11783-7). Every change is sent at once.
void render_units_page(std::vector<ScreenRect> &targets)
{
    using Quantity = vt_scene_renderer::UnitQuantity;
    using Action = vt_scene_renderer::TerminalAction;
    draw_screen_button(targets, LEFT_INFO_WIDTH + 28, 86, 248, 52, tr(Txt::UnitsPresetMetric),
                       Action::UnitsPresetMetric, units_match_preset(vt_scene_renderer::UNIT_METRIC));
    draw_screen_button(targets, LEFT_INFO_WIDTH + 284, 86, 248, 52, tr(Txt::UnitsPresetImperial),
                       Action::UnitsPresetImperial, units_match_preset(vt_scene_renderer::UNIT_IMPERIAL));
    draw_screen_button(targets, LEFT_INFO_WIDTH + 540, 86, 248, 52, tr(Txt::UnitsPresetUs),
                       Action::UnitsPresetUs, units_match_preset(vt_scene_renderer::UNIT_US));
    struct Row
    {
        Quantity quantity;
        Txt label;
        Action action;
    };
    const Row ROWS[] = {
        { Quantity::Distance, Txt::UnitDistance, Action::CycleUnitDistance },
        { Quantity::Area, Txt::UnitArea, Action::CycleUnitArea },
        { Quantity::Volume, Txt::UnitVolume, Action::CycleUnitVolume },
        { Quantity::Mass, Txt::UnitMass, Action::CycleUnitMass },
        { Quantity::Temperature, Txt::UnitTemperature, Action::CycleUnitTemperature },
        { Quantity::Pressure, Txt::UnitPressure, Action::CycleUnitPressure },
        { Quantity::Force, Txt::UnitForce, Action::CycleUnitForce },
        { Quantity::Generic, Txt::UnitGeneric, Action::CycleUnitGeneric },
    };
    int y = 146;
    for (const auto &row : ROWS)
    {
        const std::uint8_t value = terminal_settings.units[static_cast<std::size_t>(row.quantity)];
        const char *system = tr(Txt::UnitSystemMetric);
        if (value == vt_scene_renderer::UNIT_IMPERIAL)
        {
            system = (vt_scene_renderer::unit_system_count(row.quantity) == 3U) ? tr(Txt::UnitSystemImperial) :
                                                                                 tr(Txt::UnitSystemImperialUs);
        }
        else if (value == vt_scene_renderer::UNIT_US)
        {
            system = tr(Txt::UnitSystemUs);
        }
        char label[96];
        std::snprintf(label, sizeof(label), "%s: %s", tr(row.label), system);
        (void)row.action;
        draw_screen_button(targets, LEFT_INFO_WIDTH + 28, y, 760, 46, label,
                           vt_scene_renderer::TerminalAction::OpenUnitPicker, value != vt_scene_renderer::UNIT_METRIC);
        targets.back().target.picker_value = static_cast<std::uint8_t>(row.quantity);
        y += 50;
    }
}

void render_terminal_page(std::vector<ScreenRect> &targets)
{
    draw_page_title(tr(Txt::MenuTerminal), tr(Txt::TerminalSubtitle));
    const auto names = language_names(terminal_settings.language);
    const char *language_name = names.first;
    const char *country = names.second;
    char language[80];
    std::snprintf(language, sizeof(language), tr(Txt::LanguageSetting), language_name, country);
    const char *date_format = date_format_label(terminal_settings.date_format);

    draw_screen_button(targets, LEFT_INFO_WIDTH + 28, 96, 760, 42, language,
                       vt_scene_renderer::TerminalAction::OpenLanguagePicker, true);
    draw_screen_button(targets, LEFT_INFO_WIDTH + 28, 142, 760, 52,
                       units_summary(),
                       vt_scene_renderer::TerminalAction::ShowUnits, true);
    draw_screen_button(targets, LEFT_INFO_WIDTH + 28, 198, 760, 52,
                       terminal_settings.decimal_comma ? tr(Txt::DecimalComma) : tr(Txt::DecimalPoint),
                       vt_scene_renderer::TerminalAction::ToggleDecimalSymbol, true);
    draw_screen_button(targets, LEFT_INFO_WIDTH + 28, 254, 760, 52,
                       terminal_settings.twenty_four_hour ? tr(Txt::Time24) : tr(Txt::Time12),
                       vt_scene_renderer::TerminalAction::ToggleTimeFormat, true);
    draw_screen_button(targets,
                       LEFT_INFO_WIDTH + 28,
                       310,
                       760,
                       52,
                       date_format,
                       vt_scene_renderer::TerminalAction::OpenDatePicker,
                       true);
    char terminal_number[64];
    std::snprintf(terminal_number,
                  sizeof(terminal_number),
                  tr(Txt::TerminalNumber),
                  static_cast<unsigned>(terminal_settings.terminal_number));
    draw_screen_button(targets,
                       LEFT_INFO_WIDTH + 28,
                       366,
                       760,
                       52,
                       terminal_number,
                       vt_scene_renderer::TerminalAction::CycleTerminalNumber,
                       true);
    char data_mask_size[64];
    std::snprintf(data_mask_size,
                  sizeof(data_mask_size),
                  tr(Txt::WorkingArea),
                  static_cast<unsigned>(terminal_settings.data_mask_size),
                  static_cast<unsigned>(terminal_settings.data_mask_size));
    draw_screen_button(targets,
                       LEFT_INFO_WIDTH + 28,
                       422,
                       376,
                       52,
                       data_mask_size,
                       vt_scene_renderer::TerminalAction::CycleDataMaskSize,
                       true);
    const int designator_size = mask_layout::soft_key_designator_size(terminal_settings.data_mask_size,
                                                                      terminal_settings.soft_key_size);
    char soft_key_size[64];
    std::snprintf(soft_key_size, sizeof(soft_key_size), tr(Txt::SoftKeySizeSetting), designator_size, designator_size);
    draw_screen_button(targets,
                       LEFT_INFO_WIDTH + 28 + 384,
                       422,
                       376,
                       52,
                       soft_key_size,
                       vt_scene_renderer::TerminalAction::CycleSoftKeySize,
                       true);
    draw_screen_button(targets, LEFT_INFO_WIDTH + 28, 482, 760, 52,
                       terminal_settings.show_diagnostics ? tr(Txt::DiagnosticsOn) : tr(Txt::DiagnosticsOff),
                       vt_scene_renderer::TerminalAction::ToggleDiagnostics, terminal_settings.show_diagnostics);
    const char *restart_hint = tr(Txt::RestartRequired);
    draw_fitted_text(LEFT_INFO_WIDTH + 42, 544, fitted_character_width(restart_hint, 732), restart_hint, 0x52AA);
}

#if ISOVT_ENABLE_AGISOSTACK
// Called only by the scene renderer while scene_mutex is held. Use counter
// differences rather than lifetime averages, including unsigned wraparound.
std::int64_t diagnostics_sample_us = 0;
std::uint32_t diagnostics_idle[2] = {};
int diagnostics_cpu[2] = { -1, -1 };

void draw_diagnostics_overlay()
{
    if (!terminal_settings.show_diagnostics)
    {
        diagnostics_sample_us = 0;
        diagnostics_cpu[0] = diagnostics_cpu[1] = -1;
        return;
    }
    const auto now = esp_timer_get_time();
#if CONFIG_FREERTOS_GENERATE_RUN_TIME_STATS && CONFIG_FREERTOS_RUN_TIME_STATS_USING_ESP_TIMER
    if ((diagnostics_sample_us == 0) || ((now - diagnostics_sample_us) >= 1000000))
    {
        for (int core = 0; core < 2; ++core)
        {
            const auto idle = static_cast<std::uint32_t>(ulTaskGetIdleRunTimeCounterForCore(core));
            if (diagnostics_sample_us != 0)
            {
                const auto delta = static_cast<std::uint32_t>(idle - diagnostics_idle[core]);
                diagnostics_cpu[core] = std::clamp(100 - static_cast<int>(
                    100ULL * delta / static_cast<std::uint64_t>(now - diagnostics_sample_us)), 0, 100);
            }
            diagnostics_idle[core] = idle;
        }
        diagnostics_sample_us = now;
    }
#else
    (void)now;
#endif
    // Fills the free strip left of the machine selector, in LCD coordinates.
    constexpr int x = 4;
    const auto layout = current_layout();
    const int width = (layout.unscaled ? MENU_STRIP_WIDTH : layout.screen_x) - 2 * x;
    lcd_panel::fill_rect(x, 12, width, 176, CHROME_DARK);
    char text[24];
    lcd_panel::draw_text(x + 2, 18, 1, tr(Txt::DiagnosticsTitle), CHROME_BORDER);
    for (int core = 0; core < 2; ++core)
    {
        if (diagnostics_cpu[core] < 0)
            std::snprintf(text, sizeof(text), "CPU%d  --", core);
        else
            std::snprintf(text, sizeof(text), "CPU%d %3d%%", core, diagnostics_cpu[core]);
        lcd_panel::draw_text(x + 2, 40 + core * 18, 1, text, CHROME_TEXT);
    }
    std::snprintf(text, sizeof(text), "CAN %4.1f%%", isobus::CANNetworkManager::CANNetwork.get_estimated_busload(0));
    lcd_panel::draw_text(x + 2, 80, 1, text, CHROME_TEXT);
    std::snprintf(text, sizeof(text), "RAM %uK", static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT) / 1024));
    lcd_panel::draw_text(x + 2, 100, 1, text, CHROME_TEXT);
    std::snprintf(text, sizeof(text), "PSR %uK", static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024));
    lcd_panel::draw_text(x + 2, 118, 1, text, CHROME_TEXT);
    twai_status_info_t can = {};
    if (twai_get_status_info(&can) == ESP_OK)
    {
        std::snprintf(text, sizeof(text), "RXQ %u", static_cast<unsigned>(can.msgs_to_rx));
        lcd_panel::draw_text(x + 2, 138, 1, text, CHROME_TEXT);
        std::snprintf(text, sizeof(text), "TXQ %u", static_cast<unsigned>(can.msgs_to_tx));
        lcd_panel::draw_text(x + 2, 156, 1, text, CHROME_TEXT);
        std::snprintf(text, sizeof(text), "ERR %u/%u", static_cast<unsigned>(can.tx_error_counter), static_cast<unsigned>(can.rx_error_counter));
        lcd_panel::draw_text(x + 2, 174, 1, text, CHROME_BORDER);
    }
}
#endif

void render_isobus_page(std::vector<ScreenRect> &targets)
{
    draw_page_title("ISOBUS", tr(Txt::IsobusSubtitle));
    const auto members = isobus::CANNetworkManager::CANNetwork.get_control_functions(false);
    char value[48];
    std::snprintf(value, sizeof(value), "%.1f %%", isobus::CANNetworkManager::CANNetwork.get_estimated_busload(0));
    draw_value_row(LEFT_INFO_WIDTH + 28, 112, 365, tr(Txt::Bus), "CAN 250 kbit/s", true);
    draw_value_row(LEFT_INFO_WIDTH + 423, 112, 365, tr(Txt::BusLoad), value, true);
    std::snprintf(value, sizeof(value), "%u", static_cast<unsigned>(members.size()));
    draw_value_row(LEFT_INFO_WIDTH + 28, 160, 365, tr(Txt::NodesOnline), value);
    const std::uint8_t address = isovt::terminal_address();
    if (address == 0xFE)
    {
        std::snprintf(value, sizeof(value), "--");
    }
    else
    {
        std::snprintf(value, sizeof(value), "%u / 0x%02X", static_cast<unsigned>(address), static_cast<unsigned>(address));
    }
    draw_value_row(LEFT_INFO_WIDTH + 423, 160, 365, tr(Txt::VtAddress), value);

    int y = 230;
    std::size_t shown = 0;
    for (const auto &member : members)
    {
        if (!member || (shown >= 5))
        {
            continue;
        }
        const auto name = member->get_NAME();
        char line[112];
        std::snprintf(line, sizeof(line), tr(Txt::NodeLine),
                      static_cast<unsigned>(member->get_address()),
                      static_cast<unsigned>(name.get_function_code()),
                      static_cast<unsigned>(name.get_manufacturer_code()),
                      static_cast<unsigned long long>(name.get_full_name()));
        lcd_panel::draw_text(LEFT_INFO_WIDTH + 38, y, 2, line, 0x1082);
        y += 42;
        ++shown;
    }
    draw_screen_button(targets, LEFT_INFO_WIDTH + 28, 480, 365, 70, tr(Txt::RefreshDevices), vt_scene_renderer::TerminalAction::RefreshNetwork, true);
    draw_screen_button(targets, LEFT_INFO_WIDTH + 423, 480, 365, 70, tr(Txt::ResetIsobusAddress), vt_scene_renderer::TerminalAction::ResetIsobusAddress, false, true);
}

void render_aux_page(std::vector<ScreenRect> &targets,
                     const std::shared_ptr<isobus::VirtualTerminalServerManagedWorkingSet> &active_working_set,
                     const std::vector<std::shared_ptr<isobus::VirtualTerminalServerManagedWorkingSet>> &working_sets)
{
    const auto function_type_label = [](std::uint8_t function_type) -> const char * {
        switch (static_cast<aux_n::FunctionType>(function_type))
        {
            case aux_n::FunctionType::BooleanLatching: return tr(Txt::AuxOnOff);
            case aux_n::FunctionType::AnalogueLatching: return tr(Txt::AuxAnalogueLatching);
            case aux_n::FunctionType::BooleanMomentary: return tr(Txt::AuxButton);
            case aux_n::FunctionType::AnalogueMomentaryTwoWay: return tr(Txt::AuxAnalogueTwoWay);
            case aux_n::FunctionType::AnalogueMomentaryOneWay: return tr(Txt::AuxAnalogueOneWay);
            case aux_n::FunctionType::DualBooleanLatching: return tr(Txt::AuxDualOnOff);
            case aux_n::FunctionType::DualBooleanMomentary: return tr(Txt::AuxDualButton);
            case aux_n::FunctionType::DualBooleanLatchingUpOnly: return tr(Txt::AuxDualUp);
            case aux_n::FunctionType::DualBooleanLatchingDownOnly: return tr(Txt::AuxDualDown);
            case aux_n::FunctionType::AnalogueMomentaryBooleanLatching: return tr(Txt::AuxAnalogueOnOff);
            case aux_n::FunctionType::AnalogueLatchingBooleanLatching: return tr(Txt::AuxLatchingOnOff);
            case aux_n::FunctionType::QuadratureBooleanMomentary: return tr(Txt::AuxQuadratureButton);
            case aux_n::FunctionType::QuadratureAnalogueLatching: return tr(Txt::AuxQuadratureLatching);
            case aux_n::FunctionType::QuadratureAnalogueMomentary: return tr(Txt::AuxQuadratureAnalogue);
            case aux_n::FunctionType::BidirectionalEncoder: return tr(Txt::AuxEncoder);
            default: return tr(Txt::AuxUnknown);
        }
    };

    const auto catalog = aux_n::get_catalog();
    char header[64];
    std::snprintf(header, sizeof(header), catalog.legacy_type1_enabled ? tr(Txt::AuxSubtitleLegacy) : tr(Txt::AuxSubtitle),
                  static_cast<unsigned>(vt_scene_renderer::running_vt_version()));
    draw_page_title("AUX", header);

    std::snprintf(header, sizeof(header), tr(Txt::AuxFunctions), static_cast<unsigned>(catalog.functions.size()));
    lcd_panel::draw_text(LEFT_INFO_WIDTH + 28, 100, 2, header, 0x1082);
    std::snprintf(header, sizeof(header), tr(Txt::AuxInputs), static_cast<unsigned>(catalog.inputs.size()));
    lcd_panel::draw_text(LEFT_INFO_WIDTH + 420, 100, 2, header, 0x1082);
    const std::size_t function_page_count = std::max<std::size_t>(1, (catalog.functions.size() + 4U) / 5U);
    const std::size_t input_page_count = std::max<std::size_t>(1, (catalog.inputs.size() + 4U) / 5U);
    if (aux_function_page >= function_page_count)
    {
        aux_function_page = function_page_count - 1U;
    }
    if (aux_input_page >= input_page_count)
    {
        aux_input_page = input_page_count - 1U;
    }
    char page_label[24];
    if (function_page_count > 1U)
    {
        std::snprintf(page_label, sizeof(page_label), "%u/%u", static_cast<unsigned>(aux_function_page + 1U), static_cast<unsigned>(function_page_count));
        lcd_panel::draw_text(LEFT_INFO_WIDTH + 350, 90, 2, page_label, 0x1082);
        draw_screen_button(targets, LEFT_INFO_WIDTH + 286, 82, 30, 32, "<", vt_scene_renderer::TerminalAction::AuxFunctionPreviousPage);
        draw_screen_button(targets, LEFT_INFO_WIDTH + 322, 82, 30, 32, ">", vt_scene_renderer::TerminalAction::AuxFunctionNextPage);
    }
    if (input_page_count > 1U)
    {
        std::snprintf(page_label, sizeof(page_label), "%u/%u", static_cast<unsigned>(aux_input_page + 1U), static_cast<unsigned>(input_page_count));
        lcd_panel::draw_text(LEFT_INFO_WIDTH + 716, 90, 2, page_label, 0x1082);
        draw_screen_button(targets, LEFT_INFO_WIDTH + 640, 82, 30, 32, "<", vt_scene_renderer::TerminalAction::AuxInputPreviousPage);
        draw_screen_button(targets, LEFT_INFO_WIDTH + 676, 82, 30, 32, ">", vt_scene_renderer::TerminalAction::AuxInputNextPage);
    }

    int y = 124;
    std::size_t shown = 0;
    for (std::size_t index = aux_function_page * 5U; index < catalog.functions.size(); ++index)
    {
        const auto &function = catalog.functions[index];
        if (shown++ >= 5)
        {
            break;
        }
        char line[48];
        const auto assignment = std::find_if(catalog.assignments.begin(), catalog.assignments.end(), [&](const aux_n::Assignment &entry) {
            return (entry.protocol == function.protocol) && (entry.implement_name == function.implement_name) &&
                   (entry.function_object_id == function.object_id);
        });
        const auto designator = aux_designator_text(working_sets, function.implement_name, function.object_id);
        char assignment_label[12] = {};
        if (assignment != catalog.assignments.end())
        {
            if (assignment->confirmed)
            {
                std::snprintf(assignment_label, sizeof(assignment_label), "  OK");
            }
            else if (assignment->error_code != 0U)
            {
                std::snprintf(assignment_label, sizeof(assignment_label), "  E%02X", assignment->error_code);
            }
            else
            {
                std::snprintf(assignment_label, sizeof(assignment_label), "  ...");
            }
        }
        if (!designator.value.empty())
        {
            std::snprintf(line, sizeof(line), "%.20s%s", designator.value.c_str(), assignment_label);
        }
        else
        {
            std::snprintf(line, sizeof(line), "F%u %s%s",
                          static_cast<unsigned>(index + 1U),
                          function_type_label(function.function_type),
                          assignment_label);
        }
        const bool selected = (catalog.selected_protocol == function.protocol) &&
                              (catalog.selected_implement_name == function.implement_name) &&
                              (catalog.selected_function_object_id == function.object_id);
        draw_aux_button(targets, LEFT_INFO_WIDTH + 28, y, 360, 58, line,
                        vt_scene_renderer::HitKind::AuxFunction, function.protocol,
                        function.implement_name, function.object_id, selected, true, false,
                        designator.value.empty() ? lcd_panel::TextEncoding::UTF8 : designator.encoding);
        draw_aux_designator(working_sets, function.implement_name, function.object_id,
                            LEFT_INFO_WIDTH + 36, y + 6, 46);
        y += 66;
    }

    y = 124;
    shown = 0;
    for (std::size_t index = aux_input_page * 5U; index < catalog.inputs.size(); ++index)
    {
        const auto &input = catalog.inputs[index];
        if (shown++ >= 5)
        {
            break;
        }
        const auto selected_function = std::find_if(catalog.functions.begin(), catalog.functions.end(), [&](const aux_n::FunctionDescriptor &function) {
            return (function.protocol == catalog.selected_protocol) &&
                   (function.implement_name == catalog.selected_implement_name) &&
                   (function.object_id == catalog.selected_function_object_id);
        });
        bool single_assignment_conflict = false;
        if (selected_function != catalog.functions.end())
        {
            single_assignment_conflict = std::any_of(catalog.assignments.begin(), catalog.assignments.end(),
                                                     [&](const aux_n::Assignment &assignment) {
                                                         if ((assignment.protocol != input.protocol) ||
                                                             (assignment.device_name != input.device_name) ||
                                                             (assignment.input_object_id != input.object_id) ||
                                                             ((assignment.error_code != 0U) && !assignment.confirmed) ||
                                                             ((assignment.implement_name == selected_function->implement_name) &&
                                                              (assignment.function_object_id == selected_function->object_id)))
                                                         {
                                                             return false;
                                                         }
                                                         const auto assigned_function = std::find_if(
                                                             catalog.functions.begin(), catalog.functions.end(),
                                                             [&](const aux_n::FunctionDescriptor &function) {
                                                                 return (function.protocol == assignment.protocol) &&
                                                                        (function.implement_name == assignment.implement_name) &&
                                                                        (function.object_id == assignment.function_object_id);
                                                             });
                                                         return selected_function->single_assignment || input.single_assignment ||
                                                                ((assigned_function != catalog.functions.end()) &&
                                                                 assigned_function->single_assignment);
                                                     });
        }
        const bool compatible = (selected_function != catalog.functions.end()) &&
                                !selected_function->restricted &&
                                (selected_function->protocol == input.protocol) &&
                                (selected_function->function_type == input.function_type) &&
                                (!selected_function->critical || input.critical) &&
                                !single_assignment_conflict;
        char line[48];
        const auto designator = aux_designator_text(working_sets, input.device_name, input.object_id);
        char fallback_label[48];
        std::snprintf(fallback_label, sizeof(fallback_label), "B%u %s",
                      static_cast<unsigned>(index + 1U), function_type_label(input.function_type));
        const char *input_label = designator.value.empty() ? fallback_label : designator.value.c_str();
        const auto status = std::find_if(catalog.input_statuses.begin(), catalog.input_statuses.end(), [&](const aux_n::InputStatus &entry) {
            return (entry.device_name == input.device_name) && (entry.input_object_id == input.object_id);
        });
        // Status messages only exist for Type 2 inputs, and retained values mean
        // nothing once the input has gone offline.
        const bool show_status = (status != catalog.input_statuses.end()) && input.online &&
                                 (input.protocol == aux_n::Protocol::Type2);
        const auto input_type = static_cast<aux_n::FunctionType>(input.function_type);
        const bool boolean_input = (input_type == aux_n::FunctionType::BooleanLatching) ||
                                   (input_type == aux_n::FunctionType::BooleanMomentary) ||
                                   (input_type == aux_n::FunctionType::DualBooleanLatching) ||
                                   (input_type == aux_n::FunctionType::DualBooleanMomentary) ||
                                   (input_type == aux_n::FunctionType::DualBooleanLatchingUpOnly) ||
                                   (input_type == aux_n::FunctionType::DualBooleanLatchingDownOnly);
        const bool active = show_status && boolean_input && ((status->value_1 == 1U) || (status->value_1 == 2U));
        if (show_status)
        {
            std::snprintf(line, sizeof(line), "%.12s  %u/%u",
                          input_label,
                          static_cast<unsigned>(status->value_1), static_cast<unsigned>(status->value_2));
        }
        else
        {
            std::snprintf(line, sizeof(line), "%.18s%s", input_label, input.online ? " online" : "");
        }
        draw_aux_button(targets, LEFT_INFO_WIDTH + 420, y, 368, 58, line,
                        vt_scene_renderer::HitKind::AuxInput, input.protocol,
                        input.device_name, input.object_id, false, compatible, active,
                        designator.value.empty() ? lcd_panel::TextEncoding::UTF8 : designator.encoding);
        draw_aux_designator(working_sets, input.device_name, input.object_id,
                            LEFT_INFO_WIDTH + 428, y + 6, 46);
        y += 66;
    }

    constexpr int bottom_y = 474;
    constexpr int button_width = 248;
    draw_screen_button(targets, LEFT_INFO_WIDTH + 28, bottom_y, button_width, 70,
                       catalog.learning ? tr(Txt::AuxLearning) : tr(Txt::AuxLearn),
                       vt_scene_renderer::TerminalAction::ToggleAuxLearn, catalog.learning);
    draw_screen_button(targets, LEFT_INFO_WIDTH + 284, bottom_y, button_width, 70, tr(Txt::AuxDeleteSelected),
                       vt_scene_renderer::TerminalAction::UnassignSelectedAux, false, true);
    draw_screen_button(targets, LEFT_INFO_WIDTH + 540, bottom_y, button_width, 70, tr(Txt::AuxDeleteAll),
                       vt_scene_renderer::TerminalAction::ClearAuxAssignments, false, true);
}

void render_gnss_page()
{
    draw_page_title(tr(Txt::MenuGnss), tr(Txt::GnssSubtitle));
    const auto gnss = gnss_um982::get_snapshot();
    const auto sections = section_control::get_snapshot();
#if CONFIG_ISOVT_GNSS_SOURCE_UM982
    constexpr const char *SOURCE = "UM982 UART";
#elif CONFIG_ISOVT_GNSS_SOURCE_RS232
    constexpr const char *SOURCE = "NMEA RS232";
#else
    const char *SOURCE = tr(Txt::GnssSourceOff);
#endif
    draw_value_row(LEFT_INFO_WIDTH + 28, 112, 760, tr(Txt::GnssSource), SOURCE, gnss.receiver_configured);
    draw_value_row(LEFT_INFO_WIDTH + 28, 160, 760, "Fix", gnss_um982::fix_quality_text(gnss.fix_quality), gnss.position_valid);
    char value[64];
    std::snprintf(value, sizeof(value), "%u   HDOP %.2f", static_cast<unsigned>(gnss.satellites), gnss.hdop);
    draw_value_row(LEFT_INFO_WIDTH + 28, 208, 760, tr(Txt::GnssSatellites), value);
    std::snprintf(value, sizeof(value), "%.2f km/h   %.1f°", gnss.speed_mps * 3.6F, gnss.course_degrees);
    draw_value_row(LEFT_INFO_WIDTH + 28, 256, 760, tr(Txt::GnssSpeedCourse), value);
    std::snprintf(value, sizeof(value), "%.7f   %.7f", gnss.latitude_degrees, gnss.longitude_degrees);
    draw_value_row(LEFT_INFO_WIDTH + 28, 304, 760, tr(Txt::GnssPosition), value);
    draw_value_row(LEFT_INFO_WIDTH + 28, 352, 760, "NTRIP", gnss.ntrip_enabled ? (gnss.ntrip_connected ? tr(Txt::NtripConnected) : tr(Txt::NtripWaiting)) : tr(Txt::NtripOff));
#if CONFIG_ISOVT_SECTION_CONTROL_ALLOW_RTK_FLOAT
    const char *FIX_GATE = tr(Txt::FixGateFloat);
#else
    const char *FIX_GATE = tr(Txt::FixGateFixed);
#endif
    draw_value_row(LEFT_INFO_WIDTH + 28, 400, 760, tr(Txt::SectionMinimum), FIX_GATE);
    std::snprintf(value, sizeof(value), tr(Txt::AutomationValue),
                  section_control::gate_state_text(sections.gate_state),
                  static_cast<unsigned>(sections.configured_sections));
    draw_value_row(LEFT_INFO_WIDTH + 28, 448, 760, tr(Txt::Automation), value, sections.gate_state == section_control::GateState::Ready);
    lcd_panel::draw_text(LEFT_INFO_WIDTH + 42, 526, 2, tr(Txt::OutputsLocked), 0x52AA);
}

void render_audio_page(std::vector<ScreenRect> &targets)
{
    draw_page_title(tr(Txt::MenuAudio), tr(Txt::AudioSubtitle));

    char value[32];
    std::snprintf(value, sizeof(value), "%u %%", static_cast<unsigned>(terminal_settings.control_volume));
    draw_value_row(LEFT_INFO_WIDTH + 28, 112, 480, tr(Txt::AudioControl), value, !terminal_settings.audio_muted);
    draw_screen_button(targets, LEFT_INFO_WIDTH + 530, 112, 120, 64, "-", vt_scene_renderer::TerminalAction::DecreaseControlVolume, true);
    draw_screen_button(targets, LEFT_INFO_WIDTH + 668, 112, 120, 64, "+", vt_scene_renderer::TerminalAction::IncreaseControlVolume, true);

    std::snprintf(value, sizeof(value), "%u %%", static_cast<unsigned>(terminal_settings.alarm_volume));
    draw_value_row(LEFT_INFO_WIDTH + 28, 202, 480, tr(Txt::AudioAlarms), value, !terminal_settings.audio_muted);
    draw_screen_button(targets, LEFT_INFO_WIDTH + 530, 202, 120, 64, "-", vt_scene_renderer::TerminalAction::DecreaseAlarmVolume, true);
    draw_screen_button(targets, LEFT_INFO_WIDTH + 668, 202, 120, 64, "+", vt_scene_renderer::TerminalAction::IncreaseAlarmVolume, true);

    draw_screen_button(targets,
                       LEFT_INFO_WIDTH + 28,
                       302,
                       760,
                       70,
                       terminal_settings.audio_muted ? tr(Txt::AudioMuted) : tr(Txt::AudioOn),
                       vt_scene_renderer::TerminalAction::ToggleAudioMute,
                       !terminal_settings.audio_muted,
                       true);
    draw_screen_button(targets, LEFT_INFO_WIDTH + 28, 396, 365, 76, tr(Txt::TestSignal), vt_scene_renderer::TerminalAction::TestControlAudio, true);
    draw_screen_button(targets, LEFT_INFO_WIDTH + 423, 396, 365, 76, tr(Txt::TestAlarm), vt_scene_renderer::TerminalAction::TestAlarmAudio, true);
    lcd_panel::draw_text(LEFT_INFO_WIDTH + 42, 514, 2, tr(Txt::AudioHint), 0x52AA);
}

#if CONFIG_ISOVT_KEYPAD
void render_keypad_page(std::vector<ScreenRect> &targets)
{
    using vt_scene_renderer::TerminalAction;
    draw_page_title(tr(Txt::MenuKeypad), tr(Txt::KeypadSubtitle));
    const int left = LEFT_INFO_WIDTH + 28;
    char value[32];
    std::snprintf(value, sizeof(value), "%u %%", static_cast<unsigned>(terminal_settings.key_light));
    draw_value_row(left, 90, 480, tr(Txt::KeypadKeyLight), value, terminal_settings.key_light > 0);
    draw_screen_button(targets, LEFT_INFO_WIDTH + 530, 90, 120, 48, "-", TerminalAction::DecreaseKeyLight, true);
    draw_screen_button(targets, LEFT_INFO_WIDTH + 668, 90, 120, 48, "+", TerminalAction::IncreaseKeyLight, true);
    std::snprintf(value, sizeof(value), "%u %%", static_cast<unsigned>(terminal_settings.strip_light));
    draw_value_row(left, 146, 480, tr(Txt::KeypadStripLight), value, terminal_settings.strip_light > 0);
    draw_screen_button(targets, LEFT_INFO_WIDTH + 530, 146, 120, 48, "-", TerminalAction::DecreaseStripLight, true);
    draw_screen_button(targets, LEFT_INFO_WIDTH + 668, 146, 120, 48, "+", TerminalAction::IncreaseStripLight, true);

    lcd_panel::draw_text(left, 212, 2, tr(Txt::KeypadTestHint), 0x1082);
    const std::pair<const char *, keypad::LightTest> TESTS[] = {
        { tr(Txt::LightRed), keypad::LightTest::Red },     { tr(Txt::LightGreen), keypad::LightTest::Green },
        { tr(Txt::LightBlue), keypad::LightTest::Blue },   { tr(Txt::LightWhite), keypad::LightTest::White },
        { tr(Txt::LightChase), keypad::LightTest::Chase }, { tr(Txt::LightOff), keypad::LightTest::Off },
    };
    const auto test = keypad::light_test();
    int row = 0;
    for (const auto &[label, item] : TESTS)
    {
        draw_screen_button(targets, left, 240 + row * 52, 280, 46, label, TerminalAction::SetLightTest, item == test);
        targets.back().target.picker_value = static_cast<std::uint8_t>(item);
        ++row;
    }

    // The keypad as it sits beside the display: F7-F12, strip, F1-F6
    const auto pressed = keypad::pressed_keys();
    const auto lights = keypad::page_lights(test, keypad::light_test_step(), pressed);
    const auto tile_colour = [](const keypad::Colour &colour) {
        return (colour == keypad::Colour{}) ? static_cast<std::uint16_t>(0x31A6) :
                                              static_cast<std::uint16_t>(((colour.red >> 3) << 11) | ((colour.green >> 2) << 5) | (colour.blue >> 3));
    };
    for (int index = 0; index < keypad::KEY_COUNT; ++index)
    {
        const bool inner = index >= 6;
        const int x = left + (inner ? 320 : 560);
        const int y = 240 + (index % 6) * 52;
        const bool held = (pressed & (1U << index)) != 0;
        const std::uint16_t face = held ? 0xFFE0 : tile_colour(lights.keys[index]);
        lcd_panel::fill_rect(x, y, 200, 46, face);
        draw_outline(x, y, 200, 46, CHROME_BORDER, held ? 3 : 1);
        std::snprintf(value, sizeof(value), "F%d", index + 1);
        lcd_panel::draw_text(x + 82, y + 16, 2, value, contrasting_text_colour(face));
    }
    for (int index = 0; index < keypad::STRIP_COUNT; ++index)
    {
        lcd_panel::fill_rect(left + 532, 240 + index * 52, 16, 46, tile_colour(lights.strip[index]));
    }
}
#endif

void render_information_page(std::vector<ScreenRect> &targets)
{
    draw_page_title(tr(Txt::MenuInformation), tr(Txt::InfoSubtitle));
    const esp_app_desc_t *app = esp_app_get_description();
    char software[48];
    std::snprintf(software, sizeof(software), "espVT %s", app->version);
    draw_value_row(LEFT_INFO_WIDTH + 28, 112, 760, tr(Txt::InfoSoftware), software, true);
    const std::uint8_t vt_version = vt_scene_renderer::running_vt_version();
    char version[64];
    if (terminal_settings.vt_version == vt_version)
    {
        std::snprintf(version, sizeof(version), "ISO 11783-6 VT %u", static_cast<unsigned>(vt_version));
    }
    else
    {
        std::snprintf(version, sizeof(version), tr(Txt::InfoVtVersionPending), static_cast<unsigned>(vt_version),
                      static_cast<unsigned>(terminal_settings.vt_version));
    }
    draw_value_row(LEFT_INFO_WIDTH + 28, 160, 580, tr(Txt::InfoVtVersion), version);
    draw_screen_button(targets, LEFT_INFO_WIDTH + 616, 160, 172, 47, tr(Txt::InfoVtVersionChange),
                       vt_scene_renderer::TerminalAction::OpenVtVersionPicker);
    char screen[48];
    std::snprintf(screen, sizeof(screen), tr(Txt::InfoScreenValue), board::LCD_WIDTH, board::LCD_HEIGHT);
    draw_value_row(LEFT_INFO_WIDTH + 28, 208, 760, tr(Txt::InfoScreen), screen);
    const auto layout = current_layout();
    char area[64];
    std::snprintf(area, sizeof(area), tr(Txt::InfoAreaSoftKeysValue), layout.data_mask_size, layout.data_mask_size,
                  SOFT_KEY_SLOTS, layout.soft_key_designator_size, layout.soft_key_designator_size);
    draw_value_row(LEFT_INFO_WIDTH + 28, 256, 760, tr(Txt::InfoAreaSoftKeys), area);
    draw_value_row(LEFT_INFO_WIDTH + 28, 304, 760, "AUX",
                   (vt_version == 2) ? "AUX-O type 1 (legacy)" : "AUX-N type 2");
    draw_value_row(LEFT_INFO_WIDTH + 28, 352, 760, tr(Txt::InfoPoolStorage), "SPIFFS flash");
    char heap[32];
    std::snprintf(heap, sizeof(heap), "%u KB", static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_8BIT) / 1024U));
    draw_value_row(LEFT_INFO_WIDTH + 28, 400, 760, tr(Txt::InfoFreeRam), heap);
    draw_value_row(LEFT_INFO_WIDTH + 28, 448, 760, tr(Txt::InfoDiagnostics), tr(Txt::InfoDiagnosticsScreenOnly));
    if (screen_capture::is_supported())
    {
        const bool to_share = screen_capture::get_settings().target == screen_capture::Target::NetworkShare;
        const int width = screen_capture::is_network_supported() ? 365 : 760;
        draw_screen_button(targets, LEFT_INFO_WIDTH + 28, 504, width, 64,
                           screen_capture::is_media_ready() ? tr(Txt::TakeScreenshot) :
                           to_share                         ? tr(Txt::ScreenshotNoShare) :
                                                              tr(Txt::ScreenshotNoStick),
                           vt_scene_renderer::TerminalAction::TakeScreenshot,
                           screen_capture::is_media_ready());
        if (screen_capture::is_network_supported())
        {
            draw_screen_button(targets, LEFT_INFO_WIDTH + 423, 504, 365, 64, tr(Txt::ScreenshotStorage),
                               vt_scene_renderer::TerminalAction::ShowScreenshotSettings);
        }
    }
}

const char *capture_link_text(char *buffer, std::size_t size)
{
    switch (network_share::link_state())
    {
        case network_share::LinkState::Starting:
            return tr(Txt::CaptureLinkStarting);
        case network_share::LinkState::Connecting:
            return tr(Txt::CaptureLinkConnecting);
        case network_share::LinkState::Connected:
            std::snprintf(buffer, size, tr(Txt::CaptureLinkConnected), network_share::ip_address().c_str());
            return buffer;
        case network_share::LinkState::CoprocessorTooOld:
            return tr(Txt::CaptureLinkC6TooOld);
        case network_share::LinkState::Failed:
            return tr(Txt::CaptureLinkFailed);
        default:
            return tr(Txt::CaptureLinkOff);
    }
}

// Menu page where the operator chooses where screenshots go and enters the
// Wi-Fi network and the share (Information > Storage location).
void render_screenshot_settings_page(std::vector<ScreenRect> &targets)
{
    draw_page_title(tr(Txt::MenuScreenshots), tr(Txt::ScreenshotsSubtitle));
    const auto settings = screen_capture::get_settings();
    const bool to_share = settings.target == screen_capture::Target::NetworkShare;
    draw_screen_button(targets, LEFT_INFO_WIDTH + 28, 100, 365, 60, tr(Txt::CaptureTargetUsb),
                       vt_scene_renderer::TerminalAction::SelectCaptureUsb, !to_share);
    draw_screen_button(targets, LEFT_INFO_WIDTH + 423, 100, 365, 60, tr(Txt::CaptureTargetNetwork),
                       vt_scene_renderer::TerminalAction::SelectCaptureNetwork, to_share);

    const auto shown = [](const std::string &value, bool secret) -> std::string {
        if (value.empty())
        {
            return tr(Txt::CaptureNotSet);
        }
        return secret ? std::string("********") : value;
    };
    struct Field
    {
        Txt label;
        const std::string *value;
        bool secret;
        vt_scene_renderer::TerminalAction action;
    };
    const Field FIELDS[] = {
        { Txt::CaptureWifiNetwork, &settings.network.wifi_ssid, false, vt_scene_renderer::TerminalAction::EditCaptureWifiSsid },
        { Txt::CaptureWifiPassword, &settings.network.wifi_password, true, vt_scene_renderer::TerminalAction::EditCaptureWifiPassword },
        { Txt::CaptureShareAddress, &settings.network.url, false, vt_scene_renderer::TerminalAction::EditCaptureShareUrl },
        { Txt::CaptureShareUser, &settings.network.user, false, vt_scene_renderer::TerminalAction::EditCaptureShareUser },
        { Txt::CaptureSharePassword, &settings.network.password, true, vt_scene_renderer::TerminalAction::EditCaptureSharePassword },
    };
    int y = 176;
    for (const auto &field : FIELDS)
    {
        draw_value_row(LEFT_INFO_WIDTH + 28, y, 600, tr(field.label), shown(*field.value, field.secret).c_str());
        draw_screen_button(targets, LEFT_INFO_WIDTH + 638, y, 150, 48, tr(Txt::CaptureChange), field.action);
        y += 56;
    }
    char status[64];
    draw_value_row(LEFT_INFO_WIDTH + 28, y, 760, tr(Txt::Status), capture_link_text(status, sizeof(status)),
                   network_share::link_state() == network_share::LinkState::Connected);
    lcd_panel::draw_text(LEFT_INFO_WIDTH + 42, y + 62, 2, tr(Txt::CaptureShareHint), 0x52AA);
}

// Menu page of the User-Layout screen (ISO 11783-6 4.7.2: the VT gives the
// operator access to it).
void render_user_layout_page(std::vector<ScreenRect> &targets)
{
    draw_page_title(tr(Txt::MenuUserLayout), tr(Txt::UserLayoutSubtitle));
    const auto mapping = user_layout::snapshot();
    unsigned windows = 0;
    unsigned key_groups = 0;
    for (const auto &entry : mapping.entries())
    {
        ++((entry.kind == user_layout::Kind::Window) ? windows : key_groups);
    }
    lcd_panel::draw_text(LEFT_INFO_WIDTH + 36, 126, 2,
                         ui_text::format(Txt::UserLayoutSummary, windows, key_groups).c_str(), 0x1082);
    lcd_panel::draw_text(LEFT_INFO_WIDTH + 36, 162, 2, tr(Txt::UserLayoutHint), 0x52AA);
    draw_screen_button(targets, LEFT_INFO_WIDTH + 28, 220, 760, 72, tr(Txt::UserLayoutShow),
                       vt_scene_renderer::TerminalAction::OpenUserLayout, true);
    draw_screen_button(targets, LEFT_INFO_WIDTH + 28, 312, 760, 72, tr(Txt::UserLayoutEdit),
                       vt_scene_renderer::TerminalAction::EditUserLayout);
}

void render_terminal_menu(
    std::vector<ScreenRect> &targets,
    const std::shared_ptr<isobus::VirtualTerminalServerManagedWorkingSet> &active_working_set,
    const std::vector<std::shared_ptr<isobus::VirtualTerminalServerManagedWorkingSet>> &working_sets,
    const std::vector<std::shared_ptr<isobus::VirtualTerminalServerManagedWorkingSet>> &auxiliary_working_sets)
{
    lcd_panel::fill(CHROME_DARK);
    lcd_panel::fill_rect(0, 0, LEFT_INFO_WIDTH, board::UI_HEIGHT, CHROME_DARK);
    lcd_panel::draw_text(18, 18, 3, "ISOBUS VT", CHROME_TEXT);
    lcd_panel::draw_text(18, 52, 2, tr(Txt::MenuSubtitle), CHROME_BORDER);

    struct NavigationItem
    {
        const char *label;
        vt_scene_renderer::TerminalAction action;
    };
    const NavigationItem ITEMS[] = {
        { tr(Txt::MenuMachines), vt_scene_renderer::TerminalAction::ShowMachines },
        { tr(Txt::MenuUserLayout), vt_scene_renderer::TerminalAction::ShowUserLayoutPage },
        { tr(Txt::MenuTerminal), vt_scene_renderer::TerminalAction::ShowTerminal },
        { "ISOBUS", vt_scene_renderer::TerminalAction::ShowIsobus },
        { "AUX-N", vt_scene_renderer::TerminalAction::ShowAuxN },
        { tr(Txt::MenuGnss), vt_scene_renderer::TerminalAction::ShowGnss },
        { tr(Txt::MenuAudio), vt_scene_renderer::TerminalAction::ShowAudio },
#if CONFIG_ISOVT_KEYPAD
        { tr(Txt::MenuKeypad), vt_scene_renderer::TerminalAction::ShowKeypad },
#endif
        { tr(Txt::MenuInformation), vt_scene_renderer::TerminalAction::ShowInformation },
    };
    // Nine items fit above the back button when they are a little closer
    const int pitch = std::min<int>(52, 414 / static_cast<int>(std::size(ITEMS)));
    int y = 88;
    for (const auto &item : ITEMS)
    {
        draw_screen_button(targets, 12, y, LEFT_INFO_WIDTH - 24, pitch - 6, item.label, item.action, terminal_page == item.action);
        y += pitch;
    }
    draw_screen_button(targets, 12, 506, LEFT_INFO_WIDTH - 24, 76, tr(Txt::MenuBack), vt_scene_renderer::TerminalAction::ToggleMenu, true);

    switch ((active_picker != Picker::None) ? vt_scene_renderer::TerminalAction::PickerSelect : terminal_page.load())
    {
        case vt_scene_renderer::TerminalAction::PickerSelect:
            render_picker_page(targets);
            break;
        case vt_scene_renderer::TerminalAction::ShowTerminal:
            render_terminal_page(targets);
            break;
        case vt_scene_renderer::TerminalAction::ShowUnits:
            render_units_page(targets);
            break;
        case vt_scene_renderer::TerminalAction::ShowIsobus:
            render_isobus_page(targets);
            break;
        case vt_scene_renderer::TerminalAction::ShowAuxN:
            render_aux_page(targets, active_working_set, auxiliary_working_sets);
            break;
        case vt_scene_renderer::TerminalAction::ShowGnss:
            render_gnss_page();
            break;
        case vt_scene_renderer::TerminalAction::ShowAudio:
            render_audio_page(targets);
            break;
#if CONFIG_ISOVT_KEYPAD
        case vt_scene_renderer::TerminalAction::ShowKeypad:
            render_keypad_page(targets);
            break;
#endif
        case vt_scene_renderer::TerminalAction::ShowInformation:
            render_information_page(targets);
            break;
        case vt_scene_renderer::TerminalAction::ShowScreenshotSettings:
            render_screenshot_settings_page(targets);
            break;
        case vt_scene_renderer::TerminalAction::ShowUserLayoutPage:
            render_user_layout_page(targets);
            break;
        default:
            render_machine_page(targets, active_working_set, working_sets);
            break;
    }

    if (terminal_notice)
    {
        lcd_panel::fill_rect(LEFT_INFO_WIDTH + 28, 560, board::UI_WIDTH - LEFT_INFO_WIDTH - 56, 30, CHROME_DARK);
        lcd_panel::draw_text(LEFT_INFO_WIDTH + 42, 568, 2, terminal_notice().c_str(), CHROME_TEXT);
    }
}

void add_editor_target(std::vector<ScreenRect> &targets,
                       int x,
                       int y,
                       int width,
                       int height,
                       vt_scene_renderer::EditorAction action,
                       std::uint16_t character = 0,
                       std::uint16_t index = 0)
{
    targets.push_back({
        .x = lcd_panel::to_lcd_x(x),
        .y = lcd_panel::to_lcd_y(y),
        .width = lcd_panel::to_lcd_x(x + width) - lcd_panel::to_lcd_x(x),
        .height = lcd_panel::to_lcd_y(y + height) - lcd_panel::to_lcd_y(y),
        .target = {
            .kind = vt_scene_renderer::HitKind::Editor,
            .editor_action = action,
            .editor_character = character,
            .editor_index = index,
        },
    });
}

void draw_editor_key_face(int x,
                          int y,
                          int width,
                          int height,
                          const char *label,
                          std::uint16_t background,
                          std::uint16_t border,
                          std::uint16_t text_color,
                          lcd_panel::TextEncoding encoding)
{
    lcd_panel::fill_rect(x, y, width, height, background);
    draw_outline(x, y, width, height, border, 2);
    const int text_scale = (lcd_panel::text_length(label) <= 2) ? 3 : 2;
    const int text_width = lcd_panel::text_length(label) * 6 * text_scale;
    lcd_panel::draw_text_sized(x + std::max(6, (width - text_width) / 2),
                               y + std::max(4, (height - 7 * text_scale) / 2),
                               6 * text_scale,
                               7 * text_scale,
                               label,
                               text_color,
                               false,
                               false,
                               false,
                               encoding);
}

void draw_editor_key(std::vector<ScreenRect> &targets,
                     int x,
                     int y,
                     int width,
                     int height,
                     const char *label,
                     vt_scene_renderer::EditorAction action,
                     std::uint16_t character = 0,
                     std::uint16_t index = 0,
                     bool active = false,
                     lcd_panel::TextEncoding encoding = lcd_panel::TextEncoding::UTF8,
                     bool highlighted = false)
{
    // A highlighted key (the selected list item) is yellow, VT colour 14
    draw_editor_key_face(x,
                         y,
                         width,
                         height,
                         label,
                         active ? CHROME_ACTIVE : (highlighted ? 0xFFE0 : 0xDEFB),
                         active ? CHROME_TEXT : CHROME_DARK,
                         active ? CHROME_TEXT : CHROME_DARK,
                         encoding);
    add_editor_target(targets, x, y, width, height, action, character, index);
}

// A key whose character the edited field cannot hold: greyed out, no touch target.
void draw_disabled_editor_key(int x, int y, int width, int height, const char *label)
{
    draw_editor_key_face(x, y, width, height, label, 0xF7BE, 0xC618, 0xB596, lcd_panel::TextEncoding::UTF8);
}

lcd_panel::TextEncoding editor_encoding(vt_scene_renderer::EditorTextEncoding encoding)
{
    switch (encoding)
    {
        case vt_scene_renderer::EditorTextEncoding::ISO8859_15:
            return lcd_panel::TextEncoding::ISO8859_15;
        case vt_scene_renderer::EditorTextEncoding::ISO8859_2:
            return lcd_panel::TextEncoding::ISO8859_2;
        case vt_scene_renderer::EditorTextEncoding::ISO8859_4:
            return lcd_panel::TextEncoding::ISO8859_4;
        case vt_scene_renderer::EditorTextEncoding::ISO8859_5:
            return lcd_panel::TextEncoding::ISO8859_5;
        case vt_scene_renderer::EditorTextEncoding::ISO8859_7:
            return lcd_panel::TextEncoding::ISO8859_7;
        case vt_scene_renderer::EditorTextEncoding::UTF8:
            return lcd_panel::TextEncoding::UTF8;
        default:
            return lcd_panel::TextEncoding::ISO8859_1;
    }
}

text_keyboard::Charset keyboard_charset(vt_scene_renderer::EditorTextEncoding encoding)
{
    switch (encoding)
    {
        case vt_scene_renderer::EditorTextEncoding::ISO8859_15:
            return text_keyboard::Charset::Latin9;
        case vt_scene_renderer::EditorTextEncoding::ISO8859_2:
            return text_keyboard::Charset::Latin2;
        case vt_scene_renderer::EditorTextEncoding::ISO8859_4:
            return text_keyboard::Charset::Latin4;
        case vt_scene_renderer::EditorTextEncoding::ISO8859_5:
            return text_keyboard::Charset::Cyrillic;
        case vt_scene_renderer::EditorTextEncoding::ISO8859_7:
            return text_keyboard::Charset::Greek;
        case vt_scene_renderer::EditorTextEncoding::UTF8:
            return text_keyboard::Charset::Unicode;
        default:
            return text_keyboard::Charset::Latin1;
    }
}

// The bytes of a character in the edited field's encoding (code page byte, or
// UTF-8 for a WideString); empty when the field cannot hold it.
std::string encode_for_field(std::uint16_t codepoint, vt_scene_renderer::EditorTextEncoding encoding)
{
    const auto panel_encoding = editor_encoding(encoding);
    return text_keyboard::encode(codepoint, keyboard_charset(encoding), [panel_encoding](std::uint8_t value) {
        return lcd_panel::decode_iso8859(value, panel_encoding);
    });
}

// Whether the operator may type this character into the edited Input String:
// the field's encoding must hold it and its Input Attributes or Extended Input
// Attributes must allow it (ISO 11783-6 B.14.5, B.14.6).
bool editor_accepts(const InputEditorState &editor, std::uint16_t codepoint)
{
    if (encode_for_field(codepoint, editor.text_encoding).empty())
    {
        return false;
    }
    const auto panel_encoding = editor_encoding(editor.text_encoding);
    return input_validation::allows(editor.validation, codepoint, [panel_encoding](std::uint8_t value) {
        return lcd_panel::decode_iso8859(value, panel_encoding);
    });
}

enum class EditorIcon : std::uint8_t
{
    Left,
    Right,
    Home,
    End,
    Backspace,
};

// Filled triangle pointing left or right, its tip at tip_x, centred on center_y.
void fill_editor_triangle(int tip_x, int center_y, int width, int height, bool left, std::uint16_t color)
{
    for (int column = 0; column < width; ++column)
    {
        const int half = (column * height) / (2 * width);
        const int x = left ? (tip_x + column) : (tip_x - column);
        lcd_panel::fill_rect(x, center_y - half, 1, 2 * half + 1, color);
    }
}

// Cursor key with a drawn symbol (the embedded font has no arrows):
// < Left, > Right, |< Home, >| End, and the erase-to-the-left symbol for Backspace.
void draw_editor_icon_key(std::vector<ScreenRect> &targets,
                          int x,
                          int y,
                          int width,
                          int height,
                          EditorIcon icon,
                          vt_scene_renderer::EditorAction action)
{
    draw_editor_key(targets, x, y, width, height, "", action);
    constexpr int TRIANGLE_WIDTH = 18;
    constexpr int TRIANGLE_HEIGHT = 26;
    constexpr int BAR_WIDTH = 4;
    constexpr int BAR_GAP = 3;
    const bool with_bar = (icon == EditorIcon::Home) || (icon == EditorIcon::End);
    const int symbol_width = TRIANGLE_WIDTH + (with_bar ? (BAR_GAP + BAR_WIDTH) : 0);
    const int left = x + (width - symbol_width) / 2;
    const int center_y = y + height / 2;
    switch (icon)
    {
        case EditorIcon::Left:
            fill_editor_triangle(left, center_y, TRIANGLE_WIDTH, TRIANGLE_HEIGHT, true, CHROME_DARK);
            break;
        case EditorIcon::Right:
            fill_editor_triangle(left + TRIANGLE_WIDTH - 1, center_y, TRIANGLE_WIDTH, TRIANGLE_HEIGHT, false, CHROME_DARK);
            break;
        case EditorIcon::Home:
            lcd_panel::fill_rect(left, center_y - TRIANGLE_HEIGHT / 2, BAR_WIDTH, TRIANGLE_HEIGHT + 1, CHROME_DARK);
            fill_editor_triangle(left + BAR_WIDTH + BAR_GAP, center_y, TRIANGLE_WIDTH, TRIANGLE_HEIGHT, true, CHROME_DARK);
            break;
        case EditorIcon::End:
            fill_editor_triangle(left + TRIANGLE_WIDTH - 1, center_y, TRIANGLE_WIDTH, TRIANGLE_HEIGHT, false, CHROME_DARK);
            lcd_panel::fill_rect(left + TRIANGLE_WIDTH + BAR_GAP, center_y - TRIANGLE_HEIGHT / 2, BAR_WIDTH, TRIANGLE_HEIGHT + 1, CHROME_DARK);
            break;
        case EditorIcon::Backspace:
        {
            // The usual erase-to-the-left symbol: a left-pointing tag with an x
            constexpr int TIP_WIDTH = 13;
            constexpr int BODY_WIDTH = 28;
            const int tag_left = x + (width - TIP_WIDTH - BODY_WIDTH) / 2;
            const int body_left = tag_left + TIP_WIDTH;
            fill_editor_triangle(tag_left, center_y, TIP_WIDTH + 1, TRIANGLE_HEIGHT, true, CHROME_DARK);
            lcd_panel::fill_rect(body_left, center_y - TRIANGLE_HEIGHT / 2, BODY_WIDTH, TRIANGLE_HEIGHT + 1, CHROME_DARK);
            constexpr int CROSS = 12;
            const int cross_x = body_left + (BODY_WIDTH - CROSS) / 2;
            const int cross_y = center_y - CROSS / 2;
            for (int step = 0; step < CROSS; ++step)
            {
                lcd_panel::fill_rect(cross_x + step, cross_y + step, 2, 2, 0xFFFF);
                lcd_panel::fill_rect(cross_x + CROSS - 1 - step, cross_y + step, 2, 2, 0xFFFF);
            }
            break;
        }
    }
}

// Shift key with a drawn up arrow (the font has no U+21E7): highlighted while
// Shift is on, with a bar under the arrow for Caps Lock.
void draw_editor_shift_key(std::vector<ScreenRect> &targets, int x, int y, int width, int height, text_keyboard::Shift shift)
{
    const bool on = shift != text_keyboard::Shift::Off;
    draw_editor_key(targets, x, y, width, height, "", vt_scene_renderer::EditorAction::Shift, 0, 0, on);
    const std::uint16_t color = on ? CHROME_TEXT : CHROME_DARK;
    constexpr int HEAD_WIDTH = 30;
    constexpr int HEAD_HEIGHT = 15;
    constexpr int STEM_WIDTH = 14;
    constexpr int STEM_HEIGHT = 11;
    constexpr int BAR_GAP = 4;
    constexpr int BAR_HEIGHT = 4;
    const bool locked = shift == text_keyboard::Shift::Locked;
    const int symbol_height = HEAD_HEIGHT + STEM_HEIGHT + (locked ? (BAR_GAP + BAR_HEIGHT) : 0);
    const int center_x = x + width / 2;
    const int top = y + (height - symbol_height) / 2;
    for (int row = 0; row < HEAD_HEIGHT; ++row)
    {
        const int half = (row * HEAD_WIDTH) / (2 * HEAD_HEIGHT);
        lcd_panel::fill_rect(center_x - half, top + row, 2 * half + 1, 1, color);
    }
    lcd_panel::fill_rect(center_x - STEM_WIDTH / 2, top + HEAD_HEIGHT, STEM_WIDTH + 1, STEM_HEIGHT, color);
    if (locked)
    {
        lcd_panel::fill_rect(center_x - HEAD_WIDTH / 2, top + HEAD_HEIGHT + STEM_HEIGHT + BAR_GAP, HEAD_WIDTH + 1, BAR_HEIGHT, color);
    }
}

// Edit field with the visible part of the value, the cursor, scroll marks where
// text is hidden, and one touch zone per character boundary.
void draw_editor_field(std::vector<ScreenRect> &targets, const InputEditorState &editor)
{
    lcd_panel::fill_rect(EDITOR_FIELD_X, EDITOR_FIELD_Y, EDITOR_FIELD_WIDTH, EDITOR_FIELD_HEIGHT, 0xFFFF);
    draw_outline(EDITOR_FIELD_X, EDITOR_FIELD_Y, EDITOR_FIELD_WIDTH, EDITOR_FIELD_HEIGHT, CHROME_DARK, 2);
    const auto &buffer = editor.text;
    const std::size_t text_length = text_edit::length(buffer);
    const std::size_t scroll = text_edit::scroll_for_cursor(buffer.cursor, buffer.scroll, EDITOR_COLUMNS, text_length);
    const std::string shown = text_edit::slice(buffer.text, buffer.encoding, scroll, EDITOR_COLUMNS);
    const int text_y = EDITOR_FIELD_Y + (EDITOR_FIELD_HEIGHT - EDITOR_CELL_HEIGHT) / 2;
    lcd_panel::draw_text_sized(EDITOR_TEXT_X,
                               text_y,
                               EDITOR_CELL_WIDTH,
                               EDITOR_CELL_HEIGHT,
                               shown.empty() ? " " : shown.c_str(),
                               CHROME_DARK,
                               false,
                               false,
                               false,
                               editor_encoding(editor.text_encoding));
    const int center_y = EDITOR_FIELD_Y + EDITOR_FIELD_HEIGHT / 2;
    if (scroll > 0)
    {
        fill_editor_triangle(EDITOR_FIELD_X + 5, center_y, 7, 14, true, CHROME_BORDER);
    }
    if ((scroll + EDITOR_COLUMNS) < text_length)
    {
        fill_editor_triangle(EDITOR_FIELD_X + EDITOR_FIELD_WIDTH - 6, center_y, 7, 14, false, CHROME_BORDER);
    }
    const int cursor_x = EDITOR_TEXT_X + static_cast<int>(buffer.cursor - scroll) * EDITOR_CELL_WIDTH;
    lcd_panel::fill_rect(cursor_x - 1, EDITOR_FIELD_Y + 10, 3, EDITOR_FIELD_HEIGHT - 20, CHROME_ACTIVE);
    for (const auto &zone : text_edit::tap_zones(EDITOR_FIELD_X,
                                                 EDITOR_FIELD_WIDTH,
                                                 EDITOR_TEXT_X,
                                                 EDITOR_CELL_WIDTH,
                                                 scroll,
                                                 EDITOR_COLUMNS,
                                                 text_length))
    {
        add_editor_target(targets,
                          zone.x,
                          EDITOR_FIELD_Y,
                          zone.width,
                          EDITOR_FIELD_HEIGHT,
                          vt_scene_renderer::EditorAction::SetCursor,
                          '\0',
                          static_cast<std::uint16_t>(zone.index));
    }
}

void render_input_editor(std::vector<ScreenRect> &targets, RenderContext *context = nullptr)
{
    InputEditorState editor;
    {
        std::lock_guard<std::mutex> lock(input_editor_mutex);
        editor = input_editor;
    }
    if (!editor.open)
    {
        return;
    }

    targets.clear();
    lcd_panel::reset_view_transform();
    lcd_panel::reset_clip_rect();
    lcd_panel::fill(CHROME_DARK);
    constexpr int panel_x = 54;
    constexpr int panel_y = 24;
    constexpr int panel_width = 916;
    constexpr int panel_height = 552;
    lcd_panel::fill_rect(panel_x, panel_y, panel_width, panel_height, 0xFFFF);
    draw_outline(panel_x, panel_y, panel_width, panel_height, CHROME_BORDER, 3);

    const char *title = !editor.title.empty() ? editor.title.c_str() :
                        editor.kind == vt_scene_renderer::InputEditorKind::Number ? tr(Txt::EditorNumber) :
                        editor.kind == vt_scene_renderer::InputEditorKind::Text ? tr(Txt::EditorText) :
                                                                                 tr(Txt::EditorList);
    lcd_panel::fill_rect(panel_x, panel_y, panel_width, 58, CHROME_BACKGROUND);
    lcd_panel::draw_text(panel_x + 24, panel_y + 17, 3, title, CHROME_TEXT);

    if (editor.kind == vt_scene_renderer::InputEditorKind::List)
    {
        // Five rows end above the ESC/OK row
        const int visible_rows = 5;
        const int first = std::clamp<int>(static_cast<int>(editor.selected_index) - visible_rows / 2,
                                          0,
                                          std::max(0, static_cast<int>(editor.list_items.size()) - visible_rows));
        for (int row = 0; row < visible_rows; ++row)
        {
            const int index = first + row;
            if (index >= static_cast<int>(editor.list_items.size()))
            {
                break;
            }
            const int y = panel_y + 76 + row * 66;
            const auto &item = editor.list_items[static_cast<std::size_t>(index)];
            const int row_x = panel_x + 26;
            const int row_width = panel_width - 192;
            constexpr int ROW_HEIGHT = 56;
            const bool selected = index == editor.selected_index;
            std::shared_ptr<isobus::VTObject> item_object;
            std::shared_ptr<isobus::VTObject> measured_object;
            if ((item.object_id != NULL_OBJECT_ID) && (context != nullptr))
            {
                item_object = find_object(context->object_tree, item.object_id);
                measured_object = resolve_object_pointer_chain(context->object_tree, item_object);
            }
            if (item_object && measured_object)
            {
                // The item is drawn as its own object, with its colours and font,
                // scaled to fill the row (at most 4:1); the selection is a frame
                // around it, so the item's look stays visible.
                // The selected item sits on yellow (VT colour 14), the others on white;
                // the item object keeps its own colours on top
                lcd_panel::fill_rect(row_x, y, row_width, ROW_HEIGHT, selected ? 0xFFE0 : 0xFFFF);
                add_editor_target(targets, row_x, y, row_width, ROW_HEIGHT,
                                  vt_scene_renderer::EditorAction::Select, '\0', static_cast<std::uint16_t>(index));
                std::vector<ScreenRect> ignored_targets;
                RenderContext item_context = {
                    .working_set = context->working_set,
                    .object_tree = context->object_tree,
                    .data_mask_id = context->data_mask_id,
                    .targets = ignored_targets,
                };
                constexpr int INSET = 7;
                const int inner_width = row_width - 2 * INSET;
                const int inner_height = ROW_HEIGHT - 2 * INSET;
                const int item_width = std::max(1, static_cast<int>(measured_object->get_width()));
                const int item_height = std::max(1, static_cast<int>(measured_object->get_height()));
                int numerator = inner_height;
                int denominator = item_height;
                if (item_width * inner_height > inner_width * item_height)
                {
                    numerator = inner_width;
                    denominator = item_width;
                }
                if (numerator > 4 * denominator)
                {
                    numerator = 4;
                    denominator = 1;
                }
                const int drawn_width = item_width * numerator / denominator;
                const int drawn_height = item_height * numerator / denominator;
                lcd_panel::set_clip_rect(row_x + INSET, y + INSET, inner_width, inner_height);
                lcd_panel::set_view_transform(row_x + INSET + (inner_width - drawn_width) / 2,
                                              y + INSET + (inner_height - drawn_height) / 2,
                                              numerator,
                                              denominator);
                render_object(item_context, item_object, 0, 0, 1);
                lcd_panel::reset_view_transform();
                lcd_panel::reset_clip_rect();
            }
            else
            {
                draw_editor_key(targets,
                                row_x,
                                y,
                                row_width,
                                ROW_HEIGHT,
                                item.label.c_str(),
                                vt_scene_renderer::EditorAction::Select,
                                '\0',
                                static_cast<std::uint16_t>(index),
                                false,
                                editor_encoding(item.encoding),
                                selected);
            }
            if (selected)
            {
                // Dark frame, so the selection shows also around a yellow item
                draw_outline(row_x, y, row_width, ROW_HEIGHT, 0x0000, 3);
            }
            else
            {
                draw_outline(row_x, y, row_width, ROW_HEIGHT, CHROME_DARK, 1);
            }
        }
        draw_editor_key(targets, panel_x + panel_width - 142, panel_y + 92, 112, 72, tr(Txt::KeyUp), vt_scene_renderer::EditorAction::Previous);
        draw_editor_key(targets, panel_x + panel_width - 142, panel_y + 178, 112, 72, tr(Txt::KeyDown), vt_scene_renderer::EditorAction::Next);
        // ESC left of OK in the bottom row, where the text keyboard has them
        draw_editor_key(targets, panel_x + 566, panel_y + 430, 140, 66, tr(Txt::KeyEsc), vt_scene_renderer::EditorAction::Cancel);
        draw_editor_key(targets, panel_x + 718, panel_y + 430, 140, 66, "OK", vt_scene_renderer::EditorAction::Confirm, '\0', 0, true);
        return;
    }

    static_assert((EDITOR_FIELD_X == panel_x + 24) && (EDITOR_FIELD_Y == panel_y + 74) &&
                      (EDITOR_FIELD_WIDTH == panel_width - 48),
                  "edit field must stay inside the editor panel");
    draw_editor_field(targets, editor);

    if (editor.kind == vt_scene_renderer::InputEditorKind::Number)
    {
        constexpr const char *keys[] = { "7", "8", "9", "4", "5", "6", "1", "2", "3", "-", "0", "." };
        for (int index = 0; index < 12; ++index)
        {
            const int column = index % 3;
            const int row = index / 3;
            const char character = keys[index][0];
            draw_editor_key(targets,
                            panel_x + 24 + column * 150,
                            panel_y + 158 + row * 88,
                            136,
                            76,
                            keys[index],
                            vt_scene_renderer::EditorAction::Character,
                            character);
        }
        // Backspace top right, as on any keyboard
        draw_editor_key(targets, panel_x + 500, panel_y + 158, 170, 76, tr(Txt::KeyClear), vt_scene_renderer::EditorAction::Clear);
        draw_editor_icon_key(targets, panel_x + 688, panel_y + 158, 170, 76, EditorIcon::Backspace, vt_scene_renderer::EditorAction::Backspace);
        draw_editor_icon_key(targets, panel_x + 500, panel_y + 246, 170, 76, EditorIcon::Left, vt_scene_renderer::EditorAction::CursorLeft);
        draw_editor_icon_key(targets, panel_x + 688, panel_y + 246, 170, 76, EditorIcon::Right, vt_scene_renderer::EditorAction::CursorRight);
        draw_editor_icon_key(targets, panel_x + 500, panel_y + 334, 170, 76, EditorIcon::Home, vt_scene_renderer::EditorAction::CursorHome);
        draw_editor_icon_key(targets, panel_x + 688, panel_y + 334, 170, 76, EditorIcon::End, vt_scene_renderer::EditorAction::CursorEnd);
        draw_editor_key(targets, panel_x + 500, panel_y + 422, 170, 76, tr(Txt::KeyEsc), vt_scene_renderer::EditorAction::Cancel);
        draw_editor_key(targets, panel_x + 688, panel_y + 422, 170, 76, "OK", vt_scene_renderer::EditorAction::Confirm, '\0', 0, true);
        return;
    }

    // Text keyboard, like a phone: lowercase letters, Shift for one uppercase
    // letter (tapped twice: Caps Lock), "?123" for two symbol pages and extra
    // letter pages for the field's code page. Keys the field's encoding cannot
    // hold, or its Input Attributes do not allow, are greyed out.
    //   1 2 3 4 5 6 7 8 9 0 <x|
    //    q w e r t y u i o p
    //   ^ a s d f g h j k l äöü
    //  |< <  z x c v b n m  > >|
    //  ?123 Clear  Space  ESC OK
    constexpr int KEY_WIDTH = 76;
    constexpr int KEY_HEIGHT = 58;
    constexpr int KEY_GAP = 6;
    constexpr int KEY_STEP = KEY_WIDTH + KEY_GAP;
    constexpr int ROW_STEP = 67;
    constexpr int FIRST_ROW_Y = panel_y + 150;
    const auto row_start = [](int keys) {
        return panel_x + (panel_width - (keys * KEY_WIDTH + (keys - 1) * KEY_GAP)) / 2;
    };
    const auto charset = keyboard_charset(editor.text_encoding);
    const auto &keyboard = editor.keyboard;
    const auto draw_character_key = [&](int x, int y, std::uint16_t codepoint) {
        const std::uint16_t shown = text_keyboard::shown_character(keyboard, codepoint);
        std::string label;
        text_edit::append_utf8(label, shown);
        if (!editor_accepts(editor, shown))
        {
            draw_disabled_editor_key(x, y, KEY_WIDTH, KEY_HEIGHT, label.c_str());
            return;
        }
        draw_editor_key(targets, x, y, KEY_WIDTH, KEY_HEIGHT, label.c_str(), vt_scene_renderer::EditorAction::Character, codepoint);
    };
    const auto draw_page_key = [&](int x, int y, int width, int height, std::uint8_t page) {
        draw_editor_key(targets,
                        x,
                        y,
                        width,
                        height,
                        text_keyboard::page_label(page, charset).c_str(),
                        vt_scene_renderer::EditorAction::KeyboardPage,
                        0,
                        page);
    };

    // Digits, then Backspace, as on any keyboard
    {
        const int start_x = row_start(11);
        for (int column = 0; column < 10; ++column)
        {
            draw_character_key(start_x + column * KEY_STEP, FIRST_ROW_Y, static_cast<std::uint16_t>('0' + (column + 1) % 10));
        }
        draw_editor_icon_key(targets, start_x + 10 * KEY_STEP, FIRST_ROW_Y, KEY_WIDTH, KEY_HEIGHT, EditorIcon::Backspace, vt_scene_renderer::EditorAction::Backspace);
    }

    const auto keys = text_keyboard::page_keys(keyboard.page, charset);
    constexpr int ROW_KEYS[] = { text_keyboard::ROW1_KEYS, text_keyboard::ROW2_KEYS, text_keyboard::ROW3_KEYS };
    std::size_t key_index = 0;
    for (int row = 0; row < 3; ++row)
    {
        const int y = FIRST_ROW_Y + (row + 1) * ROW_STEP;
        const int start_x = row_start(ROW_KEYS[row]);
        for (int column = 0; column < ROW_KEYS[row]; ++column, ++key_index)
        {
            const auto &key = keys[key_index];
            const int x = start_x + column * KEY_STEP;
            switch (key.kind)
            {
                case text_keyboard::KeyKind::Character:
                    draw_character_key(x, y, key.codepoint);
                    break;
                case text_keyboard::KeyKind::Shift:
                    draw_editor_shift_key(targets, x, y, KEY_WIDTH, KEY_HEIGHT, keyboard.shift);
                    break;
                case text_keyboard::KeyKind::Page:
                    draw_page_key(x, y, KEY_WIDTH, KEY_HEIGHT, key.page);
                    break;
                case text_keyboard::KeyKind::Empty:
                    break;
            }
        }
        if (row == 2)
        {
            // Cursor keys beside the bottom letter row: |< < on the left, > >| on the right.
            const int end_x = start_x + ROW_KEYS[row] * KEY_STEP;
            draw_editor_icon_key(targets, start_x - 2 * KEY_STEP, y, KEY_WIDTH, KEY_HEIGHT, EditorIcon::Home, vt_scene_renderer::EditorAction::CursorHome);
            draw_editor_icon_key(targets, start_x - KEY_STEP, y, KEY_WIDTH, KEY_HEIGHT, EditorIcon::Left, vt_scene_renderer::EditorAction::CursorLeft);
            draw_editor_icon_key(targets, end_x, y, KEY_WIDTH, KEY_HEIGHT, EditorIcon::Right, vt_scene_renderer::EditorAction::CursorRight);
            draw_editor_icon_key(targets, end_x + KEY_STEP, y, KEY_WIDTH, KEY_HEIGHT, EditorIcon::End, vt_scene_renderer::EditorAction::CursorEnd);
        }
    }
    // ESC and OK keep their place at the bottom right (AEF operators look for them there).
    draw_page_key(panel_x + 30, panel_y + 430, 140, 66, text_keyboard::bottom_page_key(keyboard.page).page);
    draw_editor_key(targets, panel_x + 182, panel_y + 430, 140, 66, tr(Txt::KeyClear), vt_scene_renderer::EditorAction::Clear);
    if (editor_accepts(editor, ' '))
    {
        draw_editor_key(targets, panel_x + 334, panel_y + 430, 220, 66, tr(Txt::KeySpace), vt_scene_renderer::EditorAction::Character, ' ');
    }
    else
    {
        draw_disabled_editor_key(panel_x + 334, panel_y + 430, 220, 66, tr(Txt::KeySpace));
    }
    draw_editor_key(targets, panel_x + 566, panel_y + 430, 140, 66, tr(Txt::KeyEsc), vt_scene_renderer::EditorAction::Cancel);
    draw_editor_key(targets, panel_x + 718, panel_y + 430, 140, 66, "OK", vt_scene_renderer::EditorAction::Confirm, '\0', 0, true);
}

// The VT's own alarm ACK key, in the left frame below MENU
constexpr int ALARM_ACK_HEIGHT = 120;
constexpr int MENU_BOTTOM = (board::LCD_HEIGHT - 196) / 2 + 196;
constexpr int ALARM_ACK_Y = MENU_BOTTOM + std::max(8, std::min(32, (board::LCD_HEIGHT - MENU_BOTTOM - ALARM_ACK_HEIGHT) / 2));
static_assert(ALARM_ACK_Y + ALARM_ACK_HEIGHT <= board::LCD_HEIGHT, "ACK key must fit below MENU");

// Placeholders in the free area around an unscaled mask, for widgets such as a
// camera picture or the steering system
void draw_widget_boxes(const VTLayout &layout)
{
    constexpr const char *NAMES[mask_layout::WIDGET_BOXES] = { "A", "B", "C" };
    constexpr int LETTER_WIDTH = 36;
    constexpr int LETTER_HEIGHT = 69;
    for (int index = 0; index < mask_layout::WIDGET_BOXES; ++index)
    {
        const auto box = mask_layout::widget_box(index, layout.screen_x, layout.screen_height, MENU_STRIP_WIDTH,
                                                 board::LCD_WIDTH, board::LCD_HEIGHT);
        lcd_panel::fill_rect(box.x, box.y, box.width, box.height, CHROME_BACKGROUND);
        draw_outline(box.x, box.y, box.width, box.height, CHROME_BORDER, 1);
        lcd_panel::draw_text_sized(box.x + (box.width - LETTER_WIDTH) / 2, box.y + (box.height - LETTER_HEIGHT) / 2,
                                   LETTER_WIDTH, LETTER_HEIGHT, NAMES[index], CHROME_BORDER);
    }
}

// Switches between the full screen and the 1:1 mask, in the bottom left corner
// below the alarm ACK key. The symbol is the LCD with the mask as a press will
// show it.
void draw_mask_scale_button(std::vector<ScreenRect> &targets, const VTLayout &layout)
{
    constexpr int MARGIN = 6;
    constexpr int x = 16;
    constexpr int width = 64;
    constexpr int height = std::min(64, board::LCD_HEIGHT - (ALARM_ACK_Y + ALARM_ACK_HEIGHT) - 2 * MARGIN);
    static_assert(height >= 36, "The scale button must fit below the ACK key");
    constexpr int y = board::LCD_HEIGHT - MARGIN - height;
    lcd_panel::fill_rect(x, y, width, height, CHROME_BACKGROUND);
    draw_outline(x, y, width, height, CHROME_TEXT, 2);
    constexpr int symbol_width = 40;
    constexpr int symbol_height = 24;
    constexpr int symbol_x = x + (width - symbol_width) / 2;
    constexpr int symbol_y = y + (height - symbol_height) / 2;
    draw_outline(symbol_x, symbol_y, symbol_width, symbol_height, CHROME_TEXT, 2);
    const int mask_width = layout.unscaled ? symbol_width - 8 : symbol_width / 2;
    const int mask_height = layout.unscaled ? symbol_height - 8 : symbol_height / 2;
    lcd_panel::fill_rect(symbol_x + symbol_width - 4 - mask_width, symbol_y + 4, mask_width, mask_height, CHROME_ACTIVE);
    add_screen_target(targets, x, y, width, height, vt_scene_renderer::TerminalAction::ToggleMaskScale);
}

// Everything around the data mask, soft key and working set areas: the gap,
// the borders, the MENU button and the diagnostics overlay.
void draw_screen_chrome(std::vector<ScreenRect> &targets, const VTLayout &layout)
{
    set_logical_clip(layout.working_set_bar_width,
                     0,
                     layout.working_set_gap,
                     layout.data_mask_size);
    lcd_panel::fill_rect(layout.working_set_bar_width,
                         0,
                         layout.working_set_gap,
                         layout.data_mask_size,
                         CHROME_DARK);
    lcd_panel::reset_view_transform();
    lcd_panel::reset_clip_rect();
    lcd_panel::fill_rect(0, 0, layout.screen_x, board::LCD_HEIGHT, CHROME_DARK);
    const int content_right = screen_x(layout.content_width);
    lcd_panel::fill_rect(content_right,
                         0,
                         board::LCD_WIDTH - content_right,
                         board::LCD_HEIGHT,
                         CHROME_BACKGROUND);
    if (layout.unscaled)
    {
        // Free area below the mask; the one left of it is filled above
        lcd_panel::fill_rect(layout.screen_x, layout.screen_height, board::LCD_WIDTH - layout.screen_x,
                             board::LCD_HEIGHT - layout.screen_height, CHROME_DARK);
        draw_widget_boxes(layout);
    }
    constexpr int menu_x = 16;
    constexpr int menu_y = (board::LCD_HEIGHT - 196) / 2;
    constexpr int menu_width = 64;
    constexpr int menu_height = 196;
    lcd_panel::fill_rect(menu_x, menu_y, menu_width, menu_height, CHROME_ACTIVE);
    draw_outline(menu_x, menu_y, menu_width, menu_height, CHROME_TEXT, 3);
    lcd_panel::fill_rect(menu_x + 18, menu_y + 18, 28, 4, CHROME_TEXT);
    lcd_panel::fill_rect(menu_x + 18, menu_y + 29, 28, 4, CHROME_TEXT);
    lcd_panel::fill_rect(menu_x + 18, menu_y + 40, 28, 4, CHROME_TEXT);
    lcd_panel::draw_text(menu_x + 26, menu_y + 65, 2, "M", CHROME_TEXT);
    lcd_panel::draw_text(menu_x + 26, menu_y + 93, 2, "E", CHROME_TEXT);
    lcd_panel::draw_text(menu_x + 26, menu_y + 121, 2, "N", CHROME_TEXT);
    lcd_panel::draw_text(menu_x + 26, menu_y + 149, 2, "U", CHROME_TEXT);
    add_screen_target(targets, menu_x, menu_y, menu_width, menu_height, vt_scene_renderer::TerminalAction::ToggleMenu);
    if (mask_layout::can_be_unscaled(layout.data_mask_size, board::LCD_HEIGHT))
    {
        draw_mask_scale_button(targets, layout);
    }

    draw_diagnostics_overlay();
}

// The VT's own alarm ACK means (ISO 11783-6 4.2 d, 4.6.14 e): no Key object
// can be the ACK, as key code 0 is reserved for it. It sits in the left frame
// below MENU while an Alarm Mask is shown, also when the mask has no Soft Key
// Mask. A press sends Soft Key Activation with key code 0, Key object NULL and
// the Alarm Mask as parent. The working set decides whether the alarm ends.
void draw_alarm_ack(std::vector<ScreenRect> &targets, std::uint16_t alarm_mask_id)
{
    constexpr std::uint16_t ACK_RED = 0xC000;
    constexpr int ack_x = 16;
    constexpr int ack_width = 64;
    constexpr int ack_height = ALARM_ACK_HEIGHT;
    constexpr int ack_y = ALARM_ACK_Y;
    lcd_panel::reset_view_transform();
    lcd_panel::reset_clip_rect();
    lcd_panel::fill_rect(ack_x, ack_y, ack_width, ack_height, ACK_RED);
    draw_outline(ack_x, ack_y, ack_width, ack_height, CHROME_TEXT, 3);
    lcd_panel::draw_text(ack_x + 26, ack_y + 18, 2, "A", CHROME_TEXT);
    lcd_panel::draw_text(ack_x + 26, ack_y + 46, 2, "C", CHROME_TEXT);
    lcd_panel::draw_text(ack_x + 26, ack_y + 74, 2, "K", CHROME_TEXT);
    targets.push_back({
        .x = ack_x,
        .y = ack_y,
        .width = ack_width,
        .height = ack_height,
        .target = {
            .kind = vt_scene_renderer::HitKind::SoftKey,
            .object_id = NULL_OBJECT_ID,
            .parent_id = alarm_mask_id,
            .key_code = 0,
            .working_set_name = 0,
        },
    });
}

std::shared_ptr<isobus::VirtualTerminalServerManagedWorkingSet> find_working_set(
    const std::vector<std::shared_ptr<isobus::VirtualTerminalServerManagedWorkingSet>> &working_sets,
    std::uint64_t name)
{
    for (const auto &working_set : working_sets)
    {
        if ((name != 0) && (working_set_name(working_set) == name))
        {
            return working_set;
        }
    }
    return nullptr;
}

// The proper name of a Window Mask or Key Group for the picker (B.19, B.20:
// an Output String, possibly through Object Pointers), as UTF-8.
std::string user_layout_object_name(const std::shared_ptr<isobus::VirtualTerminalServerManagedWorkingSet> &working_set,
                                    const std::shared_ptr<isobus::VTObject> &object)
{
    std::uint16_t name_id = NULL_OBJECT_ID;
    if (object->get_object_type() == isobus::VirtualTerminalObjectType::WindowMask)
    {
        name_id = std::static_pointer_cast<isobus::WindowMask>(object)->get_name_object_id();
    }
    else if (object->get_object_type() == isobus::VirtualTerminalObjectType::KeyGroup)
    {
        name_id = std::static_pointer_cast<isobus::KeyGroup>(object)->get_name_object_id();
    }
    const auto &tree = working_set->get_object_tree();
    const auto name = resolve_object_pointer_chain(tree, find_object(tree, name_id));
    if (!name || (name->get_object_type() != isobus::VirtualTerminalObjectType::OutputString))
    {
        return {};
    }
    const auto output = std::static_pointer_cast<isobus::OutputString>(name);
    std::vector<ScreenRect> unused_targets;
    RenderContext context = {
        .working_set = working_set,
        .object_tree = tree,
        .data_mask_id = NULL_OBJECT_ID,
        .targets = unused_targets,
    };
    const auto font = font_info(context, output->get_height(), output->get_font_attributes(), 0);
    std::u16string text = unicode_text(output->displayed_value(tree), font.encoding);
    while (!text.empty() && (text.back() == u' '))
    {
        text.pop_back();
    }
    // B.19, B.20: at least 20 characters are shown; longer names are cut so
    // the picker row keeps room for the working set.
    constexpr std::size_t MAXIMUM_NAME_LENGTH = 32;
    if (text.size() > MAXIMUM_NAME_LENGTH)
    {
        text.resize(MAXIMUM_NAME_LENGTH);
    }
    return to_utf8(text);
}

// All usable objects of all working sets that fit this cell (4.7.4, 4.7.9).
std::vector<UserLayoutCandidate> user_layout_candidates(
    user_layout::Kind kind,
    int cell,
    const std::vector<std::shared_ptr<isobus::VirtualTerminalServerManagedWorkingSet>> &working_sets)
{
    std::vector<UserLayoutCandidate> candidates;
    for (const auto &working_set : working_sets)
    {
        const auto control_function = working_set ? working_set->get_control_function() : nullptr;
        if (!control_function)
        {
            continue;
        }
        const std::uint64_t name = working_set_name(working_set);
        for (const auto &[object_id, object] : working_set->get_object_tree())
        {
            int width = 0;
            int height = 0;
            if (!user_layout::is_usable(object, kind) || !user_layout::object_size(object, kind, width, height))
            {
                continue;
            }
            user_layout::Entry entry;
            entry.kind = kind;
            entry.name = name;
            entry.object_id = object_id;
            entry.cell = static_cast<std::uint8_t>(cell);
            entry.width = static_cast<std::uint8_t>(std::clamp(width, 0, 255));
            entry.height = static_cast<std::uint8_t>(std::clamp(height, 0, 255));
            if ((entry.width != width) || (entry.height != height) || !user_layout::entry_fits(entry))
            {
                continue;
            }
            std::string label = user_layout_object_name(working_set, object);
            if (label.empty())
            {
                label = std::to_string(object_id);
            }
            char suffix[40];
            if (kind == user_layout::Kind::Window)
            {
                std::snprintf(suffix, sizeof(suffix), "  %dx%d  SA %u", width, height,
                              static_cast<unsigned>(control_function->get_address()));
            }
            else
            {
                std::snprintf(suffix, sizeof(suffix), "  %d  SA %u", width,
                              static_cast<unsigned>(control_function->get_address()));
            }
            candidates.push_back({ entry, label + suffix });
        }
    }
    return candidates;
}

// The picker of the User-Layout edit mode, in the UI area.
void render_user_layout_picker(
    std::vector<ScreenRect> &targets,
    const std::vector<std::shared_ptr<isobus::VirtualTerminalServerManagedWorkingSet>> &working_sets)
{
    lcd_panel::fill(CHROME_DARK);
    user_layout_picker.candidates = user_layout_candidates(user_layout_picker.kind, user_layout_picker.cell, working_sets);
    const auto &candidates = user_layout_picker.candidates;
    const std::size_t page_count = std::max<std::size_t>(1, (candidates.size() + USER_LAYOUT_PICKER_PAGE_SIZE - 1) /
                                                               USER_LAYOUT_PICKER_PAGE_SIZE);
    user_layout_picker.page = std::min(user_layout_picker.page, page_count - 1);
    const bool window = user_layout_picker.kind == user_layout::Kind::Window;
    const std::string title = ui_text::format(window ? Txt::UserLayoutWindowCell : Txt::UserLayoutKeyCell,
                                              static_cast<unsigned>(user_layout_picker.cell + 1));
    lcd_panel::draw_text(28, 28, 3, title.c_str(), CHROME_TEXT);
    if (page_count > 1)
    {
        char page_text[24];
        std::snprintf(page_text, sizeof(page_text), "%u / %u", static_cast<unsigned>(user_layout_picker.page + 1),
                      static_cast<unsigned>(page_count));
        lcd_panel::draw_text(board::UI_WIDTH - 160, 34, 2, page_text, CHROME_BORDER);
    }
    const auto mapping = user_layout::snapshot();
    const auto *current = mapping.at(user_layout_picker.kind, user_layout_picker.cell);
    constexpr int COLUMN_WIDTH = (board::UI_WIDTH - 56 - 8) / 2;
    constexpr int ROW_STEP = 56;
    constexpr int ROWS = static_cast<int>(USER_LAYOUT_PICKER_PAGE_SIZE / 2);
    const std::size_t first = user_layout_picker.page * USER_LAYOUT_PICKER_PAGE_SIZE;
    for (std::size_t index = first; (index < candidates.size()) && (index < first + USER_LAYOUT_PICKER_PAGE_SIZE); ++index)
    {
        const int slot = static_cast<int>(index - first);
        const auto &candidate = candidates[index];
        const bool selected = (current != nullptr) && (current->name == candidate.entry.name) &&
                              (current->object_id == candidate.entry.object_id) && (current->cell == candidate.entry.cell);
        draw_screen_button(targets,
                           28 + (slot / ROWS) * (COLUMN_WIDTH + 8),
                           80 + (slot % ROWS) * ROW_STEP,
                           COLUMN_WIDTH,
                           50,
                           candidate.label.c_str(),
                           vt_scene_renderer::TerminalAction::UserLayoutPickerSelect,
                           selected);
        targets.back().target.working_set_name = candidate.entry.name;
        targets.back().target.object_id = candidate.entry.object_id;
    }
    if (candidates.empty())
    {
        lcd_panel::draw_text(28, 100, 2, tr(Txt::UserLayoutNoCandidates), CHROME_BORDER);
    }
    constexpr int BOTTOM_WIDTH = (board::UI_WIDTH - 56 - 3 * 12) / 4;
    constexpr int BOTTOM_Y = 488;
    draw_screen_button(targets, 28, BOTTOM_Y, BOTTOM_WIDTH, 72, tr(Txt::UserLayoutClearCell),
                       vt_scene_renderer::TerminalAction::UserLayoutPickerClear, false, true);
    if (user_layout_picker.page > 0)
    {
        draw_screen_button(targets, 28 + (BOTTOM_WIDTH + 12), BOTTOM_Y, BOTTOM_WIDTH, 72, tr(Txt::UserLayoutPrevious),
                           vt_scene_renderer::TerminalAction::UserLayoutPickerPrevious);
    }
    if (user_layout_picker.page + 1 < page_count)
    {
        draw_screen_button(targets, 28 + 2 * (BOTTOM_WIDTH + 12), BOTTOM_Y, BOTTOM_WIDTH, 72, tr(Txt::UserLayoutNext),
                           vt_scene_renderer::TerminalAction::UserLayoutPickerNext);
    }
    draw_screen_button(targets, 28 + 3 * (BOTTOM_WIDTH + 12), BOTTOM_Y, BOTTOM_WIDTH, 72, tr(Txt::MenuBack),
                       vt_scene_renderer::TerminalAction::UserLayoutPickerCancel, true);
}

// Logical position of a Key Cell: the soft key places, right column top down,
// then the left column (as in draw_key()).
void key_cell_position(const VTLayout &layout, int cell, int &x, int &y)
{
    x = layout.soft_key_x + (SOFT_KEY_COLUMNS - 1 - cell / SOFT_KEY_ROWS) * layout.soft_key_width;
    y = (cell % SOFT_KEY_ROWS) * layout.soft_key_height;
}

void add_user_layout_cell_target(std::vector<ScreenRect> &targets,
                                 int x,
                                 int y,
                                 int width,
                                 int height,
                                 vt_scene_renderer::TerminalAction action,
                                 int cell)
{
    targets.push_back({
        .x = screen_x(x),
        .y = screen_y(y),
        .width = screen_width(x, width),
        .height = screen_height(y, height),
        .target = {
            .kind = vt_scene_renderer::HitKind::Terminal,
            .terminal_action = action,
            .picker_value = static_cast<std::uint8_t>(cell),
        },
    });
}

// The User-Layout Data Mask and Soft Key Mask, drawn where a working set's
// masks are drawn (ISO 11783-6 4.7.2, 4.7.8).
// The input editor with the objects of the working set that owns the input. That
// is not the one in front (context, may be null) on the User-Layout screen and
// for external objects.
void render_input_editor_of_owner(
    std::vector<ScreenRect> &targets,
    RenderContext *context,
    const std::vector<std::shared_ptr<isobus::VirtualTerminalServerManagedWorkingSet>> &all_working_sets)
{
    std::uint64_t name = 0;
    {
        std::lock_guard<std::mutex> editor_lock(input_editor_mutex);
        name = input_editor.open ? input_editor.working_set_name : 0;
    }
    const auto owner = find_working_set(all_working_sets, name);
    if (!owner || (context && (working_set_name(context->working_set) == name)))
    {
        render_input_editor(targets, context);
        return;
    }
    RenderContext owner_context = {
        .working_set = owner,
        .object_tree = owner->get_object_tree(),
        .data_mask_id = NULL_OBJECT_ID,
        .targets = targets,
        .user_layout = true,
    };
    render_input_editor(targets, &owner_context);
}

void render_user_layout(
    std::vector<ScreenRect> &targets,
    const std::vector<std::shared_ptr<isobus::VirtualTerminalServerManagedWorkingSet>> &working_sets,
    const std::vector<std::shared_ptr<isobus::VirtualTerminalServerManagedWorkingSet>> &all_working_sets)
{
    const auto layout = current_layout();
    lcd_panel::use_full_screen();
    lcd_panel::set_view_transform(layout.screen_x, 0, layout.scale_numerator, layout.scale_denominator);
    const auto mapping = user_layout::snapshot();
    const int mask_size = layout.data_mask_size;
    const auto cell = user_layout::window_cell_size(mask_size, mask_size);

    // Window Masks: background of the mask, then each mapped Window Mask
    // clipped to its cells with a 1 px border inside (4.7.5). Cells of an
    // absent working set or an unavailable object stay blank.
    set_logical_clip(layout.data_mask_x, 0, mask_size, mask_size);
    lcd_panel::fill_rect(layout.data_mask_x, 0, mask_size, mask_size, user_layout::DATA_MASK_BACKGROUND_RGB565);
    for (const auto &entry : mapping.entries())
    {
        if (entry.kind != user_layout::Kind::Window)
        {
            continue;
        }
        const auto working_set = find_working_set(all_working_sets, entry.name);
        const auto window = user_layout::displayable_object(entry, working_set);
        if (!window)
        {
            continue;
        }
        const int x = layout.data_mask_x + user_layout::window_cell_column(entry.cell) * cell.width;
        const int y = user_layout::window_cell_row(entry.cell) * cell.height;
        const int width = entry.width * cell.width;
        const int height = entry.height * cell.height;
        RenderContext context = {
            .working_set = working_set,
            .object_tree = working_set->get_object_tree(),
            .data_mask_id = window->get_id(),
            .targets = targets,
            .user_layout = true,
        };
        set_logical_clip(x, y, width, height);
        if (!std::static_pointer_cast<isobus::WindowMask>(window)->get_option(isobus::WindowMask::Options::Transparent))
        {
            fill_with_colour(context, x, y, width, height, window->get_background_color());
        }
        render_children(context, window, x, y, 0);
        set_logical_clip(layout.data_mask_x, 0, mask_size, mask_size);
        draw_outline(x, y, width, height, CHROME_BORDER, 1);
    }

    // Key Groups: each Key in the next Key Cell; a transparent Key Group gets
    // the VT's Key Cell colour for its Keys (B.20).
    set_logical_clip(layout.soft_key_x, 0, SOFT_KEY_COLUMNS * layout.soft_key_width, mask_size);
    lcd_panel::fill_rect(layout.soft_key_x, 0, SOFT_KEY_COLUMNS * layout.soft_key_width, mask_size,
                         user_layout::KEY_CELL_BACKGROUND_RGB565);
    for (const auto &entry : mapping.entries())
    {
        if (entry.kind != user_layout::Kind::KeyGroup)
        {
            continue;
        }
        const auto working_set = find_working_set(all_working_sets, entry.name);
        const auto group = user_layout::displayable_object(entry, working_set);
        if (!group)
        {
            continue;
        }
        const auto &tree = working_set->get_object_tree();
        RenderContext context = {
            .working_set = working_set,
            .object_tree = tree,
            .data_mask_id = group->get_id(),
            .targets = targets,
            .user_layout = true,
        };
        const bool transparent = std::static_pointer_cast<isobus::KeyGroup>(group)->get_option(
            isobus::KeyGroup::Options::Transparent);
        for (int index = 0; index < entry.width; ++index)
        {
            const auto reference = find_key(context, group->get_child_id(static_cast<std::uint16_t>(index)));
            if (!reference.key)
            {
                continue; // a NULL Object Pointer keeps its Key Cell empty
            }
            draw_in_key_context(context, reference, group->get_id(), [&](RenderContext &key_context, std::uint16_t parent_id) {
                draw_key(key_context,
                         reference.key,
                         entry.cell + index,
                         parent_id,
                         transparent ? user_layout::KEY_CELL_BACKGROUND_RGB565 :
                                       colour_over(key_context, reference.key->get_background_color(), user_layout::KEY_CELL_BACKGROUND_RGB565),
                         user_layout::KEY_CELL_BACKGROUND_RGB565);
            });
        }
    }

    if (user_layout_editing)
    {
        // Edit mode: every cell is outlined and opens the picker.
        set_logical_clip(layout.data_mask_x, 0, mask_size, mask_size);
        for (int index = 0; index < user_layout::WINDOW_CELLS; ++index)
        {
            const int x = layout.data_mask_x + user_layout::window_cell_column(index) * cell.width;
            const int y = user_layout::window_cell_row(index) * cell.height;
            draw_outline(x, y, cell.width, cell.height, CHROME_ACTIVE, 2);
            add_user_layout_cell_target(targets, x, y, cell.width, cell.height,
                                        vt_scene_renderer::TerminalAction::UserLayoutPickWindowCell, index);
        }
        set_logical_clip(layout.soft_key_x, 0, SOFT_KEY_COLUMNS * layout.soft_key_width, mask_size);
        for (int index = 0; index < user_layout::KEY_CELLS; ++index)
        {
            int x = 0;
            int y = 0;
            key_cell_position(layout, index, x, y);
            draw_outline(x + 1, y + 1, layout.soft_key_width - 2, layout.soft_key_height - 2, CHROME_ACTIVE, 2);
            add_user_layout_cell_target(targets, x, y, layout.soft_key_width, layout.soft_key_height,
                                        vt_scene_renderer::TerminalAction::UserLayoutPickKeyCell, index);
        }
        // The working set bar becomes the Done button.
        set_logical_clip(VT_ORIGIN_X, 0, layout.working_set_bar_width, mask_size);
        lcd_panel::fill_rect(VT_ORIGIN_X, 0, layout.working_set_bar_width, mask_size, CHROME_DARK);
        const int inner_width = layout.working_set_bar_width - 2 * CONTROL_PADDING;
        const int inner_height = layout.working_set_slot_height - 2 * CONTROL_PADDING;
        lcd_panel::fill_rect(VT_ORIGIN_X + CONTROL_PADDING, CONTROL_PADDING, inner_width, inner_height, CHROME_ACTIVE);
        draw_outline(VT_ORIGIN_X + CONTROL_PADDING, CONTROL_PADDING, inner_width, inner_height, CHROME_TEXT, 2);
        const char *label = tr(Txt::UserLayoutDone);
        const int label_width = lcd_panel::text_length(label) * bar_character_width(layout, label);
        draw_bar_text(layout,
                      VT_ORIGIN_X + CONTROL_PADDING + std::max(0, (inner_width - label_width) / 2),
                      inner_height / 2,
                      label,
                      CHROME_TEXT);
        add_user_layout_cell_target(targets, VT_ORIGIN_X, 0, layout.working_set_bar_width,
                                    layout.working_set_slot_height,
                                    vt_scene_renderer::TerminalAction::UserLayoutEditDone, 0);
    }
    else
    {
        set_logical_clip(VT_ORIGIN_X, 0, layout.working_set_bar_width, mask_size);
        render_working_set_bar(targets, 0, NULL_OBJECT_ID, working_sets, true);
    }
    draw_screen_chrome(targets, layout);
}

// The objects of the working set at this address, null if it has no pool
const ObjectTree *external_owner_tree(std::uint8_t address)
{
    for (const auto &owner : frame_object_owners)
    {
        if (owner && owner->get_control_function() && (owner->get_control_function()->get_address() == address))
        {
            return &owner->get_object_tree();
        }
    }
    return nullptr;
}

// Takes the changes noted since the last render and, if they can be shown by
// redrawing a few rectangles of the scene drawn last, returns those rectangles.
bool plan_partial_redraw(const std::shared_ptr<isobus::VirtualTerminalServerManagedWorkingSet> &working_set,
                         const ObjectTree &tree,
                         std::uint16_t data_mask_id,
                         std::uint16_t soft_key_mask_id,
                         std::vector<lcd_panel::Rect> &rects)
{
    std::set<std::pair<std::uint8_t, std::uint16_t>> changes;
    std::set<std::pair<std::uint8_t, std::uint16_t>> animation_steps;
    bool full = false;
    bool repeat = false;
    bool flash = false;
    {
        std::lock_guard<std::mutex> lock(change_mutex);
        changes.swap(changed_objects);
        animation_steps.swap(advanced_animations);
        flash = flash_redraw_requested;
        flash_redraw_requested = false;
        full = full_redraw_requested;
        full_redraw_requested = false;
        repeat = repeat_last_update_requested;
        repeat_last_update_requested = false;
    }

    if (full || !last_scene.valid || (last_scene.working_set != working_set.get()) ||
        (last_scene.data_mask != data_mask_id) || (last_scene.soft_key_mask != soft_key_mask_id) ||
        (last_scene.object_count != tree.size()) ||
        (last_scene.frame_generation != lcd_panel::frame_generation()) ||
        !lcd_panel::supports_partial_present() || terminal_settings.show_diagnostics || vt_view::is_touch_failed() ||
        vt_scene_renderer::is_input_editor_open())
    {
        return false;
    }

    const auto control_function = working_set->get_control_function();
    const std::uint8_t address = control_function ? control_function->get_address() : 0xFEU;
    for (const auto &[source, object_id] : changes)
    {
        const ObjectTree *source_tree = &tree;
        std::uint32_t owner = 0;
        if ((source != address) && (source != vt_scene_renderer::DISPLAYED_WORKING_SET))
        {
            // Of other working sets only those that external objects come from matter
            if (external_addresses.count(source) == 0)
            {
                continue;
            }
            source_tree = external_owner_tree(source);
            owner = source + 1U;
        }
        const auto object = (source_tree == nullptr) ? nullptr : find_object(*source_tree, object_id);
        // Macros or object pointers can change more than the object's own area.
        if ((object == nullptr) || (object->get_number_macros() > 0) ||
            (object->get_object_type() == isobus::VirtualTerminalObjectType::ObjectPointer) ||
            (object->get_object_type() == isobus::VirtualTerminalObjectType::ExternalObjectPointer))
        {
            return false;
        }
        const auto found = object_rects.find(rect_key(owner, object_id));
        if (found == object_rects.end())
        {
            return false;
        }
        rects.insert(rects.end(), found->second.begin(), found->second.end());
    }
    // A step of an Animation changes nothing but its own area and runs no macro
    for (const auto &[source, object_id] : animation_steps)
    {
        if ((source != address) && (external_addresses.count(source) == 0))
        {
            continue;
        }
        const ObjectTree *source_tree = (source == address) ? &tree : external_owner_tree(source);
        const auto object = (source_tree == nullptr) ? nullptr : find_object(*source_tree, object_id);
        const auto found = object_rects.find(rect_key((source == address) ? 0U : (source + 1U), object_id));
        if ((object == nullptr) || (found == object_rects.end()))
        {
            return false;
        }
        for (std::uint16_t index = 0; index < object->get_number_children(); ++index)
        {
            // Inputs in a Container need a new hit map
            const auto child = find_object(*source_tree, object->get_child_id(index));
            if (child && ((child->get_object_type() == isobus::VirtualTerminalObjectType::Container) ||
                          (child->get_object_type() == isobus::VirtualTerminalObjectType::ExternalObjectPointer)))
            {
                return false;
            }
        }
        rects.insert(rects.end(), found->second.begin(), found->second.end());
    }
    // The next flash phase: the flashing objects' own areas, macros or not
    if (flash)
    {
        for (const auto &[object_id, object_flash_rects] : flash_rects)
        {
            (void)object_id;
            rects.insert(rects.end(), object_flash_rects.begin(), object_flash_rects.end());
        }
    }
    if (rects.empty())
    {
        // A trailing render after a partial one repeats it; otherwise draw everything.
        if (repeat && changes.empty() && animation_steps.empty() && !last_partial_rects.empty())
        {
            rects = last_partial_rects;
            return true;
        }
        return false;
    }

    // One pixel more on each side for rounding, clamped to the LCD, overlaps merged.
    for (auto &rect : rects)
    {
        const int left = std::max(0, rect.x - 1);
        const int top = std::max(0, rect.y - 1);
        const int right = std::min(board::LCD_WIDTH, rect.x + rect.width + 1);
        const int bottom = std::min(board::LCD_HEIGHT, rect.y + rect.height + 1);
        rect = lcd_panel::Rect{ left, top, std::max(0, right - left), std::max(0, bottom - top) };
    }
    bool merged = true;
    while (merged)
    {
        merged = false;
        for (std::size_t first = 0; (first < rects.size()) && !merged; ++first)
        {
            for (std::size_t second = first + 1; second < rects.size(); ++second)
            {
                const auto &a = rects[first];
                const auto &b = rects[second];
                if ((a.x <= b.x + b.width) && (b.x <= a.x + a.width) && (a.y <= b.y + b.height) && (b.y <= a.y + a.height))
                {
                    const int left = std::min(a.x, b.x);
                    const int top = std::min(a.y, b.y);
                    const int right = std::max(a.x + a.width, b.x + b.width);
                    const int bottom = std::max(a.y + a.height, b.y + b.height);
                    rects[first] = lcd_panel::Rect{ left, top, right - left, bottom - top };
                    rects.erase(rects.begin() + static_cast<std::ptrdiff_t>(second));
                    merged = true;
                    break;
                }
            }
        }
    }
    long area = 0;
    for (const auto &rect : rects)
    {
        area += static_cast<long>(rect.width) * rect.height;
    }
    return (rects.size() <= MAX_PARTIAL_RECTS) &&
           (area * 100 <= static_cast<long>(board::LCD_WIDTH) * board::LCD_HEIGHT * MAX_PARTIAL_AREA_PERCENT);
}

std::uint16_t soft_key_mask_of(const std::shared_ptr<isobus::VTObject> &data_mask)
{
    if (data_mask->get_object_type() == isobus::VirtualTerminalObjectType::DataMask)
    {
        return std::static_pointer_cast<isobus::DataMask>(data_mask)->get_soft_key_mask();
    }
    if (data_mask->get_object_type() == isobus::VirtualTerminalObjectType::AlarmMask)
    {
        return std::static_pointer_cast<isobus::AlarmMask>(data_mask)->get_soft_key_mask();
    }
    return NULL_OBJECT_ID;
}

// After a frame: whether flashing objects are on screen, and whether one of them
// lies outside the Data Mask (only those keep flashing while it is locked).
void publish_flash_state(const lcd_panel::Rect *data_mask_rect)
{
    bool outside = false;
    for (const auto &[object_id, rects] : flash_rects)
    {
        (void)object_id;
        for (const auto &rect : rects)
        {
            if ((data_mask_rect == nullptr) || (rect.x < data_mask_rect->x) || (rect.y < data_mask_rect->y) ||
                (rect.x + rect.width > data_mask_rect->x + data_mask_rect->width) ||
                (rect.y + rect.height > data_mask_rect->y + data_mask_rect->height))
            {
                outside = true;
            }
        }
    }
    flash_outside_data_mask.store(outside);
    flash_scene_active.store(!flash_rects.empty());
    drawn_flash_phase.store(frame_flash_phase ? 1 : 0);
}

// After a frame: lets the CAN thread know which external objects are on screen
void publish_external_objects()
{
    std::lock_guard<std::mutex> lock(change_mutex);
    shown_external_objects = external_objects;
}

void forget_external_objects()
{
    external_addresses.clear();
    external_objects.clear();
}

void clear_flash_state()
{
    forget_external_objects();
    publish_external_objects();
    flash_rects.clear();
    flash_scene_active.store(false);
}
#endif
}

namespace vt_scene_renderer
{
bool render(const std::shared_ptr<isobus::VirtualTerminalServerManagedWorkingSet> &working_set,
            const std::vector<std::shared_ptr<isobus::VirtualTerminalServerManagedWorkingSet>> &working_sets,
            const std::vector<std::shared_ptr<isobus::VirtualTerminalServerManagedWorkingSet>> &auxiliary_working_sets)
{
#if ISOVT_ENABLE_AGISOSTACK
    if (!lcd_panel::is_ready())
    {
        return false;
    }

    std::lock_guard<std::mutex> lock(scene_mutex);
    const FrameInProgress frame_in_progress;
    const PendingClear pending_clear;
    const FrameTiming frame_timing;
    const FrameStop frame_stop(working_set, working_sets, auxiliary_working_sets);
    // Graphics Context drawing first, so this frame shows it
    apply_graphics_context_operations_locked();
    // One flash phase for the whole frame
    frame_flash_phase = vt_flash::flash_phase_at(esp_timer_get_time());
    if (terminal_menu_open.load(std::memory_order_relaxed))
    {
        flash_rects.clear();
        forget_external_objects();
        if (lcd_panel::begin_frame() != ESP_OK)
        {
            ESP_LOGW(TAG, "Could not acquire an RGB frame for terminal menu");
            return false;
        }
        vt_view::set_working_set_visible(true);
        std::vector<ScreenRect> next_targets;
        if constexpr ((board::UI_SCREEN_WIDTH != board::LCD_WIDTH) || (board::UI_SCREEN_HEIGHT != board::LCD_HEIGHT))
        {
            lcd_panel::fill(CHROME_DARK);
        }
        lcd_panel::use_ui_area();
        render_terminal_menu(next_targets, working_set, working_sets, auxiliary_working_sets);
        render_input_editor(next_targets);
        vt_view::draw_alert_overlay();
        vt_view::draw_identification();
        vt_view::draw_persistent_warnings();
        if (frame_should_stop())
        {
            lcd_panel::discard_frame();
            return false;
        }
        if (lcd_panel::present() != ESP_OK)
        {
            ESP_LOGW(TAG, "Could not present terminal menu RGB frame");
            return false;
        }
        publish_flash_state(nullptr);
        publish_external_objects();
        {
            std::lock_guard<std::mutex> targets_lock(hit_targets_mutex);
            hit_targets = std::move(next_targets);
        }
        scene_visible = true;
        return true;
    }

    if (user_layout::is_open())
    {
        flash_rects.clear();
        forget_external_objects();
        if (lcd_panel::begin_frame() != ESP_OK)
        {
            ESP_LOGW(TAG, "Could not acquire an RGB frame for the user layout");
            return false;
        }
        vt_view::set_working_set_visible(true);
        std::vector<ScreenRect> next_targets;
        if (user_layout_picker.open)
        {
            if constexpr ((board::UI_SCREEN_WIDTH != board::LCD_WIDTH) || (board::UI_SCREEN_HEIGHT != board::LCD_HEIGHT))
            {
                lcd_panel::fill(CHROME_DARK);
            }
            lcd_panel::use_ui_area();
            render_user_layout_picker(next_targets, auxiliary_working_sets);
        }
        else
        {
            render_user_layout(next_targets, working_sets, auxiliary_working_sets);
            lcd_panel::use_ui_area();
            // An input of a Window Mask is edited with the usual editor.
            render_input_editor_of_owner(next_targets, nullptr, auxiliary_working_sets);
        }
        vt_view::draw_alert_overlay();
        vt_view::draw_identification();
        vt_view::draw_persistent_warnings();
        if (frame_should_stop())
        {
            lcd_panel::discard_frame();
            return false;
        }
        if (lcd_panel::present() != ESP_OK)
        {
            ESP_LOGW(TAG, "Could not present the user layout RGB frame");
            return false;
        }
        publish_flash_state(nullptr);
        publish_external_objects();
        {
            std::lock_guard<std::mutex> targets_lock(hit_targets_mutex);
            hit_targets = std::move(next_targets);
        }
        // Always full frames here; the next working set frame starts full as well.
        {
            std::lock_guard<std::mutex> change_lock(change_mutex);
            changed_objects.clear();
            advanced_animations.clear();
            repeat_last_update_requested = false;
        }
        last_scene.valid = false;
        last_partial_rects.clear();
        scene_visible = true;
        return true;
    }

    if (working_set == nullptr)
    {
        clear_flash_state();
        return false;
    }
    const ObjectTree &tree = working_set->get_object_tree();
    const auto data_mask = active_data_mask(tree, working_set);
    if (data_mask == nullptr)
    {
        clear_flash_state();
        ESP_LOGW(TAG, "No renderable data mask in working set");
        return false;
    }
    const std::uint16_t scene_soft_key_mask_id = soft_key_mask_of(data_mask);
    std::vector<lcd_panel::Rect> partial_rects;
    // A focus change moves the frame between two objects; draw the whole scene
    static std::uint16_t last_focus = NULL_OBJECT_ID;
    if (working_set->get_object_focus() != last_focus)
    {
        last_focus = working_set->get_object_focus();
        last_scene.valid = false;
    }
    // An open alarm box (vt_view::show_alert()) is drawn on top of full frames only
    const bool alert_open = vt_view::is_alert_open();
    bool partial = plan_partial_redraw(working_set, tree, data_mask->get_id(), scene_soft_key_mask_id, partial_rects) &&
                   !alert_open;
    if (data_mask_frozen.load() && last_scene.valid && (last_scene.working_set == working_set.get()) && !alert_open)
    {
        // The locked Data Mask keeps its pixels; soft keys and the bar still update
        const auto frozen_layout = current_layout();
        partial_rects.clear();
        partial_rects.push_back({ screen_x(frozen_layout.soft_key_x),
                                  0,
                                  screen_width(frozen_layout.soft_key_x, SOFT_KEY_COLUMNS * frozen_layout.soft_key_width),
                                  screen_height(0, frozen_layout.data_mask_size) });
        partial_rects.push_back({ screen_x(VT_ORIGIN_X),
                                  0,
                                  screen_width(VT_ORIGIN_X, frozen_layout.working_set_bar_width),
                                  screen_height(0, frozen_layout.data_mask_size) });
        partial = true;
    }
    if (lcd_panel::begin_frame() != ESP_OK)
    {
        // The changes taken for this frame are not drawn yet: the next frame
        // draws everything, and the render task tries again (a screenshot
        // copy holds the frame). Before, the frame was dropped with its
        // changes, and the LCD kept the old or a blank mask until the next
        // command (AEF 42066: the meters missing after Change Size).
        ESP_LOGW(TAG, "Could not acquire an RGB frame for working set render");
        last_scene.valid = false;
        {
            std::lock_guard<std::mutex> lock(change_mutex);
            full_redraw_requested = true;
        }
        frame_unavailable.store(true);
        return false;
    }
    frame_unavailable.store(false);
    vt_view::set_working_set_visible(true);

    std::vector<ScreenRect> next_targets;
    RenderContext context = {
        .working_set = working_set,
        .object_tree = tree,
        .data_mask_id = data_mask->get_id(),
        .targets = next_targets,
    };

    const auto layout = current_layout();
    const auto draw_scene = [&]() {
    lcd_panel::use_full_screen();
    lcd_panel::set_view_transform(layout.screen_x,
                                  0,
                                  layout.scale_numerator,
                                  layout.scale_denominator);
    set_logical_clip(layout.data_mask_x, 0, layout.data_mask_size, layout.data_mask_size);
    if (!first_child_covers_data_mask(context, data_mask, layout.data_mask_size))
    {
        lcd_panel::fill_rect(layout.data_mask_x, 0, layout.data_mask_size, layout.data_mask_size,
                             colour(context, data_mask->get_background_color()));
    }
    render_children(context, data_mask, layout.data_mask_x, 0, 0);

    std::uint16_t soft_key_mask_id = NULL_OBJECT_ID;
    if (data_mask->get_object_type() == isobus::VirtualTerminalObjectType::DataMask)
    {
        soft_key_mask_id = std::static_pointer_cast<isobus::DataMask>(data_mask)->get_soft_key_mask();
    }
    else if (data_mask->get_object_type() == isobus::VirtualTerminalObjectType::AlarmMask)
    {
        soft_key_mask_id = std::static_pointer_cast<isobus::AlarmMask>(data_mask)->get_soft_key_mask();
    }
    const auto soft_key_mask = find_object(tree, soft_key_mask_id);
    set_logical_clip(layout.soft_key_x,
                     0,
                     SOFT_KEY_COLUMNS * layout.soft_key_width,
                     layout.data_mask_size);
    if ((soft_key_mask != nullptr) && (soft_key_mask->get_object_type() == isobus::VirtualTerminalObjectType::SoftKeyMask))
    {
        render_soft_keys(context, soft_key_mask);
    }
    else
    {
        lcd_panel::fill_rect(layout.soft_key_x,
                             0,
                             SOFT_KEY_COLUMNS * layout.soft_key_width,
                             layout.data_mask_size,
                             CHROME_DARK);
    }

    set_logical_clip(VT_ORIGIN_X,
                     0,
                     layout.working_set_bar_width,
                     layout.data_mask_size);
    render_working_set_bar(next_targets, working_set_name(working_set), data_mask->get_id(), working_sets, false);
    draw_screen_chrome(next_targets, layout);
    if (data_mask->get_object_type() == isobus::VirtualTerminalObjectType::AlarmMask)
    {
        draw_alarm_ack(next_targets, data_mask->get_id());
    }

    lcd_panel::use_ui_area();
    render_input_editor_of_owner(next_targets, &context, auxiliary_working_sets);
    // Identify VT: the VT Number over everything else
    vt_view::draw_identification();
    vt_view::draw_persistent_warnings();
    };

    if (partial)
    {
        // Redraw the whole scene clipped to each changed rectangle, so overlapping
        // objects stay in order. Hit targets don't move, so the old ones stay.
        for (const auto &rect : partial_rects)
        {
            lcd_panel::set_frame_clip(rect);
            next_targets.clear();
            draw_scene();
        }
        lcd_panel::clear_frame_clip();
        if (frame_should_stop())
        {
            lcd_panel::discard_frame();
            last_scene.valid = false;
            return false;
        }
        if (lcd_panel::present_rects(partial_rects.data(), static_cast<int>(partial_rects.size())) != ESP_OK)
        {
            ESP_LOGW(TAG, "Could not present working set rectangles");
            last_scene.valid = false;
            return false;
        }
        last_partial_rects = std::move(partial_rects);
    }
    else
    {
        object_rects.clear();
        flash_rects.clear();
        forget_external_objects();
        recording_object_rects = true;
        draw_scene();
        recording_object_rects = false;
        record_rect(data_mask->get_id(),
                    lcd_panel::Rect{ screen_x(layout.data_mask_x),
                                     screen_y(0),
                                     screen_width(layout.data_mask_x, layout.data_mask_size),
                                     screen_height(0, layout.data_mask_size) });
        record_rect(scene_soft_key_mask_id,
                    lcd_panel::Rect{ screen_x(layout.soft_key_x),
                                     screen_y(0),
                                     screen_width(layout.soft_key_x, SOFT_KEY_COLUMNS * layout.soft_key_width),
                                     screen_height(0, layout.data_mask_size) });
        if (alert_open)
        {
            vt_view::draw_alert_overlay();
        }
        if (frame_should_stop())
        {
            lcd_panel::discard_frame();
            last_scene.valid = false;
            return false;
        }
        if (lcd_panel::present() != ESP_OK)
        {
            ESP_LOGW(TAG, "Could not present working set RGB frame");
            last_scene.valid = false;
            return false;
        }
        {
            std::lock_guard<std::mutex> targets_lock(hit_targets_mutex);
            hit_targets = std::move(next_targets);
        }
        last_partial_rects.clear();
    }
    last_scene = SceneKey{ working_set.get(), data_mask->get_id(), scene_soft_key_mask_id, tree.size(),
                           lcd_panel::frame_generation(), true };
    const lcd_panel::Rect data_mask_rect{ screen_x(layout.data_mask_x),
                                          screen_y(0),
                                          screen_width(layout.data_mask_x, layout.data_mask_size),
                                          screen_height(0, layout.data_mask_size) };
    publish_flash_state(&data_mask_rect);
    publish_external_objects();
    static std::uint32_t full_renders = 0;
    static std::uint32_t partial_renders = 0;
    static std::int64_t last_render_log_us = 0;
    ++(partial ? partial_renders : full_renders);
    const std::int64_t now_us = esp_timer_get_time();
    if ((now_us - last_render_log_us) >= 5000000)
    {
        ESP_LOGD(TAG, "Renders in the last %lld s: %lu full, %lu partial",
                 static_cast<long long>((now_us - last_render_log_us) / 1000000),
                 static_cast<unsigned long>(full_renders),
                 static_cast<unsigned long>(partial_renders));
        full_renders = 0;
        partial_renders = 0;
        last_render_log_us = now_us;
    }
    scene_visible = true;
    return true;
#else
    (void)working_set;
    (void)working_sets;
    return false;
#endif
}

void apply_graphics_context_operations()
{
#if ISOVT_ENABLE_AGISOSTACK
    std::lock_guard<std::mutex> lock(scene_mutex);
    apply_graphics_context_operations_locked();
#endif
}

void set_pressed_object(std::uint16_t object_id, std::uint64_t working_set_name)
{
    const std::uint64_t previous_name = pressed_working_set_name.exchange(working_set_name);
    const std::uint16_t previous = pressed_object_id.exchange(object_id);
    if ((working_set_name != 0) || (previous_name != 0))
    {
        // Not an object of the working set in front
        request_full_redraw();
        return;
    }
    mark_object_changed(DISPLAYED_WORKING_SET, previous);
    mark_object_changed(DISPLAYED_WORKING_SET, object_id);
}

void mark_object_changed(std::uint8_t source_address, std::uint16_t object_id)
{
    if (object_id == NULL_OBJECT_ID)
    {
        return;
    }
    std::lock_guard<std::mutex> lock(change_mutex);
    changed_objects.emplace(source_address, object_id);
}

void mark_animation_advanced(std::uint8_t source_address, std::uint16_t object_id)
{
    std::lock_guard<std::mutex> lock(change_mutex);
    advanced_animations.emplace(source_address, object_id);
}

std::vector<std::uint16_t> external_objects_shown_of(std::uint64_t name)
{
    std::vector<std::uint16_t> object_ids;
    std::lock_guard<std::mutex> lock(change_mutex);
    for (const auto &[owner, object_id] : shown_external_objects)
    {
        if (owner == name)
        {
            object_ids.push_back(object_id);
        }
    }
    return object_ids;
}

bool take_flash_redraw_due()
{
#if ISOVT_ENABLE_AGISOSTACK
    // While the Data Mask is locked its flashing objects stand still (F.46)
    if (!flash_scene_active.load() || (data_mask_frozen.load() && !flash_outside_data_mask.load()))
    {
        return false;
    }
    const std::int64_t now_us = esp_timer_get_time();
    const int phase = vt_flash::flash_phase_at(now_us) ? 1 : 0;
    const std::int64_t half_period = now_us / vt_flash::HALF_PERIOD_US;
    // Once per half period, unless a frame already shows this phase
    if ((phase == drawn_flash_phase.load()) || (requested_flash_half_period.exchange(half_period) == half_period))
    {
        return false;
    }
    std::lock_guard<std::mutex> lock(change_mutex);
    flash_redraw_requested = true;
    return true;
#else
    return false;
#endif
}

void set_data_mask_frozen(bool frozen)
{
    if (!data_mask_frozen.exchange(frozen) || frozen)
    {
        return;
    }
    request_full_redraw();
}

bool take_frame_unavailable()
{
    return frame_unavailable.exchange(false);
}

bool display_settled()
{
    if (frames_in_progress.load() != 0)
    {
        return false;
    }
    std::lock_guard<std::mutex> lock(change_mutex);
    return !full_redraw_requested && changed_objects.empty() && advanced_animations.empty();
}

void request_full_redraw()
{
    std::lock_guard<std::mutex> lock(change_mutex);
    full_redraw_requested = true;
}

void set_working_set_suspension(std::uint64_t name, const ui_text::Text &reason)
{
    {
        std::lock_guard<std::mutex> lock(suspension_mutex);
        if (reason)
        {
            suspended_working_sets[name] = reason;
        }
        else
        {
            suspended_working_sets.erase(name);
        }
    }
    request_full_redraw();
}

ui_text::Text working_set_suspension(std::uint64_t name)
{
    return suspension_of(name);
}

void request_repeat_last_update()
{
    std::lock_guard<std::mutex> lock(change_mutex);
    repeat_last_update_requested = true;
}

bool data_mask_position(std::uint16_t lcd_x, std::uint16_t lcd_y, std::uint16_t &mask_x, std::uint16_t &mask_y)
{
#if ISOVT_ENABLE_AGISOSTACK
    if (!scene_visible || terminal_menu_open.load(std::memory_order_relaxed) || is_input_editor_open())
    {
        return false;
    }
    const auto layout = current_layout();
    if (lcd_x < layout.screen_x)
    {
        return false;
    }
    const int logical_x = (static_cast<int>(lcd_x) - layout.screen_x) * layout.scale_denominator / layout.scale_numerator;
    const int logical_y = static_cast<int>(lcd_y) * layout.scale_denominator / layout.scale_numerator;
    if ((logical_x < layout.data_mask_x) || (logical_x >= layout.data_mask_x + layout.data_mask_size) ||
        (logical_y < 0) || (logical_y >= layout.data_mask_size))
    {
        return false;
    }
    mask_x = static_cast<std::uint16_t>(logical_x - layout.data_mask_x);
    mask_y = static_cast<std::uint16_t>(logical_y);
    return true;
#else
    (void)lcd_x;
    (void)lcd_y;
    (void)mask_x;
    (void)mask_y;
    return false;
#endif
}

bool soft_key_position(int slot, std::uint16_t &x, std::uint16_t &y)
{
    if ((slot < 0) || (slot >= SOFT_KEY_SLOTS))
    {
        return false;
    }
    const auto layout = current_layout();
    const int column = SOFT_KEY_COLUMNS - 1 - slot / SOFT_KEY_ROWS;
    const int row = slot % SOFT_KEY_ROWS;
    x = static_cast<std::uint16_t>(screen_x(layout.soft_key_x + column * layout.soft_key_width + layout.soft_key_width / 2));
    y = static_cast<std::uint16_t>(screen_y(row * layout.soft_key_height + layout.soft_key_height / 2));
    return true;
}

bool soft_key_background(int slot, std::uint16_t &background)
{
    std::uint16_t x = 0;
    std::uint16_t y = 0;
    if (vt_view::is_alert_open() || !soft_key_position(slot, x, y))
    {
        return false;
    }
    const auto target = hit_test(x, y);
    background = target.background;
    return target.kind == HitKind::SoftKey;
}

HitTarget hit_test(std::uint16_t x, std::uint16_t y)
{
    std::lock_guard<std::mutex> lock(hit_targets_mutex);
    for (auto target = hit_targets.rbegin(); target != hit_targets.rend(); ++target)
    {
        if ((x >= target->x) && (x < target->x + target->width) &&
            (y >= target->y) && (y < target->y + target->height))
        {
            return target->target;
        }
    }
    return {};
}

bool is_target_at(const HitTarget &target, std::uint16_t x, std::uint16_t y, int tolerance)
{
    std::lock_guard<std::mutex> lock(hit_targets_mutex);
    return std::any_of(hit_targets.begin(), hit_targets.end(), [&](const ScreenRect &rect) {
        return (rect.target.kind == target.kind) && (rect.target.object_id == target.object_id) &&
               (rect.target.parent_id == target.parent_id) && (rect.target.working_set_name == target.working_set_name) &&
               (x >= rect.x - tolerance) && (x < rect.x + rect.width + tolerance) &&
               (y >= rect.y - tolerance) && (y < rect.y + rect.height + tolerance);
    });
}

bool is_menu_open()
{
    return terminal_menu_open.load(std::memory_order_relaxed);
}

bool is_aux_page_open()
{
    return is_menu_open() && (terminal_page.load() == TerminalAction::ShowAuxN);
}

bool is_keypad_page_open()
{
    return is_menu_open() && (terminal_page.load() == TerminalAction::ShowKeypad);
}

void apply_terminal_action(TerminalAction action, std::uint8_t value)
{
    std::lock_guard<std::mutex> lock(scene_mutex);
    switch (action)
    {
        case TerminalAction::ToggleMenu:
            terminal_menu_open.store(!terminal_menu_open.load(std::memory_order_relaxed),
                                     std::memory_order_relaxed);
            terminal_notice = nullptr;
            active_picker = Picker::None;
            break;
        case TerminalAction::ToggleMaskScale:
            terminal_settings.unscaled_mask = !terminal_settings.unscaled_mask;
#if ISOVT_ENABLE_AGISOSTACK
            // Everything moves, also a Data Mask held by Lock/Unlock Mask
            last_scene.valid = false;
#endif
            break;
        case TerminalAction::ToggleDiagnostics:
            terminal_settings.show_diagnostics = !terminal_settings.show_diagnostics;
            diagnostics_sample_us = 0;
            diagnostics_cpu[0] = diagnostics_cpu[1] = -1;
            break;
        case TerminalAction::ShowUserLayoutPage:
        case TerminalAction::ShowMachines:
        case TerminalAction::ShowTerminal:
        case TerminalAction::ShowIsobus:
        case TerminalAction::ShowAuxN:
        case TerminalAction::ShowGnss:
        case TerminalAction::ShowAudio:
        case TerminalAction::ShowInformation:
        case TerminalAction::ShowKeypad:
        case TerminalAction::ShowUnits:
        case TerminalAction::ShowScreenshotSettings:
            terminal_page = action;
            terminal_notice = nullptr;
            active_picker = Picker::None;
            break;
        case TerminalAction::AuxFunctionPreviousPage:
            if (aux_function_page > 0U)
            {
                --aux_function_page;
            }
            break;
        case TerminalAction::AuxFunctionNextPage:
            ++aux_function_page;
            break;
        case TerminalAction::SoftKeyPagePrevious:
            if (soft_key_page.load() > 0U)
            {
                soft_key_page.fetch_sub(1);
            }
            break;
        case TerminalAction::SoftKeyPageNext:
            soft_key_page.fetch_add(1);
            break;
        case TerminalAction::AuxInputPreviousPage:
            if (aux_input_page > 0U)
            {
                --aux_input_page;
            }
            break;
        case TerminalAction::AuxInputNextPage:
            ++aux_input_page;
            break;
        case TerminalAction::OpenLanguagePicker:
            active_picker = Picker::Language;
            terminal_notice = nullptr;
            break;
        case TerminalAction::OpenDatePicker:
            active_picker = Picker::DateFormat;
            terminal_notice = nullptr;
            break;
        case TerminalAction::OpenUnitPicker:
            if (value < static_cast<std::uint8_t>(UnitQuantity::Count))
            {
                active_picker = Picker::Unit;
                picker_quantity = static_cast<UnitQuantity>(value);
                terminal_notice = nullptr;
            }
            break;
        case TerminalAction::PickerCancel:
            active_picker = Picker::None;
            break;
        case TerminalAction::PickerSelect:
            switch (active_picker)
            {
                case Picker::Language:
                    if (value < static_cast<std::uint8_t>(TerminalLanguage::Count))
                    {
                        terminal_settings.language = static_cast<TerminalLanguage>(value);
                        apply_ui_language(terminal_settings.language);
                    }
                    break;
                case Picker::DateFormat:
                    if (value < static_cast<std::uint8_t>(TerminalDateFormat::Count))
                    {
                        terminal_settings.date_format = static_cast<TerminalDateFormat>(value);
                    }
                    break;
                case Picker::Unit:
                    if (value < unit_system_count(picker_quantity))
                    {
                        terminal_settings.units[static_cast<std::size_t>(picker_quantity)] = value;
                    }
                    break;
                default:
                    break;
            }
            active_picker = Picker::None;
            break;
        case TerminalAction::CycleLanguage:
            terminal_settings.language = static_cast<TerminalLanguage>(
                (static_cast<std::uint8_t>(terminal_settings.language) + 1U) %
                static_cast<std::uint8_t>(TerminalLanguage::Count));
            apply_ui_language(terminal_settings.language);
            break;
        case TerminalAction::CycleDateFormat:
            // All six date formats of the Language Command (ISO 11783-7)
            terminal_settings.date_format = static_cast<TerminalDateFormat>(
                (static_cast<std::uint8_t>(terminal_settings.date_format) + 1U) %
                static_cast<std::uint8_t>(TerminalDateFormat::Count));
            break;
        case TerminalAction::ToggleTimeFormat:
            terminal_settings.twenty_four_hour = !terminal_settings.twenty_four_hour;
            break;
        case TerminalAction::ToggleDecimalSymbol:
            terminal_settings.decimal_comma = !terminal_settings.decimal_comma;
            break;
        case TerminalAction::ToggleUnits:
        case TerminalAction::UnitsPresetMetric:
        case TerminalAction::UnitsPresetImperial:
        case TerminalAction::UnitsPresetUs:
        {
            std::uint8_t preset = UNIT_METRIC;
            if (action == TerminalAction::UnitsPresetImperial)
            {
                preset = UNIT_IMPERIAL;
            }
            else if (action == TerminalAction::UnitsPresetUs)
            {
                preset = UNIT_US;
            }
            else if (action == TerminalAction::ToggleUnits)
            {
                preset = (terminal_settings.units[0] == UNIT_METRIC) ? UNIT_IMPERIAL : UNIT_METRIC;
            }
            for (std::uint8_t index = 0; index < static_cast<std::uint8_t>(UnitQuantity::Count); ++index)
            {
                terminal_settings.units[index] = std::min<std::uint8_t>(
                    preset, unit_system_count(static_cast<UnitQuantity>(index)) - 1U);
            }
            break;
        }
        case TerminalAction::CycleUnitDistance:
        case TerminalAction::CycleUnitArea:
        case TerminalAction::CycleUnitVolume:
        case TerminalAction::CycleUnitMass:
        case TerminalAction::CycleUnitTemperature:
        case TerminalAction::CycleUnitPressure:
        case TerminalAction::CycleUnitForce:
        case TerminalAction::CycleUnitGeneric:
        {
            const auto index = static_cast<std::uint8_t>(static_cast<std::uint8_t>(action) -
                                                         static_cast<std::uint8_t>(TerminalAction::CycleUnitDistance));
            auto &value = terminal_settings.units[index];
            value = static_cast<std::uint8_t>((value + 1U) % unit_system_count(static_cast<UnitQuantity>(index)));
            break;
        }
        case TerminalAction::CycleTerminalNumber:
            terminal_settings.terminal_number = static_cast<std::uint8_t>((terminal_settings.terminal_number % 32U) + 1U);
            break;
        case TerminalAction::CycleDataMaskSize:
            terminal_settings.data_mask_size = mask_layout::next_data_mask_size(terminal_settings.data_mask_size, board::LCD_HEIGHT);
            break;
        case TerminalAction::CycleSoftKeySize:
            terminal_settings.soft_key_size = static_cast<mask_layout::SoftKeySize>(
                (static_cast<unsigned>(terminal_settings.soft_key_size) + 1U) %
                static_cast<unsigned>(mask_layout::SoftKeySize::Count));
            break;
        case TerminalAction::DecreaseControlVolume:
            terminal_settings.control_volume = terminal_settings.control_volume >= 5U ?
                                                   terminal_settings.control_volume - 5U : 0U;
            break;
        case TerminalAction::IncreaseControlVolume:
            terminal_settings.control_volume = std::min<std::uint8_t>(100U, terminal_settings.control_volume + 5U);
            break;
        case TerminalAction::DecreaseAlarmVolume:
            terminal_settings.alarm_volume = terminal_settings.alarm_volume >= 5U ?
                                                 terminal_settings.alarm_volume - 5U : 0U;
            break;
        case TerminalAction::IncreaseAlarmVolume:
            terminal_settings.alarm_volume = std::min<std::uint8_t>(100U, terminal_settings.alarm_volume + 5U);
            break;
        case TerminalAction::DecreaseKeyLight:
        case TerminalAction::IncreaseKeyLight:
        case TerminalAction::DecreaseStripLight:
        case TerminalAction::IncreaseStripLight:
        {
            const bool keys = (action == TerminalAction::DecreaseKeyLight) || (action == TerminalAction::IncreaseKeyLight);
            const bool up = (action == TerminalAction::IncreaseKeyLight) || (action == TerminalAction::IncreaseStripLight);
            auto &light = keys ? terminal_settings.key_light : terminal_settings.strip_light;
            light = static_cast<std::uint8_t>(std::clamp(static_cast<int>(light) + (up ? 10 : -10), 0, 100));
            break;
        }
        case TerminalAction::ToggleAudioMute:
            terminal_settings.audio_muted = !terminal_settings.audio_muted;
            break;
        case TerminalAction::OpenVtVersionPicker:
            active_picker = Picker::VtVersion;
            terminal_notice = nullptr;
            break;
        case TerminalAction::SelectVtVersion:
            if ((value >= FIRST_VT_VERSION) && (value <= LAST_VT_VERSION))
            {
                terminal_settings.vt_version = value;
            }
            active_picker = Picker::None;
            break;
        case TerminalAction::OpenUserLayout:
        case TerminalAction::EditUserLayout:
            user_layout::set_open(true);
            user_layout_editing = (action == TerminalAction::EditUserLayout);
            close_user_layout_picker();
            terminal_menu_open.store(false, std::memory_order_relaxed);
            terminal_notice = nullptr;
            active_picker = Picker::None;
            break;
        case TerminalAction::UserLayoutEditDone:
            user_layout_editing = false;
            close_user_layout_picker();
            break;
        case TerminalAction::UserLayoutPickWindowCell:
        case TerminalAction::UserLayoutPickKeyCell:
        {
            const bool window = (action == TerminalAction::UserLayoutPickWindowCell);
            if (user_layout_editing && (value < (window ? user_layout::WINDOW_CELLS : user_layout::KEY_CELLS)))
            {
                close_user_layout_picker();
                user_layout_picker.open = true;
                user_layout_picker.kind = window ? user_layout::Kind::Window : user_layout::Kind::KeyGroup;
                user_layout_picker.cell = value;
                user_layout_picker_open.store(true, std::memory_order_relaxed);
            }
            break;
        }
        case TerminalAction::UserLayoutPickerClear:
            if (user_layout_picker.open)
            {
                user_layout::clear_cell(user_layout_picker.kind, user_layout_picker.cell);
            }
            close_user_layout_picker();
            break;
        case TerminalAction::UserLayoutPickerCancel:
            close_user_layout_picker();
            break;
        case TerminalAction::UserLayoutPickerPrevious:
            if (user_layout_picker.page > 0U)
            {
                --user_layout_picker.page;
            }
            break;
        case TerminalAction::UserLayoutPickerNext:
            ++user_layout_picker.page;
            break;
        default:
            break;
    }
    publish_terminal_settings();
}

void close_menu()
{
    std::lock_guard<std::mutex> lock(scene_mutex);
    terminal_menu_open.store(false, std::memory_order_relaxed);
    terminal_notice = nullptr;
}

bool is_user_layout_picker_open()
{
    return user_layout_picker_open.load(std::memory_order_relaxed);
}

bool apply_user_layout_selection(std::uint64_t working_set_name, std::uint16_t object_id)
{
    std::lock_guard<std::mutex> lock(scene_mutex);
    if (!user_layout_picker.open)
    {
        return false;
    }
    bool placed = false;
    for (const auto &candidate : user_layout_picker.candidates)
    {
        if ((candidate.entry.name == working_set_name) && (candidate.entry.object_id == object_id))
        {
            placed = user_layout::place(candidate.entry);
            break;
        }
    }
    close_user_layout_picker();
    return placed;
}

void set_terminal_settings(const TerminalSettings &settings)
{
    std::lock_guard<std::mutex> lock(scene_mutex);
    terminal_settings = settings;
    apply_ui_language(settings.language);
    publish_terminal_settings();
}

std::uint8_t running_vt_version()
{
    static const std::uint8_t version = get_terminal_settings().vt_version;
    return version;
}

TerminalSettings get_terminal_settings()
{
    std::lock_guard<std::mutex> lock(published_settings_mutex);
    return published_settings;
}

void set_metric_units(bool metric)
{
    std::lock_guard<std::mutex> lock(scene_mutex);
    for (auto &value : terminal_settings.units)
    {
        value = metric ? UNIT_METRIC : UNIT_IMPERIAL;
    }
    publish_terminal_settings();
}

bool get_metric_units()
{
    std::lock_guard<std::mutex> lock(published_settings_mutex);
    return published_settings.units[static_cast<std::size_t>(UnitQuantity::Distance)] == UNIT_METRIC;
}

void set_notice(ui_text::Id text)
{
    std::lock_guard<std::mutex> lock(scene_mutex);
    terminal_notice = ui_text::text(text);
}

void open_input_editor(InputEditorKind kind,
                       std::uint16_t object_id,
                       const std::string &initial_value,
                       std::size_t maximum_length,
                       const std::vector<EditorListItem> &list_items,
                       std::uint16_t selected_index,
                       EditorTextEncoding text_encoding,
                       std::uint64_t working_set_name,
                       const input_validation::Rules &validation)
{
    std::lock_guard<std::mutex> lock(input_editor_mutex);
    input_editor.open = true;
    input_editor.kind = kind;
    input_editor.object_id = object_id;
    input_editor.text = {};
    input_editor.text.encoding = (text_encoding == EditorTextEncoding::UTF8) ? text_edit::Encoding::Utf8 :
                                                                               text_edit::Encoding::SingleByte;
    input_editor.text.text = initial_value;
    while (!input_editor.text.text.empty() && (input_editor.text.text.back() == ' '))
    {
        input_editor.text.text.pop_back();
    }
    text_edit::move_end(input_editor.text);
    text_edit::keep_cursor_visible(input_editor.text, EDITOR_COLUMNS);
    input_editor.maximum_length = std::max<std::size_t>(1, maximum_length);
    input_editor.list_items = list_items;
    input_editor.selected_index = list_items.empty() ? 0 :
                                  std::min<std::uint16_t>(selected_index,
                                                          static_cast<std::uint16_t>(list_items.size() - 1));
    input_editor.text_encoding = text_encoding;
    input_editor.working_set_name = working_set_name;
    input_editor.keyboard = {};
    input_editor.validation = validation;
    input_editor.local = false;
    input_editor.title.clear();
}

void open_local_list_editor(std::uint16_t field, const std::string &title, const std::vector<std::string> &items)
{
    std::vector<EditorListItem> list_items;
    for (const auto &item : items)
    {
        EditorListItem list_item;
        list_item.label = item;
        list_item.encoding = EditorTextEncoding::UTF8;
        list_items.push_back(list_item);
    }
    open_input_editor(InputEditorKind::List, field, {}, 32, list_items, 0, EditorTextEncoding::UTF8);
    std::lock_guard<std::mutex> lock(input_editor_mutex);
    input_editor.local = true;
    input_editor.title = title;
}

void open_local_text_editor(std::uint16_t field, const std::string &title, const std::string &initial_value, std::size_t maximum_length)
{
    open_input_editor(InputEditorKind::Text, field, initial_value, maximum_length, {}, 0, EditorTextEncoding::UTF8);
    std::lock_guard<std::mutex> lock(input_editor_mutex);
    input_editor.local = true;
    input_editor.title = title;
}

InputEditorResult apply_editor_action(EditorAction action, std::uint16_t character, std::uint16_t index)
{
    std::lock_guard<std::mutex> lock(input_editor_mutex);
    InputEditorResult result;
    if (!input_editor.open)
    {
        return result;
    }

    result.handled = true;
    result.kind = input_editor.kind;
    result.object_id = input_editor.object_id;
    result.text_encoding = input_editor.text_encoding;
    result.local = input_editor.local;
    switch (action)
    {
        case EditorAction::Character:
            if (input_editor.kind == InputEditorKind::Number)
            {
                if (character < 0x80U)
                {
                    text_edit::insert_number_character(input_editor.text, static_cast<char>(character), input_editor.maximum_length);
                }
            }
            else if (character != 0)
            {
                // Shift applies to letters; the field's encoding decides the bytes
                // (keys it cannot hold or its Input Attributes do not allow are
                // greyed out and have no touch target; checked here again).
                text_keyboard::State keyboard = input_editor.keyboard;
                const std::uint16_t typed = text_keyboard::type_character(keyboard, character);
                const std::string bytes = editor_accepts(input_editor, typed) ? encode_for_field(typed, input_editor.text_encoding) : std::string();
                if (!bytes.empty() && text_edit::insert(input_editor.text, bytes, input_editor.maximum_length))
                {
                    input_editor.keyboard = keyboard;
                }
            }
            break;
        case EditorAction::Shift:
            text_keyboard::press_shift(input_editor.keyboard);
            break;
        case EditorAction::KeyboardPage:
            text_keyboard::switch_page(input_editor.keyboard,
                                       static_cast<std::uint8_t>(std::min<std::uint16_t>(index, 0xFF)),
                                       keyboard_charset(input_editor.text_encoding));
            break;
        case EditorAction::Backspace:
            text_edit::backspace(input_editor.text);
            break;
        case EditorAction::Clear:
            text_edit::clear(input_editor.text);
            break;
        case EditorAction::CursorLeft:
            text_edit::move_left(input_editor.text);
            break;
        case EditorAction::CursorRight:
            text_edit::move_right(input_editor.text);
            break;
        case EditorAction::CursorHome:
            text_edit::move_home(input_editor.text);
            break;
        case EditorAction::CursorEnd:
            text_edit::move_end(input_editor.text);
            break;
        case EditorAction::SetCursor:
            text_edit::set_cursor(input_editor.text, index);
            break;
        case EditorAction::Previous:
            if (input_editor.selected_index > 0)
            {
                --input_editor.selected_index;
            }
            break;
        case EditorAction::Next:
            if ((input_editor.selected_index + 1U) < input_editor.list_items.size())
            {
                ++input_editor.selected_index;
            }
            break;
        case EditorAction::Select:
            if (index < input_editor.list_items.size())
            {
                input_editor.selected_index = index;
            }
            break;
        case EditorAction::Cancel:
            result.cancelled = true;
            input_editor.open = false;
            break;
        case EditorAction::Confirm:
            result.committed = true;
            result.value = input_editor.text.text;
            result.selected_index = input_editor.selected_index;
            input_editor.open = false;
            break;
        case EditorAction::None:
            break;
    }
    text_edit::keep_cursor_visible(input_editor.text, EDITOR_COLUMNS);
    result.value = input_editor.text.text;
    result.selected_index = input_editor.selected_index;
    return result;
}

void update_input_editor_list(std::uint64_t working_set_name,
                              std::uint16_t object_id,
                              const std::vector<EditorListItem> &list_items)
{
    std::lock_guard<std::mutex> lock(input_editor_mutex);
    if (!input_editor.open || (input_editor.kind != InputEditorKind::List) ||
        (input_editor.object_id != object_id) || (input_editor.working_set_name != working_set_name))
    {
        return;
    }
    input_editor.list_items = list_items;
    input_editor.selected_index = list_items.empty() ? 0 :
                                  std::min<std::uint16_t>(input_editor.selected_index,
                                                          static_cast<std::uint16_t>(list_items.size() - 1));
}

bool is_input_editor_open()
{
    std::lock_guard<std::mutex> lock(input_editor_mutex);
    return input_editor.open;
}

void close_input_editor()
{
    std::lock_guard<std::mutex> lock(input_editor_mutex);
    input_editor = {};
}

void abort_frame()
{
    frame_abort_requested.store(true, std::memory_order_relaxed);
}

void clear()
{
    std::unique_lock<std::mutex> lock(scene_mutex, std::try_to_lock);
    if (lock.owns_lock())
    {
        clear_pending.store(false);
        clear_locked();
        return;
    }
    // A frame is being drawn: no touch on the old targets meanwhile, and the
    // frame clears the scene when it is done
    {
        std::lock_guard<std::mutex> targets_lock(hit_targets_mutex);
        hit_targets.clear();
    }
    clear_pending.store(true);
    // The frame may have finished between the try_lock and the store
    if (lock.try_lock() && clear_pending.exchange(false))
    {
        clear_locked();
    }
}
}

namespace
{
void request_full_redraw_after_stop()
{
    vt_scene_renderer::request_full_redraw();
}
}
