#pragma once

#include "input_validation_model.hpp"
#include "mask_layout.hpp"
#include "ui_text.hpp"

#include "sdkconfig.h"

#include <array>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace isobus
{
class VirtualTerminalServerManagedWorkingSet;
}

namespace vt_scene_renderer
{
enum class HitKind : std::uint8_t
{
    None,
    Button,
    SoftKey,
    Input,
    InputBoolean,
    InputList,
    Editor,
    WorkingSet,
    Terminal,
    AuxFunction,
    AuxInput,
};

enum class InputEditorKind : std::uint8_t
{
    None,
    Number,
    Text,
    List,
};

enum class EditorAction : std::uint8_t
{
    None,
    Character,
    Backspace,
    Clear,
    Previous,
    Next,
    Select,
    Cancel,
    Confirm,
    CursorLeft,
    CursorRight,
    CursorHome,
    CursorEnd,
    SetCursor, ///< Tap in the edit field: editor_index is the character boundary
    Shift,        ///< Text keyboard: one-shot uppercase, tapped again Caps Lock, then off
    KeyboardPage, ///< Text keyboard: editor_index is the page (text_keyboard::PAGE_*)
};

enum class TerminalAction : std::uint8_t
{
    None,
    ToggleMenu,
    ShowMachines,
    ShowTerminal,
    ShowIsobus,
    ShowAuxN,
    ShowGnss,
    ShowAudio,
    ShowInformation,
    CycleLanguage,
    CycleDateFormat,
    ToggleTimeFormat,
    ToggleDecimalSymbol,
    ToggleUnits,
    CycleTerminalNumber,
    CycleDataMaskSize,
    CycleSoftKeySize,
    ToggleMaskScale,
    DecreaseControlVolume,
    IncreaseControlVolume,
    DecreaseAlarmVolume,
    IncreaseAlarmVolume,
    ToggleAudioMute,
    TestControlAudio,
    TestAlarmAudio,
    TakeScreenshot,
    ShowScreenshotSettings,
    SelectCaptureUsb,
    SelectCaptureNetwork,
    EditCaptureWifiSsid,
    EditCaptureWifiPassword,
    EditCaptureShareUrl,
    EditCaptureShareUser,
    EditCaptureSharePassword,
    RefreshNetwork,
    ResetIsobusAddress,
    EraseActivePool,
    EraseAllPools,
    ClearAuxAssignments,
    UnassignSelectedAux,
    ToggleAuxLearn,
    AuxFunctionPreviousPage,
    AuxFunctionNextPage,
    AuxInputPreviousPage,
    AuxInputNextPage,
    OpenVtVersionPicker,
    SelectVtVersion,
    ToggleDiagnostics,
    ShowUnits,
    UnitsPresetMetric,
    UnitsPresetImperial,
    UnitsPresetUs,
    CycleUnitDistance,
    CycleUnitArea,
    CycleUnitVolume,
    CycleUnitMass,
    CycleUnitTemperature,
    CycleUnitPressure,
    CycleUnitForce,
    CycleUnitGeneric,
    OpenLanguagePicker,
    OpenDatePicker,
    OpenUnitPicker,
    PickerSelect,
    PickerCancel,
    SoftKeyPagePrevious,
    SoftKeyPageNext,
    // User-Layout screen (ISO 11783-6 4.7)
    ShowUserLayoutPage,
    OpenUserLayout,
    EditUserLayout,
    UserLayoutEditDone,
    UserLayoutPickWindowCell, ///< picker_value = Window Cell
    UserLayoutPickKeyCell,    ///< picker_value = Key Cell
    UserLayoutPickerSelect,   ///< working_set_name and object_id name the chosen object
    UserLayoutPickerClear,
    UserLayoutPickerCancel,
    UserLayoutPickerPrevious,
    UserLayoutPickerNext,
    // Keypad page
    ShowKeypad,
    DecreaseKeyLight,
    IncreaseKeyLight,
    DecreaseStripLight,
    IncreaseStripLight,
    SetLightTest, ///< picker_value = keypad::LightTest
};

enum class TerminalLanguage : std::uint8_t
{
    Polish,
    English,
    German,
    French,
    Hungarian,
    Dutch,
    Russian,
    Lithuanian,
    Count,
};
static_assert(CONFIG_ISOVT_DEFAULT_LANGUAGE_INDEX < static_cast<int>(TerminalLanguage::Count),
              "Kconfig ISOVT_DEFAULT_LANGUAGE must map to a TerminalLanguage");


// Stored in NVS; keep the values of existing entries.
enum class TerminalDateFormat : std::uint8_t
{
    DayMonthYear,
    MonthDayYear,
    YearMonthDay,
    DayYearMonth,
    MonthYearDay,
    YearDayMonth,
    Count,
};

// Unit systems of the Language Command (ISO 11783-7), one per quantity.
// Values: 0 metric, 1 imperial (imperial/US for distance, area, temperature,
// pressure and force), 2 US (volume, mass and generic only).
enum class UnitQuantity : std::uint8_t
{
    Distance,
    Area,
    Volume,
    Mass,
    Temperature,
    Pressure,
    Force,
    Generic,
    Count,
};
constexpr std::uint8_t UNIT_METRIC = 0;
constexpr std::uint8_t UNIT_IMPERIAL = 1;
constexpr std::uint8_t UNIT_US = 2;
// Number of unit systems the Language Command allows for a quantity.
constexpr std::uint8_t unit_system_count(UnitQuantity quantity)
{
    return ((quantity == UnitQuantity::Volume) || (quantity == UnitQuantity::Mass) || (quantity == UnitQuantity::Generic)) ? 3U : 2U;
}

constexpr std::uint8_t FIRST_VT_VERSION = 2;
constexpr std::uint8_t LAST_VT_VERSION = 7;
constexpr std::uint8_t DEFAULT_VT_VERSION = 4;

// Settings of releases before the single VT version: "aux_o" meant VT version 2
// and won over "vt6", which meant 6 instead of 4.
constexpr std::uint8_t vt_version_from_old_settings(bool aux_o, bool vt6)
{
    return aux_o ? 2 : (vt6 ? 6 : 4);
}

struct TerminalSettings
{
    TerminalLanguage language = static_cast<TerminalLanguage>(CONFIG_ISOVT_DEFAULT_LANGUAGE_INDEX);
    TerminalDateFormat date_format = TerminalDateFormat::DayMonthYear;
    bool twenty_four_hour = true;
    bool decimal_comma = true;
    std::array<std::uint8_t, static_cast<std::size_t>(UnitQuantity::Count)> units{};
    std::uint8_t terminal_number = 1;
    std::uint16_t data_mask_size = mask_layout::DEFAULT_DATA_MASK_SIZE;
    mask_layout::SoftKeySize soft_key_size = mask_layout::SoftKeySize::Small;
    bool unscaled_mask = false; ///< 1:1 in the top right corner; not reported, so machines keep their pools
    std::uint8_t control_volume = 70;
    std::uint8_t alarm_volume = 90;
    bool audio_muted = false;
    std::uint8_t vt_version = DEFAULT_VT_VERSION; ///< Reported from the next start on; 2 uses AUX-O, later ones AUX-N
    bool show_diagnostics = false;
    std::uint8_t key_light = 50; ///< Brightness of the key LEDs of the keypad in %, 0 is off
    std::uint8_t strip_light = 50; ///< Brightness of the backlight strip of the keypad in %, 0 is off
};

struct HitTarget
{
    HitKind kind = HitKind::None;
    std::uint16_t object_id = 0xFFFF;
    std::uint16_t parent_id = 0xFFFF;
    std::uint8_t key_code = 0;
    std::uint64_t working_set_name = 0;
    TerminalAction terminal_action = TerminalAction::None;
    EditorAction editor_action = EditorAction::None;
    std::uint16_t editor_character = 0; ///< Unicode code point (lowercase on the letter pages)
    std::uint16_t editor_index = 0;
    std::uint8_t aux_protocol = 0;
    std::uint8_t picker_value = 0; ///< Quantity for OpenUnitPicker, chosen value for PickerSelect
    std::uint16_t background = 0; ///< RGB565 colour of a SoftKey, for its light on the keypad
};

enum class EditorTextEncoding : std::uint8_t
{
    ISO8859_1,
    ISO8859_15,
    ISO8859_2,
    ISO8859_4,
    ISO8859_5,
    ISO8859_7,
    UTF8, ///< Decoded WideString
};

struct InputEditorResult
{
    bool handled = false;
    bool committed = false;
    bool cancelled = false;
    InputEditorKind kind = InputEditorKind::None;
    std::uint16_t object_id = 0xFFFF;
    std::string value;
    std::uint16_t selected_index = 0;
    EditorTextEncoding text_encoding = EditorTextEncoding::ISO8859_1;
    bool local = false; ///< A field of the terminal's own menu, not a VT object
};

struct EditorListItem
{
    std::string label;
    std::uint16_t object_id = 0xFFFF;
    EditorTextEncoding encoding = EditorTextEncoding::ISO8859_1;
};

bool render(const std::shared_ptr<isobus::VirtualTerminalServerManagedWorkingSet> &working_set,
            const std::vector<std::shared_ptr<isobus::VirtualTerminalServerManagedWorkingSet>> &working_sets,
            const std::vector<std::shared_ptr<isobus::VirtualTerminalServerManagedWorkingSet>> &auxiliary_working_sets = {});
HitTarget hit_test(std::uint16_t x, std::uint16_t y);
// LCD position of the middle of a soft key place: 0-5 right column, 6-11 left
// column, top down. False for any other number.
bool soft_key_position(int slot, std::uint16_t &x, std::uint16_t &y);
// RGB565 background of the soft key shown at this place. False without one, for
// example while the menu or an input editor is open.
bool soft_key_background(int slot, std::uint16_t &background);
// Whether this Button, Key or input is shown at x, y or up to tolerance LCD pixels away
bool is_target_at(const HitTarget &target, std::uint16_t x, std::uint16_t y, int tolerance);
// Maps an LCD touch point to data mask pixels of the shown working set, as the
// working set designed its pool (ISO 11783-6 H.6 Pointing Event). False when
// the point is outside the data mask or no working set scene is shown.
bool data_mask_position(std::uint16_t lcd_x, std::uint16_t lcd_y, std::uint16_t &mask_x, std::uint16_t &mask_y);
// Draws the queued Graphics Context sub-commands into their canvases. render()
// does this itself; the render task calls it while it holds frames back.
void apply_graphics_context_operations();
// Draws this Button or Key pressed while the operator holds it; 0xFFFF for none.
// working_set_name tells the owner on the User-Layout screen and of external
// objects, as several working sets can use the same object ID (0: the displayed
// working set).
// The caller requests the render.
void set_pressed_object(std::uint16_t object_id, std::uint64_t working_set_name = 0);

// Partial redraw: when only noted objects changed since the last render, render()
// redraws just the rectangles where they are shown (where the display supports it).
// Any render without a note, or after request_full_redraw(), draws everything.
// Source address of a change made by the VT itself on the displayed working set.
constexpr std::uint8_t DISPLAYED_WORKING_SET = 0xFF;
// Notes that an object of the working set at this source address changed in a way
// that shows only in the object's own area (value, colour, attributes).
void mark_object_changed(std::uint8_t source_address, std::uint16_t object_id);
void request_full_redraw();
// The objects of this working set (NAME) that the last frame showed in the mask of
// another one through External Object Pointers.
std::vector<std::uint16_t> external_objects_shown_of(std::uint64_t name);
// True when no change waits for a render and no frame is being drawn: the
// LCD shows the effect of every command received so far. Screen Capture
// waits for this, so an image requested right after a change shows it.
bool display_settled();
// True once after a render that could not get a frame to draw into; its
// changes wait for the next render, which the caller should retry soon.
bool take_frame_unavailable();
// Lock/Unlock Mask (ISO 11783-6 F.46): while the shown Data Mask is locked,
// frames redraw only the soft keys and the working set bar; unfreezing
// redraws everything.
void set_data_mask_frozen(bool frozen);
// Flashing (main/vt_flash.hpp, 700 ms period): true once per flash phase change while the
// screen shows flashing objects that may change (not while only the locked Data
// Mask holds them). The caller then requests a render, which redraws only the
// flashing objects where the display supports partial redraw.
bool take_flash_redraw_due();
// Marks the working set with this NAME as suspended (its object pool was deleted
// or rejected): its tile gets a red frame, a warning sign and a short text, and
// tapping it shows the reason. An empty reason clears the mark.
void set_working_set_suspension(std::uint64_t name, const ui_text::Text &reason);
// The reason the working set is suspended, or an empty Text if it is not.
ui_text::Text working_set_suspension(std::uint64_t name);
// The next render without notes repeats the last partial one (trailing renders).
void request_repeat_last_update();
bool is_menu_open();
// The auxiliary assignment page of the menu is shown
bool is_aux_page_open();
bool is_keypad_page_open();
void apply_terminal_action(TerminalAction action, std::uint8_t value = 0);
void close_menu();
// User-Layout screen: true while its cell picker covers it (the masks are not visible then).
bool is_user_layout_picker_open();
// Maps the object chosen in the User-Layout picker to the picked cell.
bool apply_user_layout_selection(std::uint64_t working_set_name, std::uint16_t object_id);
void set_terminal_settings(const TerminalSettings &settings);
TerminalSettings get_terminal_settings();
// The VT version chosen when the terminal started. Working sets ask for it once
// and build their pool and messages on it, so a new choice needs a restart.
std::uint8_t running_vt_version();
void set_metric_units(bool metric);
bool get_metric_units();
void set_notice(ui_text::Id text);
void open_input_editor(InputEditorKind kind,
                       std::uint16_t object_id,
                       const std::string &initial_value,
                       std::size_t maximum_length = 32,
                       const std::vector<EditorListItem> &list_items = {},
                       std::uint16_t selected_index = 0,
                       EditorTextEncoding text_encoding = EditorTextEncoding::ISO8859_1,
                       std::uint64_t working_set_name = 0,
                       const input_validation::Rules &validation = {});
// Opens the text editor for a field of the terminal's own menu. The result is
// marked local; object_id is the field passed here.
void open_local_text_editor(std::uint16_t field, const std::string &title, const std::string &initial_value, std::size_t maximum_length);
// Opens the list editor for a field of the terminal's own menu (items by label).
void open_local_list_editor(std::uint16_t field, const std::string &title, const std::vector<std::string> &items);
InputEditorResult apply_editor_action(EditorAction action, std::uint16_t character = 0, std::uint16_t index = 0);
// Replaces the items of the open list editor when it edits this object of
// this working set; the selected item stays, within the new item count.
void update_input_editor_list(std::uint64_t working_set_name,
                              std::uint16_t object_id,
                              const std::vector<EditorListItem> &list_items);
bool is_input_editor_open();
void close_input_editor();
// An Animation moved on to its next item (any thread): only its area is redrawn
void mark_animation_advanced(std::uint8_t source_address, std::uint16_t object_id);
// Stops the frame being drawn, from the CAN thread before it deletes a pool:
// the delete would otherwise wait for the frame, and the CAN thread sends
// nothing meanwhile. The frame is discarded and drawn again in full.
void abort_frame();
void clear();
}
