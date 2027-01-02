#include "isobus_terminal_server.hpp"
#include "keypad.hpp"

#include "aux_n_manager.hpp"
#include "board_pins.hpp"
#include "can_monitor.hpp"
#include "gnss_um982.hpp"
#include "lvgl_terminal_view.hpp"
#include "object_pool_store.hpp"
#include "screen_capture.hpp"
#include "text_edit_model.hpp"
#include "user_layout.hpp"
#include "vt_graphic_cache.hpp"
#include "vt_graphics_context.hpp"
#include "vt_scene_renderer.hpp"
#include "vt_audio.hpp"

#include "esp_app_desc.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_pthread.h"
#include "esp_timer.h"
#include "esp_system.h"
#include "esp_mac.h"
#include "nvs.h"

#if ISOVT_ENABLE_AGISOSTACK
#include "object_tree_lock.hpp"

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "isobus/isobus/can_NAME.hpp"
#include "isobus/isobus/can_network_manager.hpp"
#include "isobus/isobus/can_stack_logger.hpp"
#include "isobus/isobus/isobus_virtual_terminal_objects.hpp"
#include "isobus/isobus/isobus_virtual_terminal_server.hpp"
#include "isobus/isobus/isobus_diagnostic_protocol.hpp"
#include "isobus/isobus/isobus_speed_distance_messages.hpp"
#include "isobus/isobus/isobus_machine_speed_direction_constants.hpp"
#include "isobus/isobus/isobus_machine_selected_speed.hpp"
#include "isobus/hardware_integration/can_hardware_interface.hpp"
#include "isobus/utility/system_timing.hpp"

#include <algorithm>
#include <cstring>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdlib>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <utility>
#include <vector>

#endif

namespace
{
constexpr char TAG[] = "isovt";

#if ISOVT_ENABLE_AGISOSTACK
constexpr std::uint8_t VT_PREFERRED_ADDRESS = 0x26;
constexpr std::uint32_t OBJECT_POOL_PROGRESS_UPDATE_MS = 200;
// No object-pool transfer session and no new component for this long ends the
// progress display. Longer than the TP/ETP timeouts of ISO 11783-3.
constexpr std::uint32_t OBJECT_POOL_STALL_TIMEOUT_MS = 6000;
// ISO 11783-6 End of Object Pool response, error code "any other error"
// (the code the server sends for a parse failure).
constexpr std::uint8_t OBJECT_POOL_ANY_OTHER_ERROR = 0x10;
constexpr std::uint32_t WORKING_SET_MAINTENANCE_TIMEOUT_MS = 3000;
// Identify VT (ISO 11783-6 D.18): how long the VT Number is shown
constexpr std::uint32_t IDENTIFY_VT_DISPLAY_MS = 3000;

std::uint16_t configured_data_mask_size()
{
    return mask_layout::valid_data_mask_size(vt_scene_renderer::get_terminal_settings().data_mask_size, board::LCD_HEIGHT);
}

std::uint8_t configured_soft_key_size()
{
    return static_cast<std::uint8_t>(mask_layout::soft_key_designator_size(
        configured_data_mask_size(), vt_scene_renderer::get_terminal_settings().soft_key_size));
}

std::uint32_t expected_object_pool_bytes = 0;
std::uint32_t last_object_pool_progress_timestamp_ms = 0;
std::uint8_t last_object_pool_percent = 0;
std::uint32_t last_object_pool_activity_ms = 0;
// Clients whose pool was removed by Delete Object Pool; their loss is not alarmed.
std::mutex deleted_pool_mutex;
std::set<std::uint64_t> deleted_pool_clients;
// NAME of the working set the open VT menu covers (0: none). Menu actions on
// "the active working set" act on it, as the protocol reports none meanwhile.
std::atomic<std::uint64_t> menu_hidden_working_set{0};

void begin_object_pool_progress(std::uint32_t expected_bytes);
void finish_object_pool_progress();
bool render_working_set(const std::shared_ptr<isobus::VirtualTerminalServerManagedWorkingSet> &working_set);
bool render_displayed_working_set(const std::shared_ptr<isobus::VirtualTerminalServerManagedWorkingSet> &input_owner);

// Construct before the CAN tasks start. Repaint callbacks can run while the
// scheduler is suspended, where ESP-IDF cannot wait for local-static guards.
std::vector<std::weak_ptr<isobus::VirtualTerminalServerManagedWorkingSet>> announced_working_sets;
std::recursive_mutex announced_working_sets_mutex;

std::uint64_t client_name(const std::shared_ptr<isobus::VirtualTerminalServerManagedWorkingSet> &working_set)
{
    const auto control_function = working_set ? working_set->get_control_function() : nullptr;
    return control_function ? control_function->get_NAME().get_full_name() : 0;
}

// The alarm text after a working set was suspended (ISO 11783-6 C.2.5: "inform
// the operator by an alarm type method of the suspension of the Working Set and
// indicate the reason for the deletion"). One line each: the working set, what
// failed, the faulty object and, if so, that the pool was deleted.
ui_text::Text suspension_reason(unsigned address,
                                std::uint64_t name,
                                bool at_end_of_object_pool,
                                bool by_load_version,
                                std::uint8_t error_codes,
                                std::uint16_t parent_of_faulting_object,
                                std::uint16_t faulting_object,
                                std::uint8_t object_pool_error_codes)
{
    constexpr std::uint8_t VT_OUT_OF_MEMORY = 0x02;
    constexpr std::uint8_t UNKNOWN_OBJECT_REFERENCE = 0x02;
    constexpr std::uint8_t POOL_DELETED = 0x08;
    return [=]() {
        std::string text = ui_text::format(ui_text::Id::AlertWorkingSetSuspended, address, static_cast<unsigned long long>(name));
        text += '\n';
        text += by_load_version         ? std::string(ui_text::get(ui_text::Id::AlertReasonLoadVersion))
              : at_end_of_object_pool ? ui_text::format(ui_text::Id::AlertReasonEndOfPool,
                                                        static_cast<unsigned>(error_codes),
                                                        static_cast<unsigned>(object_pool_error_codes))
                                      : std::string(ui_text::get(ui_text::Id::AlertReasonShownMask));
        text += '\n';
        if ((error_codes & VT_OUT_OF_MEMORY) != 0)
        {
            text += ui_text::get(ui_text::Id::AlertOutOfMemory);
        }
        else
        {
            text += ui_text::format(((object_pool_error_codes & UNKNOWN_OBJECT_REFERENCE) != 0) ? ui_text::Id::AlertMissingObject : ui_text::Id::AlertFaultyObject,
                                    static_cast<unsigned>(faulting_object),
                                    static_cast<unsigned>(parent_of_faulting_object));
        }
        if ((object_pool_error_codes & POOL_DELETED) != 0)
        {
            text += '\n';
            text += ui_text::get(ui_text::Id::AlertPoolDeleted);
        }
        return text;
    };
}

// Shows the alarm box on top of whatever is on the screen: the status screen
// draws it at once, a shown working set, the menu or the User-Layout screen with
// the frame requested here.
void show_alert_on_top(const ui_text::Text &message,
                       const std::shared_ptr<isobus::VirtualTerminalServerManagedWorkingSet> &shown_working_set)
{
    vt_view::show_alert(message);
    vt_scene_renderer::request_full_redraw();
    render_working_set(shown_working_set);
}

class EspCanLogger final : public isobus::CANStackLogger
{
public:
    void sink_CAN_stack_log(LoggingLevel level, const std::string &text) override
    {
        switch (level)
        {
            case LoggingLevel::Debug:
                ESP_LOGD(TAG, "%s", text.c_str());
                break;
            case LoggingLevel::Info:
                ESP_LOGI(TAG, "%s", text.c_str());
                break;
            case LoggingLevel::Warning:
                ESP_LOGW(TAG, "%s", text.c_str());
                break;
            case LoggingLevel::Error:
            case LoggingLevel::Critical:
                ESP_LOGE(TAG, "%s", text.c_str());
                break;
        }
    }
};

class EspVirtualTerminalServer final : public isobus::VirtualTerminalServer
{
public:
    explicit EspVirtualTerminalServer(std::shared_ptr<isobus::InternalControlFunction> control_function) :
      VirtualTerminalServer(std::move(control_function))
    {
        // aux_n_manager makes the AUX-N assignments and sends Auxiliary
        // Assignment Type 2 and Input Status Enable itself, so the server
        // must not send them a second time (upstream #1047)
        set_auxiliary_assignments_handled_by_application(true);
    }

    void update_server()
    {
        // The server reads and changes the working set list and the object pools only in update().
        // The renderer and touch handling take the same lock before they read them.
        {
            const std::lock_guard<std::recursive_mutex> working_set_list_lock(working_set_list_mutex);
            use_psram_stack_for_parsing_threads();
            // In learn mode, which the VT status reports, the input units send their
            // status to this VT and the implements don't act on it (ISO 11783-6 J.8)
            set_auxiliary_learn_mode(aux_n::update_learning(vt_scene_renderer::is_aux_page_open()));
            update();
            report_terminated_control_audio();
        }
        // update() sent the Preferred Assignment responses, the assignments follow them (ISO 11783-6 J.5)
        aux_n::apply_preferred_assignments();
    }

    static void use_psram_stack_for_parsing_threads()
    {
        // update() starts the object pool parsing thread with std::thread, which takes the pthread
        // configuration of this thread. Parsing only touches PSRAM objects, so its stack goes to PSRAM
        // and leaves the scarce internal RAM to CAN, UART and DMA.
        static thread_local bool configured = false;
        if (configured)
        {
            return;
        }
        esp_pthread_cfg_t config = esp_pthread_get_default_config();
        esp_pthread_get_cfg(&config);
        config.stack_size = 24576;
        config.stack_alloc_caps = MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT;
        config.thread_name = "vt_pool";
        config.inherit_cfg = false;
        configured = (ESP_OK == esp_pthread_set_cfg(&config));
    }

    // Lock/Unlock Mask (ISO 11783-6 F.46): operator input on a locked mask
    // releases the lock with the "operator induced" bit (F.47 bit 6). Called
    // from the touch task before the input is reported, so the working set
    // learns of the unlock before it reacts to the input.
    void release_mask_lock_for_operator(const std::shared_ptr<isobus::VirtualTerminalServerManagedWorkingSet> &working_set)
    {
        const std::lock_guard<std::recursive_mutex> working_set_list_lock(working_set_list_mutex);
        if (working_set && release_mask_lock(working_set))
        {
            ESP_LOGI(TAG, "Mask lock released by operator input");
        }
    }

    // Macros run commands that read and change the object pools, which the
    // server does on the CAN thread in update(). Operator input runs them on
    // the touch task under the working set list lock, so update() waits.
    void process_operator_macro(const std::shared_ptr<isobus::VTObject> &object,
                                isobus::EventID event,
                                const std::shared_ptr<isobus::VirtualTerminalServerManagedWorkingSet> &working_set)
    {
        if (object)
        {
            const std::lock_guard<std::recursive_mutex> working_set_list_lock(working_set_list_mutex);
            process_macro(object, event, object->get_object_type(), working_set);
        }
    }

    float object_pool_load_percent() const
    {
        const std::lock_guard<std::recursive_mutex> working_set_list_lock(working_set_list_mutex);
        float result = 0.0F;
        for (const auto &working_set : managedWorkingSetList)
        {
            const float percent = working_set->iop_load_percentage();
            if ((percent > 0.0F) && (percent < 100.0F))
            {
                result = std::max(result, percent);
            }
        }
        return result;
    }

    std::vector<std::shared_ptr<isobus::VirtualTerminalServerManagedWorkingSet>> get_renderable_working_sets() const
    {
		const std::lock_guard<std::recursive_mutex> working_set_list_lock(working_set_list_mutex);
        std::vector<std::shared_ptr<isobus::VirtualTerminalServerManagedWorkingSet>> result;
        result.reserve(managedWorkingSetList.size());
        for (const auto &working_set : managedWorkingSetList)
        {
            if (is_selectable_working_set(working_set))
            {
                result.push_back(working_set);
            }
        }
        return result;
    }

    std::vector<std::shared_ptr<isobus::VirtualTerminalServerManagedWorkingSet>> get_all_working_sets() const
    {
        const std::lock_guard<std::recursive_mutex> working_set_list_lock(working_set_list_mutex);
        std::vector<std::shared_ptr<isobus::VirtualTerminalServerManagedWorkingSet>> result;
        for (const auto &working_set : managedWorkingSetList)
        {
            // The parser mutates the object map on another thread. AUX catalog
            // scanning and rendering must wait until it has finished.
            using State = isobus::VirtualTerminalServerManagedWorkingSet::ObjectPoolProcessingThreadState;
            const auto state = working_set->get_object_pool_processing_state();
            if ((state == State::Success) || (state == State::Joined))
            {
                result.push_back(working_set);
            }
        }
        return result;
    }

    bool ensure_active_working_set(const std::shared_ptr<isobus::VirtualTerminalServerManagedWorkingSet> &working_set)
    {
        if (ui_active_working_set)
        {
            sync_active_masks(ui_active_working_set);
            return true;
        }
        // The User-Layout Data Mask belongs to the VT; no working set takes over
        // until the operator selects one (ISO 11783-6 4.7.2).
        if (user_layout::is_open())
        {
            return false;
        }
        // Not while the VT menu covers the screen (ISO 11783-6 4.6.5): closing
        // the menu brings a working set to the front.
        return !vt_scene_renderer::is_menu_open() &&
               is_selectable_working_set(working_set) && activate_working_set(working_set);
    }

    // A working set with a parsed pool, by the NAME of its master.
    std::shared_ptr<isobus::VirtualTerminalServerManagedWorkingSet> find_working_set(std::uint64_t name) const
    {
        for (const auto &working_set : get_all_working_sets())
        {
            if (client_name(working_set) == name)
            {
                return working_set;
            }
        }
        return nullptr;
    }

    // Brings back the working set the VT menu covered. It may be a working set
    // that is not selectable but was in front for its alarm mask.
    bool restore_working_set(std::uint64_t name)
    {
        const auto working_set = (name != 0) ? find_working_set(name) : nullptr;
        if (!working_set || !working_set->get_control_function() ||
            !working_set->get_working_set_object() ||
            (working_set->get_working_set_object()->get_object_type() != isobus::VirtualTerminalObjectType::WorkingSet))
        {
            return false;
        }
        return activate_working_set_unchecked(working_set);
    }

    // Sends a VT On User-Layout Hide/Show message (H.20) to the working set
    // master with this NAME, also while its pool is being parsed.
    bool send_user_layout_hide_show(std::uint64_t name, const std::array<std::uint8_t, isobus::CAN_DATA_LENGTH> &data)
    {
        std::shared_ptr<isobus::ControlFunction> destination;
        {
            const std::lock_guard<std::recursive_mutex> working_set_list_lock(working_set_list_mutex);
            for (const auto &working_set : managedWorkingSetList)
            {
                if (client_name(working_set) == name)
                {
                    destination = working_set->get_control_function();
                    break;
                }
            }
        }
        if (!destination || !destination->get_address_valid())
        {
            return false;
        }
        return isobus::CANNetworkManager::CANNetwork.send_can_message(
            static_cast<std::uint32_t>(isobus::CANLibParameterGroupNumber::VirtualTerminalToECU),
            data.data(),
            data.size(),
            get_internal_control_function(),
            destination,
            get_priority());
    }

    // An alarm mask brings its working set to the front (ISO 11783-6 4.6.14,
    // table 4): always when no working set is active or the active one shows a
    // data mask; against another alarm mask only with a higher priority (equal
    // priority keeps the older one). For a working set that is not selectable
    // this is defined from version 6 on; espVT applies the same rules.
    bool show_alarm_mask(const std::shared_ptr<isobus::VirtualTerminalServerManagedWorkingSet> &working_set,
                         std::uint16_t mask_id)
    {
        if (!working_set || (working_set == ui_active_working_set))
        {
            return false;
        }
        const auto mask = working_set->get_object_by_id(mask_id);
        if (!mask || (mask->get_object_type() != isobus::VirtualTerminalObjectType::AlarmMask))
        {
            return false;
        }
        const auto priority = std::static_pointer_cast<isobus::AlarmMask>(mask)->get_mask_priority();
        if (ui_active_working_set && ui_active_working_set->get_working_set_object())
        {
            const auto active_object = std::static_pointer_cast<isobus::WorkingSet>(ui_active_working_set->get_working_set_object());
            const auto active_mask = ui_active_working_set->get_object_by_id(active_object->get_active_mask());
            if (active_mask && (active_mask->get_object_type() == isobus::VirtualTerminalObjectType::AlarmMask) &&
                (static_cast<std::uint8_t>(std::static_pointer_cast<isobus::AlarmMask>(active_mask)->get_mask_priority()) <=
                 static_cast<std::uint8_t>(priority)))
            {
                return false;
            }
        }
        using State = isobus::VirtualTerminalServerManagedWorkingSet::ObjectPoolProcessingThreadState;
        const auto state = working_set->get_object_pool_processing_state();
        if (((state != State::Success) && (state != State::Joined)) || !working_set->get_working_set_object())
        {
            return false;
        }
        ESP_LOGI(TAG, "Alarm mask %u brings working set 0x%016llx to the front",
                 static_cast<unsigned>(mask_id),
                 static_cast<unsigned long long>(client_name(working_set)));
        return activate_working_set_unchecked(working_set);
    }

    // The address of a working set master can change by address claim; the VT
    // status reports the address it has now.
    void refresh_active_master_address()
    {
        if (activeWorkingSet && activeWorkingSet->get_control_function() &&
            activeWorkingSet->get_control_function()->get_address_valid())
        {
            activeWorkingSetMasterAddress = activeWorkingSet->get_control_function()->get_address();
        }
    }

    // True if the working set of this NAME is still connected at another address.
    bool working_set_moved_from(std::uint64_t name, std::uint8_t old_address)
    {
        const std::lock_guard<std::recursive_mutex> working_set_list_lock(working_set_list_mutex);
        for (const auto &working_set : managedWorkingSetList)
        {
            const auto control_function = working_set->get_control_function();
            if ((client_name(working_set) == name) && control_function && control_function->get_address_valid() &&
                (control_function->get_address() != old_address))
            {
                return true;
            }
        }
        return false;
    }

    std::shared_ptr<isobus::VirtualTerminalServerManagedWorkingSet> get_ui_active_working_set() const
    {
        return ui_active_working_set;
    }

    bool deactivate_working_set(std::uint64_t name)
    {
        if (!ui_active_working_set || (client_name(ui_active_working_set) != name))
        {
            return false;
        }

        ESP_LOGI(TAG, "Hiding inactive working set 0x%016llx without deleting its cached pool",
                 static_cast<unsigned long long>(name));
        ui_active_working_set.reset();
        activeWorkingSet.reset();
        activeWorkingSetMasterAddress = isobus::NULL_CAN_ADDRESS;
        activeWorkingSetDataMaskObjectID = isobus::NULL_OBJECT_ID;
        activeWorkingSetSoftkeyMaskObjectID = isobus::NULL_OBJECT_ID;
        vt_audio::set_alarm_signal(static_cast<std::uint8_t>(isobus::AlarmMask::AcousticSignal::None));
        return true;
    }

    // ISO 11783-6 4.6.5: the operator leaves the active working set (the VT
    // menu covers it). The working set keeps its pool and state, its On Hide
    // and On Deactivate macros run, and the VT status reports no active
    // working set right away (Active to Hidden, 4.6.8 Table 3). Returns the
    // hidden one.
    std::shared_ptr<isobus::VirtualTerminalServerManagedWorkingSet> hide_active_working_set()
    {
        const auto working_set = ui_active_working_set;
        if (!working_set)
        {
            return nullptr;
        }
        notify_working_set_visibility(working_set, false);
        ui_active_working_set.reset();
        activeWorkingSet.reset();
        activeWorkingSetMasterAddress = isobus::NULL_CAN_ADDRESS;
        activeWorkingSetDataMaskObjectID = isobus::NULL_OBJECT_ID;
        activeWorkingSetSoftkeyMaskObjectID = isobus::NULL_OBJECT_ID;
        vt_audio::set_alarm_signal(static_cast<std::uint8_t>(isobus::AlarmMask::AcousticSignal::None));
        send_status_now();
        ESP_LOGI(TAG, "Operator left working set 0x%016llx", static_cast<unsigned long long>(client_name(working_set)));
        return working_set;
    }

    void send_status_now()
    {
        statusMessageTimestamp_ms = isobus::SystemTiming::get_timestamp_ms();
        send_status_message();
    }

    // ISO 11783-6: a working set master that sends no Working Set Maintenance
    // message for 3 s has shut down. Removes such working sets from the server
    // and returns them; the caller clears the display and alerts the operator.
    std::vector<std::shared_ptr<isobus::VirtualTerminalServerManagedWorkingSet>> remove_lost_working_sets()
    {
        using State = isobus::VirtualTerminalServerManagedWorkingSet::ObjectPoolProcessingThreadState;
        std::vector<std::shared_ptr<isobus::VirtualTerminalServerManagedWorkingSet>> lost;
        const std::lock_guard<std::recursive_mutex> working_set_list_lock(working_set_list_mutex);
        for (auto it = managedWorkingSetList.begin(); it != managedWorkingSetList.end();)
        {
            const auto working_set = *it;
            const std::uint32_t maintenance_ms = working_set->get_working_set_maintenance_message_timestamp_ms();
            const State state = working_set->get_object_pool_processing_state();
            if ((maintenance_ms == 0) ||
                !isobus::SystemTiming::time_expired_ms(maintenance_ms, WORKING_SET_MAINTENANCE_TIMEOUT_MS) ||
                (state == State::Running))
            {
                ++it;
                continue;
            }
            if ((state == State::Success) || (state == State::Fail))
            {
                working_set->join_parsing_thread();
            }
            if (working_set == ui_active_working_set)
            {
                ui_active_working_set.reset();
            }
            if (working_set == activeWorkingSet)
            {
                activeWorkingSet.reset();
                activeWorkingSetMasterAddress = isobus::NULL_CAN_ADDRESS;
                activeWorkingSetDataMaskObjectID = isobus::NULL_OBJECT_ID;
                activeWorkingSetSoftkeyMaskObjectID = isobus::NULL_OBJECT_ID;
                vt_audio::set_alarm_signal(static_cast<std::uint8_t>(isobus::AlarmMask::AcousticSignal::None));
            }
            lost.push_back(working_set);
            it = managedWorkingSetList.erase(it);
        }
        return lost;
    }

    bool activate_working_set(std::uint64_t name)
    {
		const std::lock_guard<std::recursive_mutex> working_set_list_lock(working_set_list_mutex);
        for (const auto &working_set : managedWorkingSetList)
        {
            if ((client_name(working_set) == name) && is_selectable_working_set(working_set))
            {
                return activate_working_set(working_set);
            }
        }
        return false;
    }

    bool activate_working_set(const std::shared_ptr<isobus::VirtualTerminalServerManagedWorkingSet> &working_set)
    {
        if (!is_selectable_working_set(working_set))
        {
            return false;
        }
        return activate_working_set_unchecked(working_set);
    }

    bool activate_working_set_unchecked(const std::shared_ptr<isobus::VirtualTerminalServerManagedWorkingSet> &working_set)
    {
        // A working set (selected by the operator or with an alarm mask) replaces
        // the User-Layout screen; its objects are reported hidden afterwards.
        user_layout::set_open(false);
        const auto previous_working_set = ui_active_working_set;
        if (previous_working_set && (previous_working_set != working_set))
        {
            notify_working_set_visibility(previous_working_set, false);
        }
        ui_active_working_set = working_set;
        activeWorkingSet = working_set;
        activeWorkingSetMasterAddress = working_set->get_control_function()->get_address();
        sync_active_masks(working_set);
        notify_working_set_visibility(working_set, true);
        ESP_LOGI(TAG, "Active working set changed to 0x%016llx (SA %u)",
                 static_cast<unsigned long long>(client_name(working_set)),
                 static_cast<unsigned>(activeWorkingSetMasterAddress));
        return true;
    }

    bool is_selectable_working_set(
        const std::shared_ptr<isobus::VirtualTerminalServerManagedWorkingSet> &working_set) const
    {
        if (!working_set || !working_set->get_control_function())
        {
            return false;
        }
        using State = isobus::VirtualTerminalServerManagedWorkingSet::ObjectPoolProcessingThreadState;
        const auto state = working_set->get_object_pool_processing_state();
        if ((state != State::Success) && (state != State::Joined))
        {
            return false;
        }
        const auto object = working_set->get_working_set_object();
        return object &&
               (object->get_object_type() == isobus::VirtualTerminalObjectType::WorkingSet) &&
               std::static_pointer_cast<isobus::WorkingSet>(object)->get_selectable();
    }

    void sync_active_masks(const std::shared_ptr<isobus::VirtualTerminalServerManagedWorkingSet> &working_set)
    {
        if ((working_set != ui_active_working_set) || !working_set || !working_set->get_working_set_object())
        {
            return;
        }

        const auto working_set_object = std::static_pointer_cast<isobus::WorkingSet>(working_set->get_working_set_object());
        activeWorkingSetDataMaskObjectID = working_set_object->get_active_mask();
        activeWorkingSetSoftkeyMaskObjectID = isobus::NULL_OBJECT_ID;
        const auto data_mask = working_set->get_object_by_id(activeWorkingSetDataMaskObjectID);
        if (data_mask && (data_mask->get_object_type() == isobus::VirtualTerminalObjectType::DataMask))
        {
            activeWorkingSetSoftkeyMaskObjectID = std::static_pointer_cast<isobus::DataMask>(data_mask)->get_soft_key_mask();
            vt_audio::set_alarm_signal(static_cast<std::uint8_t>(isobus::AlarmMask::AcousticSignal::None));
        }
        else if (data_mask && (data_mask->get_object_type() == isobus::VirtualTerminalObjectType::AlarmMask))
        {
            const auto alarm_mask = std::static_pointer_cast<isobus::AlarmMask>(data_mask);
            activeWorkingSetSoftkeyMaskObjectID = alarm_mask->get_soft_key_mask();
            vt_audio::set_alarm_signal(static_cast<std::uint8_t>(alarm_mask->get_signal_priority()));
        }
        // While an object pool is being transferred or parsed, its active mask
        // can be temporarily unresolved. Keep the previous alarm state then;
        // toggling None/alarm here would replay the alarm on every refresh.
    }

private:
    // Identify VT (ISO 11783-6 D.18): the VT Number, function instance + 1,
    // for 3 s over everything shown, unless an Alarm Mask is active. The
    // server answers a destination-specific request itself (D.19).
    void identify_vt() override
    {
        if (is_alarm_mask_shown())
        {
            ESP_LOGI(TAG, "Identify VT ignored: an alarm mask is active");
            return;
        }
        // The NAME in use; a changed terminal number setting applies only after a restart (4.6.25)
        const auto control_function = get_internal_control_function();
        const unsigned vt_number = control_function ? (control_function->get_NAME().get_function_instance() + 1U) :
                                                      vt_scene_renderer::get_terminal_settings().terminal_number;
        ESP_LOGI(TAG, "Identify VT: showing VT number %u", vt_number);
        vt_view::show_identification(static_cast<std::uint8_t>(vt_number), IDENTIFY_VT_DISPLAY_MS);
        vt_scene_renderer::request_full_redraw();
        render_working_set(ui_active_working_set);
    }

    bool is_alarm_mask_shown() const
    {
        if (!ui_active_working_set || !ui_active_working_set->get_working_set_object())
        {
            return false;
        }
        const auto working_set_object = std::static_pointer_cast<isobus::WorkingSet>(ui_active_working_set->get_working_set_object());
        const auto mask = ui_active_working_set->get_object_by_id(working_set_object->get_active_mask());
        return mask && (mask->get_object_type() == isobus::VirtualTerminalObjectType::AlarmMask);
    }

    void screen_capture(std::uint8_t item,
                        std::uint8_t path,
                        std::shared_ptr<isobus::ControlFunction> requestor) override
    {
        // ISO 11783-6 Screen Capture: item 0 (screen image) onto path 1 (VT
        // accessible storage), here a USB stick. The response follows when the
        // file is written and carries its image number.
        std::uint8_t error = 0;
        if (!screen_capture::is_supported())
        {
            error = static_cast<std::uint8_t>(ScreenCaptureResponseErrorBit::RemovableMediaUnavailable);
        }
        else if (item != 0)
        {
            error = static_cast<std::uint8_t>(ScreenCaptureResponseErrorBit::UnsupportedItemRequest);
        }
        else if (path != 1)
        {
            error = static_cast<std::uint8_t>(ScreenCaptureResponseErrorBit::UnsupportedPathRequest);
        }
        else if (!screen_capture::is_media_ready() && !screen_capture::is_media_coming())
        {
            error = static_cast<std::uint8_t>(ScreenCaptureResponseErrorBit::RemovableMediaUnavailable);
        }
        else if (!screen_capture::request(0, [this, item, path, requestor](std::uint8_t error_bits, std::uint16_t image_number) {
                     send_capture_screen_response(item, path, error_bits, image_number, requestor);
                 }))
        {
            error = static_cast<std::uint8_t>(ScreenCaptureResponseErrorBit::TransferBufferBusy);
        }
        if (error != 0)
        {
            ESP_LOGW(TAG, "Screen Capture item %u path %u refused, error bits 0x%02x%s",
                     static_cast<unsigned>(item), static_cast<unsigned>(path), static_cast<unsigned>(error),
                     (error == static_cast<std::uint8_t>(ScreenCaptureResponseErrorBit::RemovableMediaUnavailable)) ?
                       ((screen_capture::get_settings().target == screen_capture::Target::NetworkShare) ? " (network share not connected)" : " (no USB stick)") :
                       "");
            send_capture_screen_response(item, path, error, 0, std::move(requestor));
        }
    }

    void control_audio_signal(std::uint8_t activations,
                              std::uint16_t frequency_hz,
                              std::uint16_t duration_ms,
                              std::uint16_t off_time_ms,
                              std::shared_ptr<isobus::ControlFunction> source) override
    {
        if (activations > 0U)
        {
            control_audio_owner = source;
        }
        else if (control_audio_owner == source)
        {
            control_audio_owner.reset();
        }
        vt_audio::play_control_signal(activations, frequency_hz, duration_ms, off_time_ms);
    }

    // One speaker: the signal of one working set makes the device busy for the
    // others (ISO 11783-6 F.11); the owner can replace or stop its own signal.
    bool get_is_audio_device_busy(std::shared_ptr<isobus::ControlFunction> source) const override
    {
        // While an Alarm Mask signal plays, control audio waits (4.6.14 c)
        return vt_audio::is_alarm_playing() ||
               (vt_audio::is_control_signal_active() && control_audio_owner && (control_audio_owner != source));
    }

    // An Alarm Mask signal cut a working set's signal short (4.6.14 c, H.22)
    void report_terminated_control_audio()
    {
        if (vt_audio::take_control_signal_terminated() && control_audio_owner)
        {
            ESP_LOGI(TAG, "Control audio of address %u terminated by an alarm",
                     static_cast<unsigned>(control_audio_owner->get_address()));
            send_control_audio_signal_termination(control_audio_owner);
            control_audio_owner.reset();
        }
    }

    // Preferred Assignment command (ISO 11783-6 J.7.7): aux_n checks it, the
    // server sends the one response from the result (J.7.8). Runs on the CAN
    // thread inside update(); the accepted assignments are sent after it.
    std::uint8_t check_preferred_assignment(std::shared_ptr<isobus::VirtualTerminalServerManagedWorkingSet> working_set,
                                            const std::vector<std::uint8_t> &data,
                                            std::uint16_t &faulty_function_object_id) override
    {
        return aux_n::check_preferred_assignment(working_set->get_control_function(), data, faulty_function_object_id);
    }

    // ESC command: close the operator's input editor without a new value as well
    std::uint16_t abort_input(std::shared_ptr<isobus::VirtualTerminalServerManagedWorkingSet> working_set) override
    {
        if ((working_set->get_object_open_for_input() != isobus::NULL_OBJECT_ID) &&
            vt_scene_renderer::is_input_editor_open())
        {
            vt_scene_renderer::close_input_editor();
        }
        // ESC command (ISO 11783-6): the input loses focus and the working set
        // gets the deselect message
        const std::uint16_t aborted = working_set ? working_set->get_object_open_for_input() : isobus::NULL_OBJECT_ID;
        if (aborted == isobus::NULL_OBJECT_ID)
        {
            return aborted;
        }
        working_set->set_object_open_for_input(isobus::NULL_OBJECT_ID);
        send_select_input_object_message(aborted, false, false, working_set->get_control_function());
        // The server runs the object's On ESC macro after this returns
        // The input can also be an external object in the mask of another working set
        render_displayed_working_set(working_set);
        return aborted;
    }

    void set_audio_volume(std::uint8_t volume_percent,
                          std::shared_ptr<isobus::ControlFunction>) override
    {
        vt_audio::set_requested_control_volume(volume_percent);
    }

    // For the Auxiliary Capabilities response (ISO 11783-6 J.7.14)
    std::vector<AuxiliaryAssignment> get_auxiliary_assignments() const override
    {
        std::vector<AuxiliaryAssignment> assignments;
        for (const auto &entry : aux_n::get_catalog().assignments)
        {
            if (entry.protocol != aux_n::Protocol::Type2)
            {
                continue;
            }
            AuxiliaryAssignment assignment;
            assignment.functionWorkingSet = find_working_set(entry.implement_name);
            assignment.inputWorkingSet = find_working_set(entry.device_name);
            assignment.functionObjectID = entry.function_object_id;
            assignment.inputObjectID = entry.input_object_id;
            assignment.isAcknowledged = entry.confirmed;
            assignment.hasFailed = (entry.error_code != 0);
            if (assignment.functionWorkingSet && assignment.inputWorkingSet)
            {
                assignments.push_back(assignment);
            }
        }
        return assignments;
    }

    // Animations also run in the Window Masks and Key Groups on the User-Layout
    // screen, and in external objects shown by another working set
    bool get_is_animation_visible(const std::shared_ptr<isobus::VirtualTerminalServerManagedWorkingSet> &working_set,
                                  std::uint16_t object_id) const override
    {
        if (vt_scene_renderer::is_menu_open())
        {
            return false;
        }
        const std::uint64_t name = client_name(working_set);
        for (const std::uint16_t shown_object : vt_scene_renderer::external_objects_shown_of(name))
        {
            if (get_is_drawn_by(working_set, shown_object, object_id))
            {
                return true;
            }
        }
        if (!user_layout::is_open())
        {
            return isobus::VirtualTerminalServer::get_is_animation_visible(working_set, object_id);
        }
        const auto mapping = user_layout::snapshot();
        for (const auto &entry : mapping.entries())
        {
            if ((entry.name == name) && user_layout::displayable_object(entry, working_set) &&
                get_is_drawn_by(working_set, entry.object_id, object_id))
            {
                return true;
            }
        }
        return false;
    }

    void animation_advanced(std::shared_ptr<isobus::VirtualTerminalServerManagedWorkingSet> working_set,
                            std::uint16_t object_id) override
    {
        const auto control_function = working_set->get_control_function();
        if (control_function)
        {
            vt_scene_renderer::mark_animation_advanced(control_function->get_address(), object_id);
            render_working_set(ui_active_working_set);
        }
    }

    // Select Active Working Set command (ISO 11783-6 F.64): the server has checked
    // it. The target may be a working set the operator can't select.
    bool activate_requested_working_set(std::shared_ptr<isobus::VirtualTerminalServerManagedWorkingSet> working_set) override
    {
        if (vt_scene_renderer::is_input_editor_open())
        {
            vt_scene_renderer::close_input_editor();
        }
        if (!activate_working_set_unchecked(working_set))
        {
            return false;
        }
        render_working_set(ui_active_working_set);
        return true;
    }

    // Runs the On Activate/Show/Hide/Deactivate macros of a working set that
    // becomes active or leaves the screen. This VT shows one working set at a
    // time, so no working set is ever inactive and visible: its Data and Soft
    // Key Masks never take part in VT On User-Layout Hide/Show (ISO 11783-6
    // 4.6.8 Table 3, H.20). That message covers only the Window Mask and Key
    // Group objects on the User-Layout screen (service_user_layout()).
    void notify_working_set_visibility(
        const std::shared_ptr<isobus::VirtualTerminalServerManagedWorkingSet> &working_set,
        bool visible)
    {
        if (!working_set || !working_set->get_control_function() || !working_set->get_working_set_object())
        {
            return;
        }

        const auto working_set_object = std::static_pointer_cast<isobus::WorkingSet>(working_set->get_working_set_object());
        const auto data_mask = working_set->get_object_by_id(working_set_object->get_active_mask());
        std::uint16_t soft_key_mask_id = isobus::NULL_OBJECT_ID;
        if (data_mask && (data_mask->get_object_type() == isobus::VirtualTerminalObjectType::DataMask))
        {
            soft_key_mask_id = std::static_pointer_cast<isobus::DataMask>(data_mask)->get_soft_key_mask();
        }
        else if (data_mask && (data_mask->get_object_type() == isobus::VirtualTerminalObjectType::AlarmMask))
        {
            soft_key_mask_id = std::static_pointer_cast<isobus::AlarmMask>(data_mask)->get_soft_key_mask();
        }
        const auto soft_key_mask = working_set->get_object_by_id(soft_key_mask_id);

        if (visible)
        {
            process_macro(working_set_object, isobus::EventID::OnActivate, isobus::VirtualTerminalObjectType::WorkingSet, working_set);
        }
        const auto event = visible ? isobus::EventID::OnShow : isobus::EventID::OnHide;
        if (data_mask)
        {
            process_macro(data_mask, event, data_mask->get_object_type(), working_set);
        }
        if (soft_key_mask)
        {
            process_macro(soft_key_mask, event, isobus::VirtualTerminalObjectType::SoftKeyMask, working_set);
        }
        if (!visible)
        {
            process_macro(working_set_object, isobus::EventID::OnDeactivate, isobus::VirtualTerminalObjectType::WorkingSet, working_set);
        }
    }

    std::shared_ptr<isobus::VirtualTerminalServerManagedWorkingSet> ui_active_working_set;
    std::shared_ptr<isobus::ControlFunction> control_audio_owner; ///< Working set master whose Control Audio Signal plays
    mutable std::recursive_mutex working_set_list_mutex; ///< Taken around update() and by every reader of the working set list outside it

public:
    bool get_is_enough_memory(std::uint32_t requested_memory) const override
    {
        // From VT version 4 Memory Required includes the canvases of the pool's
        // Graphics Context objects (ISO 11783-6 D.2), so both memories count.
        // Nothing is reserved here (C.2.2 a); reserve_object_pool_memory()
        // reserves the canvases when the pool is parsed.
        const std::uint64_t available = static_cast<std::uint64_t>(object_pool_store::available_bytes()) +
                                        vt_graphics_context::free_bytes();
        const bool enough_memory = requested_memory <= available;
        if (enough_memory && (requested_memory > 0))
        {
            begin_object_pool_progress(requested_memory);
        }
        return enough_memory;
    }

    // Get Window Mask Data (D.13): the colours the User-Layout screen is drawn with.
    std::uint8_t get_user_layout_datamask_bg_color() const override
    {
        return user_layout::DATA_MASK_BACKGROUND_COLOUR;
    }

    std::uint8_t get_user_layout_softkeymask_bg_color() const override
    {
        return user_layout::KEY_CELL_BACKGROUND_COLOUR;
    }

    // While the VT shows its User-Layout Data Mask, Select Input Object fails
    // (ISO 11783-6 4.7.13 a) and no working set becomes active by itself.
    bool get_is_user_layout_shown() const override
    {
        return user_layout::is_open();
    }

    VTVersion get_version() const override
    {
        switch (vt_scene_renderer::running_vt_version())
        {
            case 2:
                return VTVersion::Version2OrOlder;
            case 3:
                return VTVersion::Version3;
            case 5:
                return VTVersion::Version5;
            case 6:
                return VTVersion::Version6;
            case 7:
                return VTVersion::Version7;
            default:
                return VTVersion::Version4;
        }
    }

    // ISO 11783-6 4.5.3: 12 physical soft key places (2x6 on the touch screen);
    // a mask with more keys is paged, and two of the places become the
    // navigation soft keys. From VT version 4 a soft key mask holds 64
    // virtual soft keys.
    std::uint8_t get_number_of_navigation_soft_keys() const override
    {
        // Reserved (FF) up to VT version 3 (ISO 11783-6 D.5).
        return (vt_scene_renderer::running_vt_version() <= 3) ? 0xFF : 2;
    }

    std::uint8_t get_soft_key_descriptor_x_pixel_width() const override
    {
        return configured_soft_key_size();
    }

    std::uint8_t get_soft_key_descriptor_y_pixel_height() const override
    {
        return configured_soft_key_size();
    }

    std::uint8_t get_number_of_possible_virtual_soft_keys_in_soft_key_mask() const override
    {
        return 64;
    }

    std::uint8_t get_number_of_physical_soft_keys() const override
    {
        return 12;
    }

    std::uint16_t get_data_mask_area_size_x_pixels() const override
    {
        return configured_data_mask_size();
    }

    std::uint16_t get_data_mask_area_size_y_pixels() const override
    {
        return configured_data_mask_size();
    }

    void suspend_working_set(std::shared_ptr<isobus::VirtualTerminalServerManagedWorkingSet> working_set,
                             std::uint8_t error_codes,
                             std::uint16_t parent_of_faulting_object,
                             std::uint16_t faulting_object,
                             std::uint8_t object_pool_error_codes) override
    {
        const std::uint64_t name = client_name(working_set);
        const auto control_function = working_set ? working_set->get_control_function() : nullptr;
        const unsigned address = control_function ? control_function->get_address() : isobus::NULL_CAN_ADDRESS;
        // Called after object_pool_parse_finished() for a pool rejected at End of
        // Object Pool, otherwise after a shown mask had a missing object
        const bool at_end_of_object_pool = (rejected_pool_working_set == working_set);
        const bool by_load_version = at_end_of_object_pool && rejected_by_load_version;
        rejected_pool_working_set.reset();
        rejected_by_load_version = false;
        ESP_LOGW(TAG, "Suspending faulty working set 0x%016llx: error 0x%02X, object %u (parent %u), pool error 0x%02X",
                 static_cast<unsigned long long>(name),
                 error_codes,
                 faulting_object,
                 parent_of_faulting_object,
                 object_pool_error_codes);
        const ui_text::Text reason = suspension_reason(address,
                                                       name,
                                                       at_end_of_object_pool,
                                                       by_load_version,
                                                       error_codes,
                                                       parent_of_faulting_object,
                                                       faulting_object,
                                                       object_pool_error_codes);
        // Until the working set has a valid pool again or leaves the bus
        vt_scene_renderer::set_working_set_suspension(name, reason);
        if (ui_active_working_set && (ui_active_working_set == working_set))
        {
            // Its masks are gone: back to the status screen, which shows the alarm
            vt_scene_renderer::close_input_editor();
            deactivate_working_set(name);
            vt_scene_renderer::clear();
        }
        vt_view::set_status(ui_text::Id::StatusWorkingSetSuspended);
        show_alert_on_top(reason, ui_active_working_set);
    }

    SupportedWideCharsErrorCode get_supported_wide_chars(std::uint8_t code_plane,
                                                           std::uint16_t first_in_inquiry,
                                                           std::uint16_t last_in_inquiry,
                                                           std::uint8_t &number_of_ranges,
                                                           std::vector<std::uint8_t> &wide_char_ranges) override
    {
        // The code points of plane 0 that the embedded Roboto Mono (and the Roboto
        // subset for proportional fonts) draws, generated from the font's cmap
        // without the C0/C1 control ranges. U+037E is drawn as its canonical
        // equivalent ';' (vt_font).
        struct Range
        {
            std::uint16_t first;
            std::uint16_t last;
        };
        static constexpr Range FONT_RANGES[] = {
            {0x0020, 0x007E}, {0x00A0, 0x017F}, {0x0192, 0x0192}, {0x01A0, 0x01A1}, {0x01AF, 0x01B0}, {0x01F0, 0x01F0}, {0x01FA, 0x01FF}, {0x0218, 0x021B}, {0x0237, 0x0237}, {0x0259, 0x0259}, {0x02BC, 0x02BC}, {0x02C6, 0x02C7}, {0x02C9, 0x02C9}, {0x02D8, 0x02DD}, {0x02F3, 0x02F3}, {0x0300, 0x0301}, {0x0303, 0x0303}, {0x0309, 0x0309}, {0x030F, 0x030F}, {0x0323, 0x0323}, {0x037E, 0x037E}, {0x0384, 0x038A}, {0x038C, 0x038C}, {0x038E, 0x03A1}, {0x03A3, 0x03CE}, {0x03D1, 0x03D2}, {0x03D6, 0x03D6}, {0x0400, 0x0486}, {0x0488, 0x0513}, {0x1E00, 0x1E01}, {0x1E3E, 0x1E3F}, {0x1E80, 0x1E85}, {0x1EA0, 0x1EF9}, {0x1F4D, 0x1F4D}, {0x2000, 0x200B}, {0x2013, 0x2015}, {0x2017, 0x201E}, {0x2020, 0x2022}, {0x2025, 0x2026}, {0x2030, 0x2030}, {0x2032, 0x2033}, {0x2039, 0x203A}, {0x203C, 0x203C}, {0x2044, 0x2044}, {0x2074, 0x2074}, {0x207F, 0x207F}, {0x20A3, 0x20A4}, {0x20A7, 0x20A7}, {0x20AB, 0x20AC}, {0x2105, 0x2105}, {0x2113, 0x2113}, {0x2116, 0x2116}, {0x2122, 0x2122}, {0x2126, 0x2126}, {0x212E, 0x212E}, {0x215B, 0x215E}, {0x2202, 0x2202}, {0x2206, 0x2206}, {0x220F, 0x220F}, {0x2211, 0x2212}, {0x2215, 0x2215}, {0x221A, 0x221A}, {0x221E, 0x221E}, {0x222B, 0x222B}, {0x2248, 0x2248}, {0x2260, 0x2260}, {0x2264, 0x2265}, {0x25CA, 0x25CA}, {0xF6C3, 0xF6C3}, {0xFEFF, 0xFEFF}, {0xFFFC, 0xFFFD}
        };

        number_of_ranges = 0;
        wide_char_ranges.clear();
        if (code_plane != 0)
        {
            return SupportedWideCharsErrorCode::ErrorInCodePlane;
        }
        for (const auto &range : FONT_RANGES)
        {
            const std::uint16_t first = std::max(range.first, first_in_inquiry);
            const std::uint16_t last = std::min(range.last, last_in_inquiry);
            if ((first > last) || (number_of_ranges == 0xFF))
            {
                continue;
            }
            wide_char_ranges.push_back(static_cast<std::uint8_t>(first & 0xFF));
            wide_char_ranges.push_back(static_cast<std::uint8_t>(first >> 8));
            wide_char_ranges.push_back(static_cast<std::uint8_t>(last & 0xFF));
            wide_char_ranges.push_back(static_cast<std::uint8_t>(last >> 8));
            ++number_of_ranges;
        }
        return static_cast<SupportedWideCharsErrorCode>(0);
    }

    std::vector<std::array<std::uint8_t, 7>> get_versions(isobus::NAME client) override
    {
        return object_pool_store::list_versions(client.get_full_name());
    }

    // Asked only from VT version 5 on; the server ignores the Extended Version commands before
    std::vector<std::array<std::uint8_t, 32>> get_extended_versions(isobus::NAME client) override
    {
        return object_pool_store::list_extended_versions(client.get_full_name());
    }

    void handle_unexpected_working_set_shutdown(std::shared_ptr<isobus::VirtualTerminalServerManagedWorkingSet> working_set,
                                                UnexpectedShutdownReason reason) override
    {
        ESP_LOGW(TAG, "Working set 0x%016llx shut down unexpectedly (reason %u)",
                 static_cast<unsigned long long>(client_name(working_set)),
                 static_cast<unsigned>(reason));
        // A working set that comes back loads or transfers its pool again
        vt_graphics_context::release_working_set(working_set);
        if (ui_active_working_set == working_set)
        {
            vt_scene_renderer::close_input_editor();
            deactivate_working_set(client_name(working_set));
            vt_scene_renderer::clear();
        }
        // A lost or restarted working set is no protocol error: no suspension
        // alarm and no red tile, just the reason in the status line
        vt_view::set_status(reason == UnexpectedShutdownReason::MaintenanceTimeout ?
                              ui_text::Id::StatusWorkingSetTimedOut :
                              ui_text::Id::StatusWorkingSetRestarted);
    }

    // Get Text Font Data (D.7): all styles, inverted and flashing included
    std::uint8_t get_supported_font_styles_bitfield() const override
    {
        return 0xFF;
    }

    std::vector<std::uint8_t> get_supported_objects() const override
    {
        using Type = isobus::VirtualTerminalObjectType;
        // What VT version 4 defines, and below what versions 5 and 6 add. AUX Type 1 objects
        // are parsed but never listed (ISO 11783-6, Get Supported Objects response).
        std::vector<std::uint8_t> types = {
            static_cast<std::uint8_t>(Type::WorkingSet),
            static_cast<std::uint8_t>(Type::DataMask),
            static_cast<std::uint8_t>(Type::AlarmMask),
            static_cast<std::uint8_t>(Type::Container),
            static_cast<std::uint8_t>(Type::SoftKeyMask),
            static_cast<std::uint8_t>(Type::Key),
            static_cast<std::uint8_t>(Type::Button),
            static_cast<std::uint8_t>(Type::InputBoolean),
            static_cast<std::uint8_t>(Type::InputString),
            static_cast<std::uint8_t>(Type::InputNumber),
            static_cast<std::uint8_t>(Type::InputList),
            static_cast<std::uint8_t>(Type::OutputString),
            static_cast<std::uint8_t>(Type::OutputNumber),
            static_cast<std::uint8_t>(Type::OutputLine),
            static_cast<std::uint8_t>(Type::OutputRectangle),
            static_cast<std::uint8_t>(Type::OutputEllipse),
            static_cast<std::uint8_t>(Type::OutputPolygon),
            static_cast<std::uint8_t>(Type::OutputMeter),
            static_cast<std::uint8_t>(Type::OutputLinearBarGraph),
            static_cast<std::uint8_t>(Type::OutputArchedBarGraph),
            static_cast<std::uint8_t>(Type::PictureGraphic),
            static_cast<std::uint8_t>(Type::NumberVariable),
            static_cast<std::uint8_t>(Type::StringVariable),
            static_cast<std::uint8_t>(Type::FontAttributes),
            static_cast<std::uint8_t>(Type::LineAttributes),
            static_cast<std::uint8_t>(Type::FillAttributes),
            static_cast<std::uint8_t>(Type::InputAttributes),
            static_cast<std::uint8_t>(Type::ObjectPointer),
            static_cast<std::uint8_t>(Type::Macro),
            static_cast<std::uint8_t>(Type::AuxiliaryFunctionType2),
            static_cast<std::uint8_t>(Type::AuxiliaryInputType2),
            static_cast<std::uint8_t>(Type::AuxiliaryControlDesignatorType2),
            static_cast<std::uint8_t>(Type::WindowMask),
            static_cast<std::uint8_t>(Type::KeyGroup),
            static_cast<std::uint8_t>(Type::GraphicsContext),
            static_cast<std::uint8_t>(Type::OutputList),
            static_cast<std::uint8_t>(Type::ExtendedInputAttributes),
            static_cast<std::uint8_t>(Type::ColourMap),
            static_cast<std::uint8_t>(Type::ObjectLabelRefrenceList),
        };
        // In ascending order
        if (vt_scene_renderer::running_vt_version() >= 5)
        {
            types.push_back(static_cast<std::uint8_t>(Type::ExternalObjectDefinition));
            types.push_back(static_cast<std::uint8_t>(Type::ExternalReferenceNAME));
            types.push_back(static_cast<std::uint8_t>(Type::ExternalObjectPointer));
            types.push_back(static_cast<std::uint8_t>(Type::Animation));
        }
        if (vt_scene_renderer::running_vt_version() >= 6)
        {
            types.push_back(static_cast<std::uint8_t>(Type::ColourPalette));
            types.push_back(static_cast<std::uint8_t>(Type::GraphicData));
            types.push_back(static_cast<std::uint8_t>(Type::WorkingSetSpecialControls));
            types.push_back(static_cast<std::uint8_t>(Type::ScaledGraphic));
        }
        return types;
    }

    std::vector<std::uint8_t> load_version(const std::vector<std::uint8_t> &version_label, isobus::NAME client) override
    {
        // Remembered until the parse result, so a rejection names Load Version
        auto pool = object_pool_store::load(client.get_full_name(), version_label);
        if (pool.empty())
        {
            loading_version_clients.erase(client.get_full_name()); // Nothing to parse
        }
        else
        {
            loading_version_clients.insert(client.get_full_name());
        }
        return pool;
    }

    bool save_version(const std::vector<std::uint8_t> &object_pool,
                      const std::vector<std::uint8_t> &version_label,
                      isobus::NAME client) override
    {
        return object_pool_store::save(client.get_full_name(), version_label, object_pool);
    }

    bool delete_version(const std::vector<std::uint8_t> &version_label, isobus::NAME client) override
    {
        return object_pool_store::erase(client.get_full_name(), version_label);
    }

    bool delete_all_versions(std::uint8_t version_label_length, isobus::NAME client) override
    {
        return object_pool_store::erase_all(client.get_full_name(), version_label_length);
    }

    bool delete_object_pool(isobus::NAME client) override
    {
        ESP_LOGI(TAG, "Deactivating volatile object pool for 0x%016llx",
                 static_cast<unsigned long long>(client.get_full_name()));
        const std::int64_t started = esp_timer_get_time();
        // The server deletes the objects right after this, under the object
        // tree lock the frame being drawn holds
        vt_scene_renderer::abort_frame();
        expected_object_pool_bytes = 0;
        vt_view::set_object_pool_download_progress(false, 0);
        vt_scene_renderer::clear();
        {
            std::lock_guard<std::mutex> lock(deleted_pool_mutex);
            deleted_pool_clients.insert(client.get_full_name());
        }
        // The deleted pool is no longer the active working set: the VT status
        // reports FF again, and a new selectable pool becomes active by itself.
        if (deactivate_working_set(client.get_full_name()))
        {
            vt_scene_renderer::close_input_editor();
            send_status_now();
        }
        ESP_LOGI(TAG, "Delete Object Pool handled in %lld ms",
                 static_cast<long long>((esp_timer_get_time() - started) / 1000));
        return true;
    }

    void transferred_object_pool_parse_start(std::shared_ptr<isobus::VirtualTerminalServerManagedWorkingSet> &working_set) const override
    {
        vt_scene_renderer::request_full_redraw();
        finish_object_pool_progress();
        vt_view::set_status(ui_text::Id::StatusParsingPool);
        vt_view::on_object_pool_loaded(client_name(working_set), 0);
    }

    void object_pool_deleted(std::shared_ptr<isobus::VirtualTerminalServerManagedWorkingSet> working_set) override
    {
        vt_graphics_context::release_working_set(working_set);
        if (ui_active_working_set && (ui_active_working_set != working_set))
        {
            // The working set in front stays, without external objects of the deleted pool
            vt_scene_renderer::request_full_redraw();
            render_working_set(ui_active_working_set);
        }
    }

    // Before the End of Object Pool or Load Version response (CAN update thread):
    // all canvases of the pool or none. Without them the server deletes the pool
    // and reports that the VT ran out of memory (ISO 11783-6 C.2.5, C.2.6, E.7).
    bool reserve_object_pool_memory(std::shared_ptr<isobus::VirtualTerminalServerManagedWorkingSet> working_set) override
    {
        const bool reserved = vt_graphic_cache::fits_in_memory(working_set) &&
                              vt_graphics_context::reserve_canvases(working_set);
        if (!reserved)
        {
            out_of_memory_working_set = working_set;
        }
        return reserved;
    }

    void object_pool_parse_finished(std::shared_ptr<isobus::VirtualTerminalServerManagedWorkingSet> working_set,
                                    bool success) override
    {
        // Canvases of replaced Graphics Context objects go; the new ones were
        // filled with their background colour before the response (ISO 11783-6 B.18)
        vt_graphics_context::on_object_pool_changed(working_set);
        const bool out_of_memory = (out_of_memory_working_set == working_set);
        out_of_memory_working_set.reset();
        const bool from_load_version = (loading_version_clients.erase(client_name(working_set)) > 0);
        if (success)
        {
            {
                std::lock_guard<std::mutex> lock(deleted_pool_mutex);
                deleted_pool_clients.erase(client_name(working_set));
            }
            vt_scene_renderer::set_working_set_suspension(client_name(working_set), ui_text::Text());
            // A pool (transferred or loaded) can start with an alarm mask as its
            // active mask. It comes to the front like one set by Change Active
            // Mask (ISO 11783-6 4.6.14), also for a working set that is not
            // selectable and so never becomes active by itself.
            const auto working_set_object = working_set->get_working_set_object();
            if (working_set_object &&
                (working_set_object->get_object_type() == isobus::VirtualTerminalObjectType::WorkingSet) &&
                show_alarm_mask(working_set, std::static_pointer_cast<isobus::WorkingSet>(working_set_object)->get_active_mask()))
            {
                vt_scene_renderer::close_menu();
                render_working_set(working_set);
            }
            // The upstream server only records a parsed, selectable working set
            // as active and raises no repaint. The repaint listener brings it to
            // the front (when nothing else is shown) and sends the language.
            get_on_repaint_event_dispatcher().call(working_set);
            return;
        }
        // ISO 11783-6: the operator has to see that the pool was rejected; the
        // progress bar must not stay up as if loading continued.
        const std::uint16_t faulting_object = working_set->get_object_pool_faulting_object_id();
        expected_object_pool_bytes = 0;
        vt_view::set_object_pool_download_progress(false, 0);
        if (out_of_memory)
        {
            // Transferred or loaded: the pool was deleted, and suspend_working_set()
            // follows with "VT out of memory"
            ESP_LOGE(TAG, "Object pool of 0x%016llx rejected and deleted: VT out of memory for its Graphics Context canvases",
                     static_cast<unsigned long long>(client_name(working_set)));
            vt_view::set_status(ui_text::Id::StatusPoolOutOfMemory);
            rejected_pool_working_set = working_set;
            rejected_by_load_version = from_load_version;
            return;
        }
        ESP_LOGE(TAG, "Object pool of 0x%016llx rejected: error 0x%02X, object %u",
                 static_cast<unsigned long long>(client_name(working_set)),
                 static_cast<unsigned>(OBJECT_POOL_ANY_OTHER_ERROR),
                 static_cast<unsigned>(faulting_object));
        const ui_text::Text message = [faulting_object]() {
            return ui_text::format(ui_text::Id::StatusPoolFaulty,
                                   static_cast<unsigned>(OBJECT_POOL_ANY_OTHER_ERROR),
                                   static_cast<unsigned>(faulting_object));
        };
        vt_view::set_status(message);
        if (working_set->get_was_object_pool_loaded_from_non_volatile_memory())
        {
            // Load Version: no suspension follows
            show_alert_on_top(message, ui_active_working_set);
        }
        else
        {
            // The End of Object Pool response reported the error and the pool was
            // deleted; suspend_working_set() follows with the alarm and its reason
            rejected_pool_working_set = working_set;
        }
    }

private:
    std::shared_ptr<isobus::VirtualTerminalServerManagedWorkingSet> rejected_pool_working_set; ///< Pool rejected at End of Object Pool, until suspend_working_set()
    bool rejected_by_load_version = false; ///< That pool came from Load Version, not an object pool transfer
    std::set<std::uint64_t> loading_version_clients; ///< Clients whose Load Version is being parsed (CAN thread only)
    std::shared_ptr<isobus::VirtualTerminalServerManagedWorkingSet> out_of_memory_working_set; ///< Pool whose canvases did not fit, until object_pool_parse_finished()
};

EspCanLogger stack_logger;
std::shared_ptr<isobus::InternalControlFunction> terminal_control_function;
std::shared_ptr<EspVirtualTerminalServer> terminal_server;
std::shared_ptr<isobus::InternalControlFunction> speed_control_function;
std::unique_ptr<isobus::SpeedMessagesInterface> speed_messages;
std::unique_ptr<isobus::DiagnosticProtocol> diagnostic_protocol;
bool vt_update_callback_registered = false;
std::mutex touch_mutex;
std::weak_ptr<isobus::VirtualTerminalServerManagedWorkingSet> rendered_working_set;
vt_scene_renderer::HitTarget pressed_target;
// Owner of the held Button or Key and of the object in the input editor; on
// the User-Layout screen these can differ from the rendered working set.
std::weak_ptr<isobus::VirtualTerminalServerManagedWorkingSet> pressed_working_set;
std::uint16_t touch_x = 0; // Where the finger is while a Button or Key is held
std::uint16_t touch_y = 0;
std::weak_ptr<isobus::VirtualTerminalServerManagedWorkingSet> editor_working_set;
std::uint32_t last_key_held_timestamp_ms = 0;
std::mutex render_request_mutex;
std::shared_ptr<isobus::VirtualTerminalServerManagedWorkingSet> pending_render_working_set;
std::vector<std::shared_ptr<isobus::VirtualTerminalServerManagedWorkingSet>> pending_render_working_sets;
std::vector<std::shared_ptr<isobus::VirtualTerminalServerManagedWorkingSet>> pending_auxiliary_working_sets;
std::shared_ptr<isobus::VirtualTerminalServerManagedWorkingSet> post_transition_render_working_set;
std::uint32_t post_transition_render_timestamp_ms = 0;
std::uint8_t post_transition_renders_remaining = 0;
TaskHandle_t working_set_render_task_handle = nullptr;
std::atomic<std::uint64_t> pending_working_set_selection{ 0 };
std::mutex inactive_machine_mutex;
std::vector<std::pair<std::uint64_t, std::uint8_t>> pending_inactive_machines;
std::uint32_t last_terminal_menu_refresh_ms = 0;
std::atomic_bool pending_menu_render{ false };
constexpr char TERMINAL_SETTINGS_NAMESPACE[] = "vt_settings";
// H.20 messages for the User-Layout screen; used on the CAN update thread only.
user_layout::VisibilityTracker user_layout_visibility;
std::vector<user_layout::VisibleObject> user_layout_last_visible;
std::uint32_t last_user_layout_service_ms = 0;
constexpr std::uint32_t USER_LAYOUT_SERVICE_INTERVAL_MS = 50;
constexpr std::uint32_t FIRST_POST_TRANSITION_RENDER_DELAY_MS = 100;
constexpr std::uint32_t SECOND_POST_TRANSITION_RENDER_DELAY_MS = 350;
constexpr std::uint32_t THIRD_POST_TRANSITION_RENDER_DELAY_MS = 900;
constexpr std::uint32_t RENDER_COALESCE_DELAY_MS = 20;
constexpr std::uint32_t RENDER_RETRY_DELAY_MS = 25;
constexpr std::uint32_t KEY_STILL_HELD_INTERVAL_MS = 200;
constexpr std::uint8_t SPEED_PROVIDER_PREFERRED_ADDRESS = 0x27;
constexpr std::int64_t GNSS_VELOCITY_TIMEOUT_MS = 2500;
constexpr std::uint32_t SPEED_STATUS_LOG_INTERVAL_MS = 5000;
constexpr std::uint64_t SPEED_DISTANCE_ROLLOVER_MM = 4211081216ULL;

std::uint64_t speed_distance_mm = 0;
std::uint32_t speed_last_update_ms = 0;
std::uint32_t speed_last_log_ms = 0;
bool speed_was_valid = false;

bool render_working_set(const std::shared_ptr<isobus::VirtualTerminalServerManagedWorkingSet> &working_set);

void schedule_post_transition_renders(
    const std::shared_ptr<isobus::VirtualTerminalServerManagedWorkingSet> &working_set)
{
    if (!working_set)
    {
        return;
    }
    std::lock_guard<std::mutex> lock(render_request_mutex);
    post_transition_render_working_set = working_set;
    post_transition_render_timestamp_ms = isobus::SystemTiming::get_timestamp_ms();
    post_transition_renders_remaining = 3;
}

void service_post_transition_renders()
{
    std::shared_ptr<isobus::VirtualTerminalServerManagedWorkingSet> working_set;
    {
        std::lock_guard<std::mutex> lock(render_request_mutex);
        if (!post_transition_render_working_set || (post_transition_renders_remaining == 0))
        {
            return;
        }
        const std::uint32_t delay = (post_transition_renders_remaining == 3) ?
                                      FIRST_POST_TRANSITION_RENDER_DELAY_MS :
                                    (post_transition_renders_remaining == 2) ?
                                      SECOND_POST_TRANSITION_RENDER_DELAY_MS :
                                      THIRD_POST_TRANSITION_RENDER_DELAY_MS;
        if (!isobus::SystemTiming::time_expired_ms(post_transition_render_timestamp_ms, delay))
        {
            return;
        }
        working_set = post_transition_render_working_set;
        --post_transition_renders_remaining;
        post_transition_render_timestamp_ms = isobus::SystemTiming::get_timestamp_ms();
        if (post_transition_renders_remaining == 0)
        {
            post_transition_render_working_set.reset();
        }
    }
    // Repeats the last partial update if there was one, instead of a full frame.
    vt_scene_renderer::request_repeat_last_update();
    render_working_set(working_set);
}

void load_terminal_settings()
{
    vt_scene_renderer::TerminalSettings settings;
    nvs_handle_t handle = 0;
    if (nvs_open(TERMINAL_SETTINGS_NAMESPACE, NVS_READONLY, &handle) == ESP_OK)
    {
        std::uint8_t value = 0;
        if ((nvs_get_u8(handle, "language", &value) == ESP_OK) &&
            (value < static_cast<std::uint8_t>(vt_scene_renderer::TerminalLanguage::Count)))
        {
            settings.language = static_cast<vt_scene_renderer::TerminalLanguage>(value);
        }
        if ((nvs_get_u8(handle, "date", &value) == ESP_OK) &&
            (value < static_cast<std::uint8_t>(vt_scene_renderer::TerminalDateFormat::Count)))
        {
            settings.date_format = static_cast<vt_scene_renderer::TerminalDateFormat>(value);
        }
        if (nvs_get_u8(handle, "time24", &value) == ESP_OK)
        {
            settings.twenty_four_hour = value != 0U;
        }
        if (nvs_get_u8(handle, "decimal", &value) == ESP_OK)
        {
            settings.decimal_comma = value != 0U;
        }
        std::array<std::uint8_t, static_cast<std::size_t>(vt_scene_renderer::UnitQuantity::Count)> units{};
        std::size_t units_size = units.size();
        if ((nvs_get_blob(handle, "units", units.data(), &units_size) == ESP_OK) && (units_size == units.size()))
        {
            for (std::size_t index = 0; index < units.size(); ++index)
            {
                if (units[index] < vt_scene_renderer::unit_system_count(static_cast<vt_scene_renderer::UnitQuantity>(index)))
                {
                    settings.units[index] = units[index];
                }
            }
        }
        else if (nvs_get_u8(handle, "metric", &value) == ESP_OK)
        {
            // Settings stored before the units could be set one by one
            settings.units.fill(value != 0U ? vt_scene_renderer::UNIT_METRIC : vt_scene_renderer::UNIT_IMPERIAL);
        }
        if ((nvs_get_u8(handle, "vt_num", &value) == ESP_OK) && (value >= 1U) && (value <= 32U))
        {
            settings.terminal_number = value;
        }
        std::uint16_t data_mask_size = 0;
        if ((nvs_get_u16(handle, "mask_size", &data_mask_size) == ESP_OK) &&
            mask_layout::is_data_mask_size(data_mask_size, board::LCD_HEIGHT))
        {
            settings.data_mask_size = data_mask_size;
        }
        if ((nvs_get_u8(handle, "softkey_size", &value) == ESP_OK) &&
            (value < static_cast<std::uint8_t>(mask_layout::SoftKeySize::Count)))
        {
            settings.soft_key_size = static_cast<mask_layout::SoftKeySize>(value);
        }
        if (nvs_get_u8(handle, "unscaled", &value) == ESP_OK)
        {
            settings.unscaled_mask = value != 0U;
        }
        if ((nvs_get_u8(handle, "ctrl_vol", &value) == ESP_OK) && (value <= 100U))
        {
            settings.control_volume = value;
        }
        if ((nvs_get_u8(handle, "alarm_vol", &value) == ESP_OK) && (value <= 100U))
        {
            settings.alarm_volume = value;
        }
        if (nvs_get_u8(handle, "audio_mute", &value) == ESP_OK)
        {
            settings.audio_muted = value != 0U;
        }
        if (nvs_get_u8(handle, "vt_version", &value) == ESP_OK)
        {
            if ((value >= vt_scene_renderer::FIRST_VT_VERSION) && (value <= vt_scene_renderer::LAST_VT_VERSION))
            {
                settings.vt_version = value;
            }
        }
        else
        {
            const bool aux_o = (nvs_get_u8(handle, "aux_o", &value) == ESP_OK) && (value != 0U);
            const bool vt6 = (nvs_get_u8(handle, "vt6", &value) == ESP_OK) && (value != 0U);
            settings.vt_version = vt_scene_renderer::vt_version_from_old_settings(aux_o, vt6);
        }
        if (nvs_get_u8(handle, "diagnostics", &value) == ESP_OK)
        {
            settings.show_diagnostics = value != 0U;
        }
        if ((nvs_get_u8(handle, "key_light", &value) == ESP_OK) && (value <= 100U))
        {
            settings.key_light = value;
        }
        if ((nvs_get_u8(handle, "strip_light", &value) == ESP_OK) && (value <= 100U))
        {
            settings.strip_light = value;
        }
        nvs_close(handle);
    }
    vt_scene_renderer::set_terminal_settings(settings);
}

bool save_terminal_settings()
{
    const auto settings = vt_scene_renderer::get_terminal_settings();
    nvs_handle_t handle = 0;
    if (nvs_open(TERMINAL_SETTINGS_NAMESPACE, NVS_READWRITE, &handle) != ESP_OK)
    {
        return false;
    }
    esp_err_t result = nvs_set_u8(handle, "language", static_cast<std::uint8_t>(settings.language));
    if (result == ESP_OK)
    {
        result = nvs_set_u8(handle, "date", static_cast<std::uint8_t>(settings.date_format));
    }
    if (result == ESP_OK)
    {
        result = nvs_set_u8(handle, "time24", settings.twenty_four_hour ? 1U : 0U);
    }
    if (result == ESP_OK)
    {
        result = nvs_set_u8(handle, "decimal", settings.decimal_comma ? 1U : 0U);
    }
    if (result == ESP_OK)
    {
        result = nvs_set_blob(handle, "units", settings.units.data(), settings.units.size());
    }
    if (result == ESP_OK)
    {
        result = nvs_set_u8(handle, "vt_num", settings.terminal_number);
    }
    if (result == ESP_OK)
    {
        result = nvs_set_u16(handle, "mask_size", settings.data_mask_size);
    }
    if (result == ESP_OK)
    {
        result = nvs_set_u8(handle, "softkey_size", static_cast<std::uint8_t>(settings.soft_key_size));
    }
    if (result == ESP_OK)
    {
        result = nvs_set_u8(handle, "unscaled", settings.unscaled_mask ? 1U : 0U);
    }
    if (result == ESP_OK)
    {
        result = nvs_set_u8(handle, "ctrl_vol", settings.control_volume);
    }
    if (result == ESP_OK)
    {
        result = nvs_set_u8(handle, "alarm_vol", settings.alarm_volume);
    }
    if (result == ESP_OK)
    {
        result = nvs_set_u8(handle, "audio_mute", settings.audio_muted ? 1U : 0U);
    }
    if (result == ESP_OK)
    {
        result = nvs_set_u8(handle, "vt_version", settings.vt_version);
    }
    if (result == ESP_OK)
    {
        result = nvs_set_u8(handle, "diagnostics", settings.show_diagnostics ? 1U : 0U);
    }
    if (result == ESP_OK)
    {
        result = nvs_set_u8(handle, "key_light", settings.key_light);
    }
    if (result == ESP_OK)
    {
        result = nvs_set_u8(handle, "strip_light", settings.strip_light);
    }
    if (result == ESP_OK)
    {
        result = nvs_commit(handle);
    }
    nvs_close(handle);
    return result == ESP_OK;
}

void begin_object_pool_progress(std::uint32_t expected_bytes)
{
    expected_object_pool_bytes = expected_bytes;
    last_object_pool_percent = 0;
    last_object_pool_progress_timestamp_ms = 0;
    last_object_pool_activity_ms = isobus::SystemTiming::get_timestamp_ms();
    vt_view::set_object_pool_download_progress(true, 0);
}

void finish_object_pool_progress()
{
    expected_object_pool_bytes = 0;
    last_object_pool_percent = 100;
    vt_view::set_object_pool_download_progress(true, 100);
}

void update_object_pool_progress()
{
    if (expected_object_pool_bytes == 0)
    {
        return;
    }

    const std::uint32_t now = isobus::SystemTiming::get_timestamp_ms();
    if (!isobus::SystemTiming::time_expired_ms(last_object_pool_progress_timestamp_ms, OBJECT_POOL_PROGRESS_UPDATE_MS))
    {
        return;
    }
    last_object_pool_progress_timestamp_ms = now;

    // A running TP/ETP transfer of an Object Pool Transfer message counts as
    // activity, so a long single transfer does not look like a stall.
    bool transfer_session_active = false;
    float session_percent = 0.0F;
    for (const auto &session : isobus::CANNetworkManager::CANNetwork.get_active_transport_protocol_sessions(0))
    {
        if ((session->get_direction() == isobus::TransportProtocolSessionBase::Direction::Receive) &&
            (session->get_parameter_group_number() == static_cast<std::uint32_t>(isobus::CANLibParameterGroupNumber::ECUtoVirtualTerminal)) &&
            (session->get_data().size() >= 1) &&
            (session->get_data().get_byte(0) == 0x11))
        {
            transfer_session_active = true;
            last_object_pool_activity_ms = now;
            // Get Memory's Memory Required also counts the Graphics Context
            // canvases (ISO 11783-6 D.2), so the transfer itself is the better
            // measure while it runs
            session_percent = session->get_percentage_bytes_transferred();
            break;
        }
    }

    if (terminal_server)
    {
        const auto percent = static_cast<std::uint8_t>(
            std::min(99.0F, std::max(terminal_server->object_pool_load_percent(), session_percent)));
        if (percent != last_object_pool_percent)
        {
            last_object_pool_percent = percent;
            last_object_pool_activity_ms = now;
            vt_view::set_object_pool_download_progress(true, percent);
        }
    }

    if (!transfer_session_active &&
        isobus::SystemTiming::time_expired_ms(last_object_pool_activity_ms, OBJECT_POOL_STALL_TIMEOUT_MS))
    {
        // Get Memory without a following transfer is only a memory check. A
        // transfer that stopped without End of Object Pool was aborted.
        const bool transfer_started = (last_object_pool_percent > 0);
        expected_object_pool_bytes = 0;
        vt_view::set_object_pool_download_progress(false, 0);
        if (transfer_started)
        {
            ESP_LOGE(TAG, "Object pool transfer aborted: no data for %lu ms before End of Object Pool",
                     static_cast<unsigned long>(OBJECT_POOL_STALL_TIMEOUT_MS));
            vt_view::set_status(ui_text::Id::StatusPoolTransferAborted);
            vt_view::show_alert(ui_text::text(ui_text::Id::StatusPoolTransferAborted));
        }
    }
}

// Removes the working set masks from the screen and drops pending renders of it.
void clear_working_set_display()
{
    {
        std::lock_guard<std::mutex> lock(render_request_mutex);
        pending_render_working_set.reset();
        pending_render_working_sets.clear();
        post_transition_render_working_set.reset();
        post_transition_renders_remaining = 0;
    }
    rendered_working_set.reset();
    vt_scene_renderer::close_menu();
    vt_view::set_object_pool_download_progress(false, 0);
    if (user_layout::is_open())
    {
        // The User-Layout screen stays; the lost working set's cells are blanked.
        render_working_set(nullptr);
        return;
    }
    vt_scene_renderer::clear();
}

} // namespace
namespace isovt
{
void service_pointing_still_held();
void check_key_press(bool moved, std::uint16_t x, std::uint16_t y);
bool service_wifi_scan();
void open_input_by_command(const std::shared_ptr<isobus::VirtualTerminalServerManagedWorkingSet> &working_set,
                           std::uint16_t object_id);
void refresh_open_list_editor(const std::shared_ptr<isobus::VirtualTerminalServerManagedWorkingSet> &working_set);
}
namespace
{

void service_key_still_held()
{
    if (!terminal_server)
    {
        return;
    }
    isovt::service_pointing_still_held();
    isovt::check_key_press(false, 0, 0);

    vt_scene_renderer::HitTarget target;
    std::shared_ptr<isobus::VirtualTerminalServerManagedWorkingSet> working_set;
    {
        std::lock_guard<std::mutex> lock(touch_mutex);
        if ((pressed_target.kind != vt_scene_renderer::HitKind::Button) &&
            (pressed_target.kind != vt_scene_renderer::HitKind::SoftKey))
        {
            return;
        }
        if (!isobus::SystemTiming::time_expired_ms(last_key_held_timestamp_ms,
                                                   KEY_STILL_HELD_INTERVAL_MS))
        {
            return;
        }
        target = pressed_target;
        working_set = pressed_working_set.lock();
        last_key_held_timestamp_ms = isobus::SystemTiming::get_timestamp_ms();
    }

    if (!working_set || !working_set->get_control_function())
    {
        return;
    }

    if (target.kind == vt_scene_renderer::HitKind::Button)
    {
        terminal_server->send_button_activation_message(
            isobus::VirtualTerminalBase::KeyActivationCode::ButtonStillHeld,
            target.object_id,
            target.parent_id,
            target.key_code,
            working_set->get_control_function());
    }
    else
    {
        terminal_server->send_soft_key_activation_message(
            isobus::VirtualTerminalBase::KeyActivationCode::ButtonStillHeld,
            target.object_id,
            target.parent_id,
            target.key_code,
            working_set->get_control_function());
    }
}


#if CONFIG_ISOVT_BOARD_GUITION_JC8012P4A1C
constexpr char BOARD_MODEL[] = "JC8012P4A1C";
#elif CONFIG_ISOVT_BOARD_WAVESHARE_ESP32S3_TOUCH_LCD_5
constexpr char BOARD_MODEL[] = "ESP32-S3-Touch-LCD-5";
#else
constexpr char BOARD_MODEL[] = "ESP32-S3-Touch-LCD-7B";
#endif

// UT 1 is VT version 2, UT 2 is VT version 3 to 6, UT 3 is VT version 7 (AEF 010 RIG 2, 4.4.2).
// VT version 7 is experimental, as its edition of ISO 11783-6 is not published yet: version 6 with the few
// differences known so far.
std::uint8_t universal_terminal_generation()
{
    const std::uint8_t version = vt_scene_renderer::running_vt_version();
    return (version <= 2) ? 1 : ((version <= 6) ? 2 : 3);
}

// ISO 11783-12 Product Identification fields are shorter than 50 characters,
// and '*' separates the fields. The vendored setter silently keeps an empty
// brand for a longer name, so a wrong menuconfig value stops the build instead.
constexpr bool contains_field_delimiter(const char *text)
{
    for (; *text != '\0'; ++text)
    {
        if (*text == '*')
        {
            return true;
        }
    }
    return false;
}
static_assert(sizeof(CONFIG_ISOVT_ECU_MANUFACTURER_NAME) - 1U < 50U,
              "ISOVT_ECU_MANUFACTURER_NAME must be shorter than 50 characters (ISO 11783-12)");
static_assert(!contains_field_delimiter(CONFIG_ISOVT_ECU_MANUFACTURER_NAME),
              "ISOVT_ECU_MANUFACTURER_NAME must not contain '*', the ISO 11783-12 field delimiter");

void start_diagnostic_protocol()
{
    using ECUIdentificationFields = isobus::DiagnosticProtocol::ECUIdentificationFields;

    std::uint8_t mac[6] = {};
    esp_read_mac(mac, ESP_MAC_BASE);
    char serial_number[13] = {};
    snprintf(serial_number, sizeof(serial_number), "%02X%02X%02X%02X%02X%02X",
             mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    const esp_app_desc_t *application = esp_app_get_description();
    const std::string software_version = std::string("espVT ") + application->version;

    diagnostic_protocol = std::make_unique<isobus::DiagnosticProtocol>(terminal_control_function);
    // Product identification code and brand together must be unique (ISO 11783-12 A.14).
    diagnostic_protocol->set_product_identification_code(serial_number);
    diagnostic_protocol->set_product_identification_brand(CONFIG_ISOVT_PRODUCT_BRAND);
    diagnostic_protocol->set_product_identification_model(std::string("espVT ") + BOARD_MODEL);
    diagnostic_protocol->set_software_id_field(0, software_version);
    // A field the stack rejects goes out empty: say so (AEF MinCF-1343)
    const auto set_ecu_id = [](ECUIdentificationFields field, const char *name, const std::string &value) {
        if (!diagnostic_protocol->set_ecu_id_field(field, value))
        {
            ESP_LOGW(TAG, "ECU Identification: %s \"%s\" rejected, sent empty", name, value.c_str());
        }
    };
    set_ecu_id(ECUIdentificationFields::PartNumber, "part number", BOARD_MODEL);
    set_ecu_id(ECUIdentificationFields::SerialNumber, "serial number", serial_number);
    set_ecu_id(ECUIdentificationFields::Location, "location", "Cab");
    set_ecu_id(ECUIdentificationFields::Type, "type", "Virtual Terminal");
    set_ecu_id(ECUIdentificationFields::ManufacturerName, "manufacturer name", CONFIG_ISOVT_ECU_MANUFACTURER_NAME);
    // AEF MinCF-1343: the hardware ID starts with a digit and is the one in the
    // AEF database, "<number>#<model>"; the stack accepts the '#' that ISO
    // 11783-12 A.13 reserves (AgIsoStack fork branch aef/hardware-id-hash)
    static_assert((CONFIG_ISOVT_ECU_HARDWARE_ID[0] >= '0') && (CONFIG_ISOVT_ECU_HARDWARE_ID[0] <= '9'),
                  "CONFIG_ISOVT_ECU_HARDWARE_ID must start with a digit");
    set_ecu_id(ECUIdentificationFields::HardwareID, "hardware ID", CONFIG_ISOVT_ECU_HARDWARE_ID);
    const std::uint8_t generation = universal_terminal_generation();
    diagnostic_protocol->ControlFunctionFunctionalitiesMessageInterface.set_functionality_is_supported(
        isobus::ControlFunctionFunctionalities::Functionalities::UniversalTerminalServer,
        generation,
        true);
    // AUX-N assignment on the terminal side: generation 1 and no option bytes
    // (AEF 013 RIG 1, 2.4.2). No AEF document names the functionality number for
    // this role; its "assignment (input type)" wording points to AUX-N inputs (5).
    diagnostic_protocol->ControlFunctionFunctionalitiesMessageInterface.set_functionality_is_supported(
        isobus::ControlFunctionFunctionalities::Functionalities::AuxNInputs,
        1,
        vt_scene_renderer::running_vt_version() >= 3);
    if (!diagnostic_protocol->initialize())
    {
        ESP_LOGW(TAG, "ISO 11783-12 diagnostics could not be initialized");
    }
    // espVT declares DM2/DM3 (previously active DTCs) as not supported, so
    // requests for them get a NACK (AEF MinCF-1395/1396)
    diagnostic_protocol->set_previously_active_dtc_messages_supported(false);

#if CONFIG_ISOVT_COMPLIANCE_REPORT_CERTIFICATION
    // ISOBUS Compliance Certification (PGN 0xFD42): the values assigned with the
    // AEF test registration, set in menuconfig. Without them it reports "not certified".
    if (!diagnostic_protocol->set_compliance_certification(
            CONFIG_ISOVT_COMPLIANCE_YEAR,
            CONFIG_ISOVT_COMPLIANCE_REVISION,
            static_cast<isobus::DiagnosticProtocol::CertificationLaboratoryType>(CONFIG_ISOVT_COMPLIANCE_LAB_TYPE & 0x03),
            CONFIG_ISOVT_COMPLIANCE_LAB_ID,
            CONFIG_ISOVT_COMPLIANCE_REFERENCE))
    {
        ESP_LOGW(TAG, "Compliance certification values out of range");
    }
#endif
    ESP_LOGI(TAG, "ISO 11783-12 diagnostics ready: serial %s, UT server generation %u",
             serial_number, static_cast<unsigned>(generation));
}

void update_diagnostic_protocol()
{
    if (!diagnostic_protocol)
    {
        return;
    }
    diagnostic_protocol->update();
}

// ISO 11783-5 4.5.2: a self-configurable CF claims the address it last used
// first after power-up. The address is stored with the NAME it was claimed
// with, so a changed NAME (other function instance) starts at 0x26 again.
constexpr char LAST_ADDRESS_NAMESPACE[] = "vt_address";
constexpr std::uint8_t FIRST_SELF_CONFIGURABLE_ADDRESS = 128;
constexpr std::uint8_t LAST_SELF_CONFIGURABLE_ADDRESS = 247;

bool is_restorable_address(std::uint8_t address)
{
    return (VT_PREFERRED_ADDRESS == address) ||
           ((address >= FIRST_SELF_CONFIGURABLE_ADDRESS) && (address <= LAST_SELF_CONFIGURABLE_ADDRESS));
}

std::uint8_t stored_terminal_address(std::uint64_t name)
{
    std::uint8_t address = VT_PREFERRED_ADDRESS;
    nvs_handle_t handle = 0;
    if (nvs_open(LAST_ADDRESS_NAMESPACE, NVS_READONLY, &handle) == ESP_OK)
    {
        std::uint64_t stored_name = 0;
        std::uint8_t stored_address = isobus::NULL_CAN_ADDRESS;
        if ((nvs_get_u64(handle, "name", &stored_name) == ESP_OK) &&
            (nvs_get_u8(handle, "sa", &stored_address) == ESP_OK) &&
            (stored_name == name) && is_restorable_address(stored_address))
        {
            address = stored_address;
        }
        nvs_close(handle);
    }
    return address;
}

// Menu "Reset ISOBUS address": forget the stored address and restart, so the
// VT claims the preferred address 0x26 again (e.g. after tests moved it).
bool reset_stored_terminal_address()
{
    nvs_handle_t handle = 0;
    if (nvs_open(LAST_ADDRESS_NAMESPACE, NVS_READWRITE, &handle) != ESP_OK)
    {
        return false;
    }
    const esp_err_t erased = nvs_erase_all(handle);
    const bool ok = (erased == ESP_OK) && (nvs_commit(handle) == ESP_OK);
    nvs_close(handle);
    if (ok)
    {
        ESP_LOGW(TAG, "Stored ISOBUS address erased; restarting to claim 0x%02x",
                 static_cast<unsigned>(VT_PREFERRED_ADDRESS));
        const esp_timer_create_args_t restart_timer_args = {
            .callback = [](void *) { esp_restart(); },
            .arg = nullptr,
            .dispatch_method = ESP_TIMER_TASK,
            .name = "address_reset",
            .skip_unhandled_events = false,
        };
        esp_timer_handle_t restart_timer = nullptr;
        if ((esp_timer_create(&restart_timer_args, &restart_timer) != ESP_OK) ||
            (esp_timer_start_once(restart_timer, 1500 * 1000) != ESP_OK))
        {
            esp_restart();
        }
    }
    return ok;
}

void store_terminal_address()
{
    static std::uint8_t stored_address = isobus::NULL_CAN_ADDRESS;
    if (!terminal_control_function || !terminal_control_function->get_address_valid())
    {
        return;
    }
    const std::uint8_t address = terminal_control_function->get_address();
    const std::uint64_t name = terminal_control_function->get_NAME().get_full_name();
    if ((address == stored_address) || !is_restorable_address(address))
    {
        return;
    }
    nvs_handle_t handle = 0;
    if (nvs_open(LAST_ADDRESS_NAMESPACE, NVS_READWRITE, &handle) != ESP_OK)
    {
        return;
    }
    std::uint64_t old_name = 0;
    std::uint8_t old_address = isobus::NULL_CAN_ADDRESS;
    const bool unchanged = (nvs_get_u64(handle, "name", &old_name) == ESP_OK) &&
                           (nvs_get_u8(handle, "sa", &old_address) == ESP_OK) &&
                           (old_name == name) && (old_address == address);
    // Only write when the value changes, to spare the flash.
    if (unchanged ||
        ((nvs_set_u64(handle, "name", name) == ESP_OK) &&
         (nvs_set_u8(handle, "sa", address) == ESP_OK) &&
         (nvs_commit(handle) == ESP_OK)))
    {
        stored_address = address;
        if (!unchanged)
        {
            ESP_LOGI(TAG, "Stored SA 0x%02x as the address to claim at power-up", static_cast<unsigned>(address));
        }
    }
    nvs_close(handle);
}

// ISO 11783-6 4.6.3: the VT reports language, formats and units at power-up
// and on every change. Send the Language Command once the address claim has
// completed, and again whenever the claimed address changes.
bool configure_language_and_units(bool broadcast);

void announce_language_after_address_claim()
{
    static std::uint8_t announced_address = isobus::NULL_CAN_ADDRESS;
    if (!terminal_control_function || !terminal_control_function->get_address_valid())
    {
        announced_address = isobus::NULL_CAN_ADDRESS;
        return;
    }
    const std::uint8_t address = terminal_control_function->get_address();
    if ((address != announced_address) && configure_language_and_units(true))
    {
        announced_address = address;
        ESP_LOGI(TAG, "Language Command sent after the address claim at SA %u", static_cast<unsigned>(address));
    }
}

// Opening the VT menu takes the active working set out of the foreground
// (ISO 11783-6 4.6.5); closing it brings that working set back unless the
// operator chose another one or an alarm mask took over meanwhile.
void update_menu_working_set_visibility()
{
    static bool menu_was_open = false;
    const bool menu_open = vt_scene_renderer::is_menu_open();
    if (menu_open && !menu_was_open)
    {
        const auto hidden = terminal_server->hide_active_working_set();
        menu_hidden_working_set.store(hidden ? client_name(hidden) : 0);
    }
    else if (!menu_open && menu_was_open)
    {
        const std::uint64_t name = menu_hidden_working_set.exchange(0);
        if (!terminal_server->get_ui_active_working_set() && !user_layout::is_open())
        {
            // The covered working set comes back, also one that is only in front
            // for its alarm mask. Without one, a selectable working set that
            // finished loading while the menu was open comes to the front.
            bool activated = terminal_server->restore_working_set(name);
            if (!activated)
            {
                for (const auto &working_set : terminal_server->get_renderable_working_sets())
                {
                    if (terminal_server->activate_working_set(working_set))
                    {
                        activated = true;
                        break;
                    }
                }
            }
            if (activated)
            {
                terminal_server->send_status_now();
                render_working_set(terminal_server->get_ui_active_working_set());
            }
        }
    }
    menu_was_open = menu_open;
}

// The User-Layout screen (ISO 11783-6 4.7): hides the active working set when
// it opens, follows size changes of mapped objects (4.7.16 Table 7) and tells
// each working set which of its Window Masks and Key Groups are on screen
// (4.7.14, H.20).
void service_user_layout()
{
    // An opening is detected by its generation, not by sampling the flag: a
    // working set selected and the screen reopened between two passes would
    // otherwise stay active under the User-Layout screen.
    static std::uint32_t seen_generation = 0;
    const std::uint32_t generation = user_layout::open_generation();
    const bool open = user_layout::is_open();
    if (open && (generation != seen_generation))
    {
        // The VT owns the shown masks, so the VT status reports no active
        // working set (4.7.13 d).
        terminal_server->hide_active_working_set();
        render_working_set(nullptr);
    }
    seen_generation = generation;

    const std::uint32_t now = isobus::SystemTiming::get_timestamp_ms();
    if (!isobus::SystemTiming::time_expired_ms(last_user_layout_service_ms, USER_LAYOUT_SERVICE_INTERVAL_MS))
    {
        return;
    }
    last_user_layout_service_ms = now;

    const auto working_sets = terminal_server->get_all_working_sets();
    const auto find = [&working_sets](std::uint64_t name) -> std::shared_ptr<isobus::VirtualTerminalServerManagedWorkingSet> {
        for (const auto &working_set : working_sets)
        {
            if (client_name(working_set) == name)
            {
                return working_set;
            }
        }
        return nullptr;
    };
    bool mapping_changed = false;
    // Kept alive for the loop: entries() refers into the snapshot
    const auto mapping = user_layout::snapshot();
    for (const auto &entry : mapping.entries())
    {
        const auto working_set = find(entry.name);
        int width = 0;
        int height = 0;
        if (!working_set ||
            !user_layout::object_size(working_set->get_object_by_id(entry.object_id), entry.kind, width, height))
        {
            continue;
        }
        const auto result = user_layout::resize(entry.kind, entry.name, entry.object_id, width, height);
        if (result != user_layout::ResizeResult::Unchanged)
        {
            ESP_LOGI(TAG, "User layout: object %u of 0x%016llx is now %dx%d, %s",
                     static_cast<unsigned>(entry.object_id),
                     static_cast<unsigned long long>(entry.name),
                     width,
                     height,
                     (result == user_layout::ResizeResult::Removed) ? "removed" : "kept");
            mapping_changed = true;
        }
    }
    if (mapping_changed)
    {
        user_layout::save_if_changed();
    }

    std::vector<user_layout::VisibleObject> visible;
    const bool shown = open && !vt_scene_renderer::is_menu_open() && !vt_scene_renderer::is_user_layout_picker_open();
    if (shown)
    {
        const auto current_mapping = user_layout::snapshot();
        for (const auto &entry : current_mapping.entries())
        {
            if (user_layout::displayable_object(entry, find(entry.name)))
            {
                visible.push_back({ entry.name, entry.object_id });
            }
        }
    }
    user_layout_visibility.set_visible(visible);
    for (const auto &message : user_layout_visibility.poll(now))
    {
        if (!terminal_server->send_user_layout_hide_show(message.name, message.data))
        {
            user_layout_visibility.send_failed(message);
        }
    }
    // Availability or presence changed: blank or draw the cells again.
    if (shown && (mapping_changed || (visible != user_layout_last_visible)))
    {
        render_working_set(nullptr);
    }
    user_layout_last_visible = std::move(visible);
}

void update_virtual_terminal()
{
    announce_language_after_address_claim();
    store_terminal_address();
    update_diagnostic_protocol();
    if (speed_messages)
    {
        const std::uint32_t now = isobus::SystemTiming::get_timestamp_ms();
        const auto gnss = gnss_um982::get_snapshot();
        const bool velocity_fresh = gnss.position_valid &&
                                    (gnss.last_velocity_ms > 0) &&
                                    ((static_cast<std::int64_t>(now) - gnss.last_velocity_ms) <= GNSS_VELOCITY_TIMEOUT_MS);
        const float speed_mps = velocity_fresh ? std::max(0.0F, gnss.speed_mps) : 0.0F;
        const auto speed_mm_per_second = static_cast<std::uint16_t>(std::clamp(
            std::lround(speed_mps * 1000.0F), 0L, 64255L));

        if ((speed_last_update_ms != 0) && velocity_fresh)
        {
            const std::uint32_t elapsed_ms = std::min<std::uint32_t>(now - speed_last_update_ms, 500U);
            speed_distance_mm = (speed_distance_mm +
                                 (static_cast<std::uint64_t>(speed_mm_per_second) * elapsed_ms) / 1000U) %
                                SPEED_DISTANCE_ROLLOVER_MM;
        }
        speed_last_update_ms = now;

        const auto direction = velocity_fresh ? isobus::MachineDirection::Forward
                                              : isobus::MachineDirection::NotAvailable;
        speed_messages->groundBasedSpeedTransmitData.set_machine_speed(speed_mm_per_second);
        speed_messages->groundBasedSpeedTransmitData.set_machine_distance(static_cast<std::uint32_t>(speed_distance_mm));
        speed_messages->groundBasedSpeedTransmitData.set_machine_direction_of_travel(direction);

        speed_messages->machineSelectedSpeedTransmitData.set_machine_speed(speed_mm_per_second);
        speed_messages->machineSelectedSpeedTransmitData.set_machine_distance(static_cast<std::uint32_t>(speed_distance_mm));
        speed_messages->machineSelectedSpeedTransmitData.set_machine_direction_of_travel(direction);
        speed_messages->machineSelectedSpeedTransmitData.set_speed_source(
            velocity_fresh ? isobus::MachineSelectedSpeedData::SpeedSource::NavigationBasedSpeed
                           : isobus::MachineSelectedSpeedData::SpeedSource::NotAvailable);
        speed_messages->machineSelectedSpeedTransmitData.set_exit_reason_code(
            static_cast<std::uint8_t>(velocity_fresh ? isobus::MachineSelectedSpeedData::ExitReasonCode::NoReasonAllClear
                                                     : isobus::MachineSelectedSpeedData::ExitReasonCode::NotAvailable));
        speed_messages->machineSelectedSpeedTransmitData.set_limit_status(
            velocity_fresh ? isobus::MachineSelectedSpeedData::LimitStatus::NotLimited
                           : isobus::MachineSelectedSpeedData::LimitStatus::NotAvailable);
        speed_messages->update();

        if ((velocity_fresh != speed_was_valid) ||
            isobus::SystemTiming::time_expired_ms(speed_last_log_ms, SPEED_STATUS_LOG_INTERVAL_MS))
        {
            ESP_LOGI(TAG, "ISOBUS GNSS speed TX: %s %.2f km/h (PGN FE49 + F022)",
                     velocity_fresh ? "valid" : "unavailable", speed_mps * 3.6F);
            speed_was_valid = velocity_fresh;
            speed_last_log_ms = now;
        }
    }

    update_object_pool_progress();
    service_key_still_held();

    if (terminal_server != nullptr)
    {
        terminal_server->refresh_active_master_address();
        terminal_server->update_server();

        if (pending_menu_render.exchange(false) && vt_scene_renderer::is_menu_open())
        {
            render_working_set(terminal_server->get_ui_active_working_set());
        }

        std::vector<std::pair<std::uint64_t, std::uint8_t>> inactive_machines;
        {
            std::lock_guard<std::mutex> lock(inactive_machine_mutex);
            inactive_machines.swap(pending_inactive_machines);
        }
        for (const auto &[name, address] : inactive_machines)
        {
            // Same NAME at a new address after an address claim: the working set continues
            if (terminal_server->working_set_moved_from(name, address))
            {
                ESP_LOGI(TAG, "Working set of SA %u moved to a new address; keeping it", static_cast<unsigned>(address));
                continue;
            }
            if (terminal_server->deactivate_working_set(name))
            {
                clear_working_set_display();
                ESP_LOGI(TAG, "Inactive machine SA %u removed from the visible VT area",
                         static_cast<unsigned>(address));
            }
        }
        for (const auto &working_set : terminal_server->remove_lost_working_sets())
        {
            const auto control_function = working_set->get_control_function();
            const unsigned address = control_function ? control_function->get_address() : isobus::NULL_CAN_ADDRESS;
            user_layout_visibility.forget(client_name(working_set));
            vt_scene_renderer::set_working_set_suspension(client_name(working_set), ui_text::Text());
            ESP_LOGW(TAG, "Working set master SA %u sent no maintenance message for %lu ms; working set removed",
                     address, static_cast<unsigned long>(WORKING_SET_MAINTENANCE_TIMEOUT_MS));
            // Another working set can stay in front; it then shows the default
            // objects instead of the external objects of the lost one
            const auto displayed = terminal_server->get_ui_active_working_set();
            if (displayed)
            {
                bool editing = false;
                {
                    std::lock_guard<std::mutex> lock(touch_mutex);
                    editing = (editor_working_set.lock() == working_set);
                }
                if (editing && vt_scene_renderer::is_input_editor_open())
                {
                    vt_scene_renderer::close_input_editor();
                }
                vt_scene_renderer::request_full_redraw();
                render_working_set(displayed);
            }
            else
            {
                clear_working_set_display();
            }
            // AEFE 099/084: without a loaded pool (never loaded, or removed by
            // Delete Object Pool) the loss is an expected shutdown and the
            // operator is not warned.
            bool pool_deleted = false;
            {
                std::lock_guard<std::mutex> lock(deleted_pool_mutex);
                pool_deleted = (deleted_pool_clients.erase(client_name(working_set)) != 0);
            }
            if ((working_set->get_working_set_object() != nullptr) && !pool_deleted)
            {
                show_alert_on_top(ui_text::text(ui_text::Id::AlertWorkingSetLost, address), displayed);
            }
        }
        service_post_transition_renders();
        if (vt_scene_renderer::take_flash_redraw_due())
        {
            render_working_set(terminal_server->get_ui_active_working_set());
        }
        if (vt_view::take_identification_expired())
        {
            vt_scene_renderer::request_full_redraw();
            render_working_set(terminal_server->get_ui_active_working_set());
        }
        const std::uint64_t requested_working_set = pending_working_set_selection.exchange(0);
        if ((requested_working_set != 0) && terminal_server->activate_working_set(requested_working_set))
        {
            render_working_set(terminal_server->get_ui_active_working_set());
        }
        update_menu_working_set_visibility();
        service_user_layout();
        const std::uint32_t now = isobus::SystemTiming::get_timestamp_ms();
        if (isobus::SystemTiming::time_expired_ms(last_terminal_menu_refresh_ms, 1000))
        {
            last_terminal_menu_refresh_ms = now;
            isovt::service_wifi_scan();
            if (vt_scene_renderer::is_menu_open() || vt_scene_renderer::get_terminal_settings().show_diagnostics)
            {
                render_working_set(terminal_server->get_ui_active_working_set());
            }
        }
    }
}

// Lock/Unlock Mask (ISO 11783-6 F.46): while the working set has locked its
// shown Data Mask, the VT does not refresh that mask (soft keys still do).
// The unlock raises a repaint.
std::mutex mask_lock_mutex;
std::weak_ptr<isobus::VirtualTerminalServerManagedWorkingSet> locked_working_set;

bool is_display_locked(const std::shared_ptr<isobus::VirtualTerminalServerManagedWorkingSet> &working_set)
{
    std::lock_guard<std::mutex> lock(mask_lock_mutex);
    return working_set && (locked_working_set.lock() == working_set);
}

void working_set_render_task(void *)
{
    while (true)
    {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);

        // Dynamic soft-key masks are commonly updated with a short burst of
        // ObjectPointer commands. Wait for the burst to settle so one complete
        // frame is shown instead of several partially updated frames.
        const TickType_t burst_started = xTaskGetTickCount();
        while (((xTaskGetTickCount() - burst_started) < pdMS_TO_TICKS(50)) &&
               (ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(RENDER_COALESCE_DELAY_MS)) > 0))
        {
        }

        std::shared_ptr<isobus::VirtualTerminalServerManagedWorkingSet> working_set;
        std::vector<std::shared_ptr<isobus::VirtualTerminalServerManagedWorkingSet>> working_sets;
        std::vector<std::shared_ptr<isobus::VirtualTerminalServerManagedWorkingSet>> auxiliary_working_sets;
        {
            std::lock_guard<std::mutex> lock(render_request_mutex);
            working_set = std::move(pending_render_working_set);
            working_sets = std::move(pending_render_working_sets);
            auxiliary_working_sets = std::move(pending_auxiliary_working_sets);
        }

        // A locked Data Mask keeps its pixels; the soft keys and the bar still update
        vt_scene_renderer::set_data_mask_frozen(!vt_scene_renderer::is_menu_open() && !user_layout::is_open() &&
                                                is_display_locked(working_set));
        // The frame reads the object trees of these working sets. Their locks keep
        // update() from deleting or replacing objects meanwhile (object_tree_lock.hpp).
        const auto render_locked = [&]() {
            object_tree_lock::Guard trees(working_set);
            trees.add_all(working_sets);
            trees.add_all(auxiliary_working_sets);
            return vt_scene_renderer::render(working_set, working_sets, auxiliary_working_sets);
        };
        const bool render_requested = working_set || vt_scene_renderer::is_menu_open() || user_layout::is_open();
        (void)vt_scene_renderer::take_frame_unavailable();
        bool rendered = render_requested && render_locked();
        if (render_requested && !rendered)
        {
            vTaskDelay(pdMS_TO_TICKS(RENDER_RETRY_DELAY_MS));
            rendered = render_locked();
        }
        // No frame to draw into (a screenshot copy holds it): keep trying for
        // up to about 2 s, so the changes are not left undrawn
        for (int attempt = 0; render_requested && !rendered && vt_scene_renderer::take_frame_unavailable() && (attempt < 80);
             ++attempt)
        {
            vTaskDelay(pdMS_TO_TICKS(RENDER_RETRY_DELAY_MS));
            rendered = render_locked();
        }
        if (rendered)
        {
            std::lock_guard<std::mutex> lock(touch_mutex);
            rendered_working_set = working_set;
        }
    }
}

bool render_working_set(const std::shared_ptr<isobus::VirtualTerminalServerManagedWorkingSet> &working_set)
{
    if ((!working_set && !vt_scene_renderer::is_menu_open() && !user_layout::is_open()) ||
        (working_set_render_task_handle == nullptr))
    {
        return false;
    }

    // CAN repaint callbacks already hold the working-set list lock. A touch
    // request must not take render_request_mutex before requesting that list,
    // otherwise each thread can wait for the lock held by the other.
    std::vector<std::shared_ptr<isobus::VirtualTerminalServerManagedWorkingSet>> working_sets;
    std::vector<std::shared_ptr<isobus::VirtualTerminalServerManagedWorkingSet>> auxiliary_working_sets;
    if (terminal_server)
    {
        auxiliary_working_sets = terminal_server->get_all_working_sets();
        aux_n::refresh_catalog(working_set, auxiliary_working_sets);
        working_sets = terminal_server->get_renderable_working_sets();
    }
    {
        std::lock_guard<std::mutex> lock(render_request_mutex);
        pending_render_working_set = working_set;
        pending_render_working_sets = std::move(working_sets);
        pending_auxiliary_working_sets = std::move(auxiliary_working_sets);
    }
    xTaskNotifyGive(working_set_render_task_handle);
    return true;
}

// After an operator input. Its object can be an external object, whose owner is
// not the working set in front.
bool render_displayed_working_set(const std::shared_ptr<isobus::VirtualTerminalServerManagedWorkingSet> &input_owner)
{
    const auto displayed = terminal_server ? terminal_server->get_ui_active_working_set() : nullptr;
    return render_working_set(displayed ? displayed : input_owner);
}

// ISO NAME identity number: unique per terminal within the manufacturer code.
std::uint32_t terminal_identity_number()
{
#if CONFIG_ISOVT_IDENTITY_FROM_MAC
    std::uint8_t mac[6] = {};
    if (esp_read_mac(mac, ESP_MAC_BASE) != ESP_OK)
    {
        ESP_LOGE(TAG, "Could not read the base MAC; identity number 0");
        return 0;
    }
    constexpr std::uint32_t IDENTITY_NUMBER_MASK = 0x1FFFFF; // 21 bits
    return ((static_cast<std::uint32_t>(mac[3]) << 16) |
            (static_cast<std::uint32_t>(mac[4]) << 8) |
            mac[5]) &
           IDENTITY_NUMBER_MASK;
#else
    return CONFIG_ISOVT_IDENTITY_NUMBER;
#endif
}

isobus::NAME make_terminal_name()
{
    isobus::NAME name(0);
    name.set_arbitrary_address_capable(true);
    name.set_industry_group(static_cast<std::uint8_t>(isobus::NAME::IndustryGroup::AgriculturalAndForestryEquipment));
    name.set_device_class(0);
    name.set_function_code(static_cast<std::uint8_t>(isobus::NAME::Function::VirtualTerminal));
    name.set_device_class_instance(0);
    name.set_function_instance(static_cast<std::uint8_t>(vt_scene_renderer::get_terminal_settings().terminal_number - 1U));
    name.set_ecu_instance(0);
    name.set_manufacturer_code(CONFIG_ISOVT_MANUFACTURER_CODE);
    name.set_identity_number(terminal_identity_number());
    return name;
}

#if CONFIG_ISOVT_ENABLE_SPEED_PROVIDER
isobus::NAME make_speed_provider_name()
{
    isobus::NAME name(0);
    name.set_arbitrary_address_capable(true);
    name.set_industry_group(static_cast<std::uint8_t>(isobus::NAME::IndustryGroup::AgriculturalAndForestryEquipment));
    name.set_device_class(static_cast<std::uint8_t>(isobus::NAME::DeviceClass::NonSpecific));
    name.set_function_code(static_cast<std::uint8_t>(isobus::NAME::Function::TractorECU));
    name.set_device_class_instance(0);
    name.set_function_instance(0);
    name.set_ecu_instance(0);
    name.set_manufacturer_code(CONFIG_ISOVT_MANUFACTURER_CODE);
    name.set_identity_number(terminal_identity_number());
    return name;
}
#endif

bool configure_language_and_units(bool broadcast)
{
    if (!terminal_server)
    {
        return false;
    }

    const auto settings = vt_scene_renderer::get_terminal_settings();
    auto &language = terminal_server->get_language_command_interface();
    using Language = isobus::LanguageCommandInterface;
    const char *language_code = "pl";
    const char *country_code = "PL";
    switch (settings.language)
    {
        case vt_scene_renderer::TerminalLanguage::English:
            language_code = "en";
            country_code = "GB";
            break;
        case vt_scene_renderer::TerminalLanguage::German:
            language_code = "de";
            country_code = "DE";
            break;
        case vt_scene_renderer::TerminalLanguage::French:
            language_code = "fr";
            country_code = "FR";
            break;
        case vt_scene_renderer::TerminalLanguage::Hungarian:
            language_code = "hu";
            country_code = "HU";
            break;
        case vt_scene_renderer::TerminalLanguage::Dutch:
            language_code = "nl";
            country_code = "NL";
            break;
        case vt_scene_renderer::TerminalLanguage::Russian:
            language_code = "ru";
            country_code = "RU";
            break;
        case vt_scene_renderer::TerminalLanguage::Lithuanian:
            language_code = "lt";
            country_code = "LT";
            break;
        default:
            break;
    }
    language.set_language_code(language_code);
    language.set_country_code(country_code);
    language.set_commanded_decimal_symbol(settings.decimal_comma ? Language::DecimalSymbols::Comma : Language::DecimalSymbols::Point);
    language.set_commanded_time_format(settings.twenty_four_hour ? Language::TimeFormats::TwentyFourHour : Language::TimeFormats::TwelveHourAmPm);
    Language::DateFormats date_format = Language::DateFormats::ddmmyyyy;
    switch (settings.date_format)
    {
        case vt_scene_renderer::TerminalDateFormat::MonthDayYear:
            date_format = Language::DateFormats::mmddyyyy;
            break;
        case vt_scene_renderer::TerminalDateFormat::YearMonthDay:
            date_format = Language::DateFormats::yyyymmdd;
            break;
        case vt_scene_renderer::TerminalDateFormat::DayYearMonth:
            date_format = Language::DateFormats::ddyyyymm;
            break;
        case vt_scene_renderer::TerminalDateFormat::MonthYearDay:
            date_format = Language::DateFormats::mmyyyydd;
            break;
        case vt_scene_renderer::TerminalDateFormat::YearDayMonth:
            date_format = Language::DateFormats::yyyyddmm;
            break;
        default:
            break;
    }
    language.set_commanded_date_format(date_format);
    using Quantity = vt_scene_renderer::UnitQuantity;
    const auto unit = [&settings](Quantity quantity) {
        return settings.units[static_cast<std::size_t>(quantity)];
    };
    language.set_commanded_distance_units(static_cast<Language::DistanceUnits>(unit(Quantity::Distance)));
    language.set_commanded_area_units(static_cast<Language::AreaUnits>(unit(Quantity::Area)));
    language.set_commanded_volume_units(static_cast<Language::VolumeUnits>(unit(Quantity::Volume)));
    language.set_commanded_mass_units(static_cast<Language::MassUnits>(unit(Quantity::Mass)));
    language.set_commanded_temperature_units(static_cast<Language::TemperatureUnits>(unit(Quantity::Temperature)));
    language.set_commanded_pressure_units(static_cast<Language::PressureUnits>(unit(Quantity::Pressure)));
    language.set_commanded_force_units(static_cast<Language::ForceUnits>(unit(Quantity::Force)));
    language.set_commanded_generic_units(static_cast<Language::UnitSystem>(unit(Quantity::Generic)));
    return !broadcast || language.send_language_command();
}

bool announce_language_for_working_set(
    const std::shared_ptr<isobus::VirtualTerminalServerManagedWorkingSet> &working_set)
{
    const std::lock_guard<std::recursive_mutex> lock(announced_working_sets_mutex);
    announced_working_sets.erase(
        std::remove_if(announced_working_sets.begin(),
                       announced_working_sets.end(),
                       [](const auto &entry) { return entry.expired(); }),
        announced_working_sets.end());
    for (const auto &entry : announced_working_sets)
    {
        if (entry.lock() == working_set)
        {
            return true;
        }
    }
    if (!configure_language_and_units(true))
    {
        return false;
    }
    announced_working_sets.emplace_back(working_set);
    ESP_LOGI(TAG, "Language and units announced for working set 0x%016llx",
             static_cast<unsigned long long>(client_name(working_set)));
    return true;
}

// Notes for the renderer which object a working set's command changes, so a
// value or colour change redraws only that object's area. Commands without a
// visible effect are ignored; any other command makes the next render a full one.
void note_display_change(const isobus::CANMessage &message, void *)
{
    const auto server = terminal_server;
    if (!server || (message.get_destination_control_function() != server->get_internal_control_function()))
    {
        return;
    }
    const auto &data = message.get_data();
    if (data.empty())
    {
        return;
    }
    vt_graphics_context::note_command(message.get_identifier().get_source_address(), data);
    // ISO 11783-6 function codes (isobus::VirtualTerminalBase::Function is protected).
    switch (data[0])
    {
        case 0xB8: // Graphics Context
            if (data.size() < 4)
            {
                vt_scene_renderer::request_full_redraw();
            }
            else if (data[3] <= 0x06U)
            {
                // Cursor, colours and attribute objects: nothing shows until drawn
            }
            else if (data[3] == 0x11U)
            {
                // Change Viewport Size changes the object's area
                vt_scene_renderer::request_full_redraw();
            }
            else if ((data[3] == 0x13U) || (data[3] == 0x14U))
            {
                // Copy Canvas/Viewport to Picture Graphic changes the picture
                if (data.size() >= 6)
                {
                    vt_scene_renderer::mark_object_changed(message.get_identifier().get_source_address(),
                                                           static_cast<std::uint16_t>(data[4] | (data[5] << 8U)));
                }
                else
                {
                    vt_scene_renderer::request_full_redraw();
                }
            }
            else
            {
                // Drawing, pan and zoom show only in the viewport
                vt_scene_renderer::mark_object_changed(message.get_identifier().get_source_address(),
                                                       static_cast<std::uint16_t>(data[1] | (data[2] << 8U)));
            }
            break;

        case 0xA1: // Enable/Disable Object
            // A disabled Button or Input List has no touch targets for its
            // children; a partial redraw keeps the old hit map, so redraw fully.
            vt_scene_renderer::request_full_redraw();
            break;

        case 0xA7: // Change Background Colour
        case 0xA8: // Change Numeric Value
        case 0xAA: // Change Font Attributes
        case 0xAB: // Change Line Attributes
        case 0xAC: // Change Fill Attributes
        case 0xB1: // Change List Item
        case 0xB3: // Change String Value
            if (data.size() >= 3)
            {
                vt_scene_renderer::mark_object_changed(message.get_identifier().get_source_address(),
                                                       static_cast<std::uint16_t>(data[1] | (data[2] << 8U)));
            }
            else
            {
                vt_scene_renderer::request_full_redraw();
            }
            break;

        case 0xA3: // Control Audio Signal
        case 0xA4: // Set Audio Volume
        case 0xB9: // Get Attribute Value
        case 0xC0: // Get Memory
        case 0xC1: // Get Supported Widechars
        case 0xC2: // Get Number Of Soft Keys
        case 0xC3: // Get Text Font Data
        case 0xC4: // Get Window Mask Data
        case 0xC5: // Get Supported Objects
        case 0xC6: // Screen Capture
        case 0xC7: // Get Hardware
        case 0xD0: // Store Version
        case 0xD2: // Delete Version
        case 0xD3: // Extended Get Versions
        case 0xD4: // Extended Store Version
        case 0xD6: // Extended Delete Version
        case 0xDF: // Get Versions
        case 0xFD: // Unsupported VT Function
        case 0xFF: // Working Set Maintenance
            break;

        default:
            // Responses to VT messages (0x00-0x0A) and AUX messages (0x20-0x27)
            // don't change the display either.
            if ((data[0] <= 0x0AU) || ((data[0] >= 0x20U) && (data[0] <= 0x27U)))
            {
                break;
            }
            vt_scene_renderer::request_full_redraw();
            break;
    }
}

void connect_view_events(EspVirtualTerminalServer &server)
{
    server.get_on_graphics_context_draw_event_dispatcher().add_listener(
        [](const std::shared_ptr<isobus::VirtualTerminalServerManagedWorkingSet> &working_set,
           const std::shared_ptr<isobus::GraphicsContext> &graphics_context,
           const isobus::VirtualTerminalServer::GraphicsContextDrawOperation &operation) {
            vt_graphics_context::on_draw(working_set, graphics_context, operation);
        });
    server.get_on_repaint_event_dispatcher().add_listener([&server](const std::shared_ptr<isobus::VirtualTerminalServerManagedWorkingSet> &working_set) {
        // Before the render request: a written Background Colour attribute
        // erases a Graphics Context canvas
        vt_graphics_context::on_repaint(working_set);
        isovt::refresh_open_list_editor(working_set);
        server.ensure_active_working_set(working_set);
        if (!announce_language_for_working_set(working_set))
        {
            ESP_LOGW(TAG, "Could not queue language command for working set 0x%016llx; will retry",
                     static_cast<unsigned long long>(client_name(working_set)));
        }
        render_working_set(server.get_ui_active_working_set());
        // A dynamic soft-key mask may arrive as a burst of ObjectPointer
        // changes. Keep a few trailing frames scheduled from the last change
        // so the completed mask is always presented.
        schedule_post_transition_renders(server.get_ui_active_working_set());
        vt_view::on_repaint_requested(client_name(working_set));
    });
    server.get_on_mask_lock_event_dispatcher().add_listener([](const std::shared_ptr<isobus::VirtualTerminalServerManagedWorkingSet> &working_set,
                                                               std::uint16_t mask,
                                                               bool locked) {
        ESP_LOGI(TAG, "Data mask %u %s", static_cast<unsigned>(mask), locked ? "locked" : "unlocked");
        std::lock_guard<std::mutex> lock(mask_lock_mutex);
        if (locked)
        {
            locked_working_set = working_set;
        }
        else if (locked_working_set.lock() == working_set)
        {
            locked_working_set.reset();
        }
    });
    server.get_on_change_active_mask_event_dispatcher().add_listener([&server](const std::shared_ptr<isobus::VirtualTerminalServerManagedWorkingSet> &working_set,
                                                                         std::uint16_t previous_mask,
                                                                         std::uint16_t active_mask) {
        if (server.show_alarm_mask(working_set, active_mask))
        {
            vt_scene_renderer::close_menu();
        }
        server.sync_active_masks(working_set);
        if (server.get_ui_active_working_set() == working_set)
        {
            render_working_set(working_set);
            schedule_post_transition_renders(working_set);
        }
        vt_view::on_active_mask_changed(client_name(working_set), previous_mask, active_mask);
    });
    server.get_on_change_active_softkey_mask_event_dispatcher().add_listener([&server](const std::shared_ptr<isobus::VirtualTerminalServerManagedWorkingSet> &working_set,
                                                                                 std::uint16_t previous_mask,
                                                                                 std::uint16_t active_mask) {
        server.sync_active_masks(working_set);
        if (server.get_ui_active_working_set() == working_set)
        {
            render_working_set(working_set);
            schedule_post_transition_renders(working_set);
        }
        vt_view::on_soft_key_mask_changed(client_name(working_set), previous_mask, active_mask);
    });
    server.get_on_focus_object_event_dispatcher().add_listener([](const std::shared_ptr<isobus::VirtualTerminalServerManagedWorkingSet> &working_set,
                                                                    std::uint16_t object_id,
                                                                    bool input_open) {
        vt_view::on_focus_changed(client_name(working_set), object_id, input_open);
        if (input_open)
        {
            isovt::open_input_by_command(working_set, object_id);
        }
    });
}
#endif
}

namespace isovt
{
std::uint8_t terminal_address()
{
#if ISOVT_ENABLE_AGISOSTACK
    const auto control_function = terminal_control_function;
    if (control_function && control_function->get_address_valid())
    {
        return control_function->get_address();
    }
#endif
    return 0xFE; // Null address: not claimed
}

void request_menu_render()
{
#if ISOVT_ENABLE_AGISOSTACK
    pending_menu_render = true;
#endif
}

void on_machine_inactive(std::uint64_t name, std::uint8_t address)
{
#if ISOVT_ENABLE_AGISOSTACK
    std::lock_guard<std::mutex> lock(inactive_machine_mutex);
    const auto duplicate = std::find_if(
        pending_inactive_machines.begin(),
        pending_inactive_machines.end(),
        [name](const auto &entry) { return entry.first == name; });
    if (duplicate == pending_inactive_machines.end())
    {
        pending_inactive_machines.emplace_back(name, address);
    }
#else
    (void)name;
    (void)address;
#endif
}

// Loads the stored terminal settings (language, units, ...). Called right
// after NVS is up, before the first status text is shown, so the screen
// never starts in the default language when another one is stored.
void load_settings()
{
#if ISOVT_ENABLE_AGISOSTACK
    load_terminal_settings();
#endif
}

bool start_local_ui()
{
#if ISOVT_ENABLE_AGISOSTACK
    if (working_set_render_task_handle == nullptr)
    {
        user_layout::load();
        const BaseType_t task_result = xTaskCreatePinnedToCore(
            working_set_render_task,
            "vt_scene",
            12288,
            nullptr,
            3,
            &working_set_render_task_handle,
            0);
        if (task_result != pdPASS)
        {
            working_set_render_task_handle = nullptr;
            ESP_LOGE(TAG, "Could not create VT scene render task");
            vt_view::set_status(ui_text::Id::StatusRendererFailed);
            return false;
        }
    }
    return true;
#else
    return false;
#endif
}

bool start()
{
#if ISOVT_ENABLE_AGISOSTACK
    if (terminal_server)
    {
        return true;
    }
    if (!start_local_ui())
    {
        return false;
    }

    isobus::CANStackLogger::set_can_stack_logger_sink(&stack_logger);
    // Stack logging is synchronous on ESP-IDF. Keep routine protocol traffic off
    // the timing-sensitive update path; warnings and errors remain visible.
    isobus::CANStackLogger::set_log_level(isobus::CANStackLogger::LoggingLevel::Warning);

    const isobus::NAME terminal_name = make_terminal_name();
    const std::uint8_t start_address = stored_terminal_address(terminal_name.get_full_name());
    terminal_control_function = isobus::CANNetworkManager::CANNetwork.create_internal_control_function(
        terminal_name, 0, start_address);
    if (!terminal_control_function)
    {
        ESP_LOGE(TAG, "Could not create ISOBUS Virtual Terminal control function");
        vt_view::set_status(ui_text::Id::StatusAddressClaimFailed);
        return false;
    }

    terminal_server = std::make_shared<EspVirtualTerminalServer>(terminal_control_function);
    connect_view_events(*terminal_server);
    terminal_server->initialize();
    isobus::CANNetworkManager::CANNetwork.add_any_control_function_parameter_group_number_callback(
        static_cast<std::uint32_t>(isobus::CANLibParameterGroupNumber::ECUtoVirtualTerminal), note_display_change, nullptr);
    configure_language_and_units(false);
    terminal_server->get_language_command_interface().initialize();

    start_diagnostic_protocol();

#if CONFIG_ISOVT_ENABLE_SPEED_PROVIDER
    speed_control_function = isobus::CANNetworkManager::CANNetwork.create_internal_control_function(
        make_speed_provider_name(), 0, SPEED_PROVIDER_PREFERRED_ADDRESS);
    if (speed_control_function)
    {
        // Send measured ground speed and the selected navigation-based speed.
        // The command PGN remains disabled: this bridge never commands vehicle motion.
        speed_messages = std::make_unique<isobus::SpeedMessagesInterface>(
            speed_control_function, true, false, true, false);
        speed_messages->initialize();
        ESP_LOGI(TAG, "GNSS ISOBUS speed provider ready, preferred address=0x%02x",
                 SPEED_PROVIDER_PREFERRED_ADDRESS);
    }
    else
    {
        ESP_LOGW(TAG, "Could not create GNSS ISOBUS speed provider");
    }
#endif
    if (!vt_update_callback_registered)
    {
        isobus::CANHardwareInterface::get_periodic_update_event_dispatcher().add_listener(update_virtual_terminal);
        vt_update_callback_registered = true;
    }
    // Auxiliary control type 1 (AUX-O) belongs to VT version 2, type 2 (AUX-N) to later ones
    aux_n::set_legacy_type1_enabled(vt_scene_renderer::running_vt_version() == 2);
    if (!aux_n::start(terminal_control_function))
    {
        ESP_LOGE(TAG, "Could not initialize AUX-N manager");
        return false;
    }

    ESP_LOGI(TAG, "Virtual Terminal initialized, NAME=0x%016llx start address=0x%02x",
             static_cast<unsigned long long>(terminal_control_function->get_NAME().get_full_name()),
             start_address);
    vt_view::set_status(ui_text::Id::StatusVtReady);
    return true;
#else
    ESP_LOGW(TAG, "AgIsoStack++ adapter disabled");
    vt_view::set_status(ui_text::Id::StatusCanSmokeTest);
    return false;
#endif
}

#if ISOVT_ENABLE_AGISOSTACK
std::uint32_t referenced_number_value(
    const std::shared_ptr<isobus::VTObject> &object,
    const std::shared_ptr<isobus::VirtualTerminalServerManagedWorkingSet> &working_set,
    std::uint32_t fallback)
{
    const auto referenced = std::static_pointer_cast<isobus::VTObjectWithVariableReference>(object);
    if (referenced && (referenced->get_variable_reference() != isobus::NULL_OBJECT_ID))
    {
        const auto variable = object_tree_lock::find(working_set, referenced->get_variable_reference());
        if (variable && (variable->get_object_type() == isobus::VirtualTerminalObjectType::NumberVariable))
        {
            return std::static_pointer_cast<isobus::NumberVariable>(variable)->get_value();
        }
    }
    return fallback;
}

void select_input_object(const std::shared_ptr<isobus::VTObject> &object,
                         const std::shared_ptr<isobus::VirtualTerminalServerManagedWorkingSet> &working_set)
{
    if (!object || !working_set || !working_set->get_control_function())
    {
        return;
    }
    terminal_server->send_select_input_object_message(object->get_id(), true, true, working_set->get_control_function());
    working_set->set_object_focus(object->get_id());
    working_set->set_object_open_for_input(object->get_id());
    terminal_server->process_operator_macro(object, isobus::EventID::OnInputFieldSelection, working_set);
}

void deselect_input_object(const std::shared_ptr<isobus::VTObject> &object,
                           const std::shared_ptr<isobus::VirtualTerminalServerManagedWorkingSet> &working_set)
{
    if (!object || !working_set || !working_set->get_control_function())
    {
        return;
    }
    terminal_server->send_select_input_object_message(object->get_id(), false, false, working_set->get_control_function());
    working_set->set_object_focus(isobus::NULL_OBJECT_ID);
    working_set->set_object_open_for_input(isobus::NULL_OBJECT_ID);
    terminal_server->process_operator_macro(object, isobus::EventID::OnInputFieldDeselection, working_set);
}

using text_edit::is_utf16_le;

vt_scene_renderer::EditorTextEncoding editor_text_encoding(
    const std::shared_ptr<isobus::InputString> &input,
    const std::shared_ptr<isobus::VirtualTerminalServerManagedWorkingSet> &working_set,
    const std::string &value)
{
    if (is_utf16_le(value))
    {
        return vt_scene_renderer::EditorTextEncoding::UTF8;
    }
    const auto attributes = object_tree_lock::find(working_set, input->get_font_attributes());
    if (!attributes || (attributes->get_object_type() != isobus::VirtualTerminalObjectType::FontAttributes))
    {
        return vt_scene_renderer::EditorTextEncoding::ISO8859_1;
    }
    switch (std::static_pointer_cast<isobus::FontAttributes>(attributes)->get_type())
    {
        case isobus::FontAttributes::FontType::ISO8859_15: return vt_scene_renderer::EditorTextEncoding::ISO8859_15;
        case isobus::FontAttributes::FontType::ISO8859_2: return vt_scene_renderer::EditorTextEncoding::ISO8859_2;
        case isobus::FontAttributes::FontType::ISO8859_4: return vt_scene_renderer::EditorTextEncoding::ISO8859_4;
        case isobus::FontAttributes::FontType::ISO8859_5: return vt_scene_renderer::EditorTextEncoding::ISO8859_5;
        case isobus::FontAttributes::FontType::ISO8859_7: return vt_scene_renderer::EditorTextEncoding::ISO8859_7;
        default: return vt_scene_renderer::EditorTextEncoding::ISO8859_1;
    }
}

// Validation of an Input String by its Input Attributes or Extended Input
// Attributes (ISO 11783-6 B.8.3, B.14.5, B.14.6). Input Attributes apply only
// to an 8-bit value and Extended Input Attributes only to a WideString value;
// otherwise nothing is validated. The editor greys out and rejects the
// characters the operator may not enter. Characters already in the value stay
// (the norm restricts operator entry only), so the operator can delete them.
input_validation::Rules input_validation_rules(
    const std::shared_ptr<isobus::InputString> &input,
    const std::shared_ptr<isobus::VirtualTerminalServerManagedWorkingSet> &working_set,
    bool value_is_wide)
{
    const auto attributes = object_tree_lock::find(working_set, input->get_input_attributes());
    if (!attributes)
    {
        return {};
    }
    if (attributes->get_object_type() == isobus::VirtualTerminalObjectType::InputAttributes)
    {
        const auto input_attributes = std::static_pointer_cast<isobus::InputAttributes>(attributes);
        auto rules = input_validation::make_rules(false,
                                                  value_is_wide,
                                                  input_attributes->get_validation_type() ==
                                                      isobus::InputAttributes::ValidationType::ValidCharactersAreListed);
        rules.listed_codes = input_attributes->get_validation_string();
        return rules;
    }
    if (attributes->get_object_type() == isobus::VirtualTerminalObjectType::ExtendedInputAttributes)
    {
        const auto extended = std::static_pointer_cast<isobus::ExtendedInputAttributes>(attributes);
        auto rules = input_validation::make_rules(true,
                                                  value_is_wide,
                                                  extended->get_validation_type() ==
                                                      isobus::ExtendedInputAttributes::ValidationType::ValidCharactersAreListed);
        for (std::uint8_t index = 0; index < extended->get_number_of_code_planes(); ++index)
        {
            const std::uint8_t plane = extended->get_code_plane_number(index);
            for (const auto &range : extended->get_character_ranges(plane))
            {
                input_validation::add_range(rules, plane, range.firstCharacter, range.lastCharacter);
            }
        }
        return rules;
    }
    return {};
}

// The items of an Input List as its editor shows them
std::vector<vt_scene_renderer::EditorListItem> editor_list_items(
    const std::shared_ptr<isobus::InputList> &list,
    const std::shared_ptr<isobus::VirtualTerminalServerManagedWorkingSet> &working_set)
{
    using Type = isobus::VirtualTerminalObjectType;
    std::vector<vt_scene_renderer::EditorListItem> items;
    items.reserve(list->get_number_children());
    for (std::uint16_t index = 0; index < list->get_number_children(); ++index)
    {
        const auto child = object_tree_lock::find(working_set, list->get_child_id(index));
        vt_scene_renderer::EditorListItem item;
        item.object_id = child ? child->get_id() : isobus::NULL_OBJECT_ID;
        if (child && (child->get_object_type() == Type::OutputString))
        {
            const auto output = std::static_pointer_cast<isobus::OutputString>(child);
            {
                // Reads the variable objects of the output from the tree
                const object_tree_lock::Guard tree(working_set);
                item.label = output->displayed_value(working_set->get_object_tree());
            }
            item.object_id = isobus::NULL_OBJECT_ID;
            const auto attributes = object_tree_lock::find(working_set, output->get_font_attributes());
            if (attributes && (attributes->get_object_type() == Type::FontAttributes))
            {
                switch (std::static_pointer_cast<isobus::FontAttributes>(attributes)->get_type())
                {
                    case isobus::FontAttributes::FontType::ISO8859_15:
                        item.encoding = vt_scene_renderer::EditorTextEncoding::ISO8859_15;
                        break;
                    case isobus::FontAttributes::FontType::ISO8859_2:
                        item.encoding = vt_scene_renderer::EditorTextEncoding::ISO8859_2;
                        break;
                    case isobus::FontAttributes::FontType::ISO8859_4:
                        item.encoding = vt_scene_renderer::EditorTextEncoding::ISO8859_4;
                        break;
                    case isobus::FontAttributes::FontType::ISO8859_5:
                        item.encoding = vt_scene_renderer::EditorTextEncoding::ISO8859_5;
                        break;
                    case isobus::FontAttributes::FontType::ISO8859_7:
                        item.encoding = vt_scene_renderer::EditorTextEncoding::ISO8859_7;
                        break;
                    default:
                        break;
                }
            }
        }
        else if (child && (child->get_object_type() == Type::OutputNumber))
        {
            const auto number = std::static_pointer_cast<isobus::OutputNumber>(child);
            char label[40];
            std::snprintf(label,
                          sizeof(label),
                          "%.*f",
                          std::min<int>(number->get_number_of_decimals(), 7),
                          (static_cast<double>(number->get_value()) + number->get_offset()) * number->get_scale());
            if (vt_scene_renderer::get_terminal_settings().decimal_comma)
            {
                std::replace(label, label + std::strlen(label), '.', ',');
            }
            item.label = label;
            item.object_id = isobus::NULL_OBJECT_ID;
        }
        else if (!child)
        {
            char label[40];
            std::snprintf(label, sizeof(label), "POZYCJA %u", static_cast<unsigned>(index + 1U));
            item.label = label;
        }
        items.push_back(std::move(item));
    }
    return items;
}

// Change List Item (ISO 11783-6 F.42) and changes of the item objects reach
// an open list editor: it shows the items of the list as they are now.
void refresh_open_list_editor(const std::shared_ptr<isobus::VirtualTerminalServerManagedWorkingSet> &working_set)
{
    if (!working_set || !vt_scene_renderer::is_input_editor_open())
    {
        return;
    }
    const auto object = object_tree_lock::find(working_set, working_set->get_object_open_for_input());
    if (object && (object->get_object_type() == isobus::VirtualTerminalObjectType::InputList))
    {
        vt_scene_renderer::update_input_editor_list(client_name(working_set),
                                                    object->get_id(),
                                                    editor_list_items(std::static_pointer_cast<isobus::InputList>(object), working_set));
    }
}

bool open_input_editor(const std::shared_ptr<isobus::VTObject> &object,
                       const std::shared_ptr<isobus::VirtualTerminalServerManagedWorkingSet> &working_set,
                       bool opened_by_operator)
{
    if (!object || !working_set)
    {
        return false;
    }
    using Type = isobus::VirtualTerminalObjectType;
    switch (object->get_object_type())
    {
        case Type::InputNumber:
        {
            const auto input = std::static_pointer_cast<isobus::InputNumber>(object);
            const std::uint32_t raw_value = referenced_number_value(object, working_set, input->get_value());
            char value[48];
            std::snprintf(value,
                          sizeof(value),
                          "%.*f",
                          std::min<int>(input->get_number_of_decimals(), 7),
                          (static_cast<double>(raw_value) + input->get_offset()) * input->get_scale());
            if (vt_scene_renderer::get_terminal_settings().decimal_comma)
            {
                std::replace(value, value + std::strlen(value), '.', ',');
            }
            vt_scene_renderer::open_input_editor(vt_scene_renderer::InputEditorKind::Number,
                                                 object->get_id(),
                                                 value,
                                                 24,
                                                 {},
                                                 0,
                                                 vt_scene_renderer::EditorTextEncoding::ISO8859_1,
                                                 client_name(working_set));
            break;
        }
        case Type::InputString:
        {
            const auto input = std::static_pointer_cast<isobus::InputString>(object);
            std::string value = input->get_value();
            if (input->get_variable_reference() != isobus::NULL_OBJECT_ID)
            {
                const auto variable = object_tree_lock::find(working_set, input->get_variable_reference());
                if (variable && (variable->get_object_type() == Type::StringVariable))
                {
                    value = std::static_pointer_cast<isobus::StringVariable>(variable)->get_value();
                }
            }
            const auto encoding = editor_text_encoding(input, working_set, value);
            const auto validation = input_validation_rules(input, working_set, is_utf16_le(value));
            // Characters the field holds: one per byte, or per UTF-16 unit after the BOM.
            std::size_t maximum_length = value.size();
            if (is_utf16_le(value))
            {
                maximum_length = (value.size() - 2) / 2;
                value = text_edit::utf16_le_to_utf8(value);
            }
            vt_scene_renderer::open_input_editor(vt_scene_renderer::InputEditorKind::Text,
                                                 object->get_id(),
                                                 value,
                                                 (maximum_length == 0) ? 32 : maximum_length,
                                                 {},
                                                 0,
                                                 encoding,
                                                 client_name(working_set),
                                                 validation);
            break;
        }
        case Type::InputList:
        {
            const auto input = std::static_pointer_cast<isobus::InputList>(object);
            const auto items = editor_list_items(input, working_set);
            const auto selected = static_cast<std::uint16_t>(referenced_number_value(object,
                                                                                      working_set,
                                                                                      input->get_value()));
            vt_scene_renderer::open_input_editor(vt_scene_renderer::InputEditorKind::List,
                                                 object->get_id(),
                                                 "",
                                                 1,
                                                 items,
                                                 selected,
                                                 vt_scene_renderer::EditorTextEncoding::ISO8859_1,
                                                 client_name(working_set));
            break;
        }
        default:
            return false;
    }
    {
        std::lock_guard<std::mutex> lock(touch_mutex);
        editor_working_set = working_set;
    }
    // Opened by the Select Input Object command, the server has already
    // answered, focused it and run its selection macros (4.6.17 Table 5)
    if (opened_by_operator)
    {
        select_input_object(object, working_set);
    }
    working_set->set_object_open_for_input(object->get_id());
    render_displayed_working_set(working_set);
    return true;
}

// Select Input Object with option 0 (ISO 11783-6 F.6): the working set opens
// the input for data input, so the operator gets the editor. Runs in the
// server's update. The server has marked the object open for input; an
// object without an editor here (Input Boolean) stays only selected.
void open_input_by_command(const std::shared_ptr<isobus::VirtualTerminalServerManagedWorkingSet> &working_set,
                           std::uint16_t object_id)
{
    if (!working_set)
    {
        return;
    }
    if (!open_input_editor(object_tree_lock::find(working_set, object_id), working_set, false))
    {
        working_set->set_object_open_for_input(isobus::NULL_OBJECT_ID);
        ESP_LOGI(TAG, "Object %u selected; it has no data input editor", static_cast<unsigned>(object_id));
    }
}

bool commit_input_editor(const vt_scene_renderer::InputEditorResult &result,
                         const std::shared_ptr<isobus::VirtualTerminalServerManagedWorkingSet> &working_set)
{
    if (!working_set || !terminal_server)
    {
        return false;
    }
    working_set->set_object_open_for_input(isobus::NULL_OBJECT_ID);
    const auto object = object_tree_lock::find(working_set, result.object_id);
    if (!object)
    {
        return false;
    }
    const auto destination = working_set->get_control_function();
    bool changed = false;
    if (result.committed)
    {
        terminal_server->process_operator_macro(object, isobus::EventID::OnEntryOfAValue, working_set);
        if (result.kind == vt_scene_renderer::InputEditorKind::Number)
        {
            const auto input = std::static_pointer_cast<isobus::InputNumber>(object);
            std::string normalized = result.value;
            std::replace(normalized.begin(), normalized.end(), ',', '.');
            char *end = nullptr;
            const double displayed = std::strtod(normalized.c_str(), &end);
            if ((end != normalized.c_str()) && std::isfinite(displayed) && (std::fabs(input->get_scale()) > 1.0e-12))
            {
                const auto calculated = static_cast<std::int64_t>(std::llround(displayed / input->get_scale() - input->get_offset()));
                const auto raw = static_cast<std::uint32_t>(std::clamp<std::int64_t>(calculated,
                                                                                   input->get_minimum_value(),
                                                                                   input->get_maximum_value()));
                auto value_object = object;
                std::uint32_t previous = input->get_value();
                if (input->get_variable_reference() != isobus::NULL_OBJECT_ID)
                {
                    const auto variable = object_tree_lock::find(working_set, input->get_variable_reference());
                    if (variable && (variable->get_object_type() == isobus::VirtualTerminalObjectType::NumberVariable))
                    {
                        value_object = variable;
                        const auto number_variable = std::static_pointer_cast<isobus::NumberVariable>(variable);
                        previous = number_variable->get_value();
                        number_variable->set_value(raw);
                    }
                }
                if (value_object == object)
                {
                    input->set_value(raw);
                }
                changed = previous != raw;
                terminal_server->send_change_numeric_value_message(value_object->get_id(), raw, destination);
                terminal_server->process_operator_macro(value_object, isobus::EventID::OnChangeValue, working_set);
            }
        }
        else if (result.kind == vt_scene_renderer::InputEditorKind::List)
        {
            const auto input = std::static_pointer_cast<isobus::InputList>(object);
            auto value_object = object;
            std::uint32_t previous = input->get_value();
            if (input->get_variable_reference() != isobus::NULL_OBJECT_ID)
            {
                const auto variable = object_tree_lock::find(working_set, input->get_variable_reference());
                if (variable && (variable->get_object_type() == isobus::VirtualTerminalObjectType::NumberVariable))
                {
                    value_object = variable;
                    const auto number_variable = std::static_pointer_cast<isobus::NumberVariable>(variable);
                    previous = number_variable->get_value();
                    number_variable->set_value(result.selected_index);
                }
            }
            if (value_object == object)
            {
                input->set_value(static_cast<std::uint8_t>(result.selected_index));
            }
            changed = previous != result.selected_index;
            terminal_server->send_change_numeric_value_message(value_object->get_id(), result.selected_index, destination);
            terminal_server->process_operator_macro(value_object, isobus::EventID::OnChangeValue, working_set);
        }
        else if (result.kind == vt_scene_renderer::InputEditorKind::Text)
        {
            const auto input = std::static_pointer_cast<isobus::InputString>(object);
            auto value_object = object;
            std::string previous = input->get_value();
            if (input->get_variable_reference() != isobus::NULL_OBJECT_ID)
            {
                const auto variable = object_tree_lock::find(working_set, input->get_variable_reference());
                if (variable && (variable->get_object_type() == isobus::VirtualTerminalObjectType::StringVariable))
                {
                    value_object = variable;
                    const auto string_variable = std::static_pointer_cast<isobus::StringVariable>(variable);
                    previous = string_variable->get_value();
                }
            }
            std::string value = is_utf16_le(previous) ?
                                    text_edit::utf8_to_utf16_le(result.value, previous.size()) :
                                    result.value;
            if (!is_utf16_le(previous))
            {
                value.resize(previous.size(), ' ');
            }
            if (value_object == object)
            {
                input->set_value(value);
            }
            else
            {
                std::static_pointer_cast<isobus::StringVariable>(value_object)->set_value(value);
            }
            changed = previous != value;
            terminal_server->send_change_string_value_message(value_object->get_id(), value, destination);
            terminal_server->process_operator_macro(value_object, isobus::EventID::OnChangeValue, working_set);
        }
        if (changed)
        {
            terminal_server->process_operator_macro(object, isobus::EventID::OnEntryOfANewValue, working_set);
        }
    }
    else if (result.cancelled)
    {
        // Operator ESC: tell the working set and run its On ESC macro
        terminal_server->send_esc_message(object->get_id(), 0, destination);
        terminal_server->process_operator_macro(object, isobus::EventID::OnESC, working_set);
    }
    deselect_input_object(object, working_set);
    render_displayed_working_set(working_set);
    return result.committed;
}
#endif

// Long press on the MENU strip = screenshot onto the USB stick. While the VT
// screen is shown, the MENU strip therefore opens the menu on release, and a
// press of at least SCREENSHOT_PRESS_MS takes a screenshot of the unchanged
// screen instead.
constexpr std::uint32_t SCREENSHOT_PRESS_MS = 1000;
std::atomic<bool> menu_press_pending{ false };
std::atomic<bool> menu_press_replay{ false };
std::int64_t menu_press_started_us = 0;
std::uint16_t menu_press_x = 0;
std::uint16_t menu_press_y = 0;

// Pointing Event (ISO 11783-6 H.6): a touch on the data mask of the shown
// working set that hits no button, key or input field goes to its master as
// data mask pixels, with the touch state from VT version 4 on.
struct PointingTouch
{
    std::weak_ptr<isobus::VirtualTerminalServerManagedWorkingSet> working_set;
    std::uint16_t x = 0;
    std::uint16_t y = 0;
    std::uint16_t mask = isobus::NULL_OBJECT_ID;
    bool active = false;
    std::uint32_t last_sent_ms = 0;
};
PointingTouch pointing_touch;

bool send_pointing_event(isobus::VirtualTerminalBase::KeyActivationCode state, const PointingTouch &touch)
{
    const auto working_set = touch.working_set.lock();
    const auto destination = working_set ? working_set->get_control_function() : nullptr;
    return terminal_server && destination &&
           terminal_server->send_pointing_event_message(state, touch.x, touch.y, touch.mask, destination);
}

bool send_pointing_press(std::uint16_t x, std::uint16_t y)
{
    PointingTouch touch;
    if (user_layout::is_open() || !vt_scene_renderer::data_mask_position(x, y, touch.x, touch.y))
    {
        return false;
    }
    std::shared_ptr<isobus::VirtualTerminalServerManagedWorkingSet> working_set;
    {
        std::lock_guard<std::mutex> lock(touch_mutex);
        working_set = rendered_working_set.lock();
    }
    // Kept: update() can delete the pool before the mask is read
    const auto working_set_object = object_tree_lock::working_set_object(working_set);
    if (!working_set_object || (working_set_object->get_object_type() != isobus::VirtualTerminalObjectType::WorkingSet))
    {
        return false;
    }
    touch.working_set = working_set;
    // Operator input unlocks a locked mask first (ISO 11783-6 F.46, F.47 bit 6)
    if (terminal_server)
    {
        terminal_server->release_mask_lock_for_operator(working_set);
    }
    touch.mask = std::static_pointer_cast<isobus::WorkingSet>(working_set_object)->get_active_mask();
    // Alarm Masks give no Pointing Events from VT version 6 on (4.6.23)
    const auto mask = object_tree_lock::find(working_set, touch.mask);
    if (terminal_server && (terminal_server->get_version() >= isobus::VirtualTerminalBase::VTVersion::Version6) && mask &&
        (mask->get_object_type() == isobus::VirtualTerminalObjectType::AlarmMask))
    {
        return false;
    }
    touch.active = true;
    touch.last_sent_ms = isobus::SystemTiming::get_timestamp_ms();
    const bool sent = send_pointing_event(isobus::VirtualTerminalBase::KeyActivationCode::ButtonPressedOrLatched, touch);
    ESP_LOGI(TAG, "Pointing event pressed at %u,%u (mask %u) sent=%u",
             static_cast<unsigned>(touch.x), static_cast<unsigned>(touch.y),
             static_cast<unsigned>(touch.mask), sent ? 1U : 0U);
    {
        std::lock_guard<std::mutex> lock(touch_mutex);
        pointing_touch = touch;
    }
    return true;
}

// From VT version 7 on, a touch that leaves the mask, or whose mask goes off
// the screen, is aborted at its last position; the rest of the touch is
// ignored. Older working sets don't know the state and get the release.
bool abort_lost_pointing_touch(bool moved, std::uint16_t x, std::uint16_t y)
{
    if (!terminal_server || (terminal_server->get_version() < isobus::VirtualTerminalBase::VTVersion::Version7))
    {
        return false;
    }
    PointingTouch touch;
    std::shared_ptr<isobus::VirtualTerminalServerManagedWorkingSet> shown;
    {
        std::lock_guard<std::mutex> lock(touch_mutex);
        touch = pointing_touch;
        shown = rendered_working_set.lock();
    }
    const auto working_set = touch.working_set.lock();
    if (!touch.active || !working_set || (working_set->get_working_set_version() < 7) || (working_set->get_working_set_version() == 0xFF))
    {
        return false;
    }
    const auto object = working_set->get_working_set_object();
    std::uint16_t mask_x = 0;
    std::uint16_t mask_y = 0;
    const bool mask_shown = (shown == working_set) && object &&
                            (std::static_pointer_cast<isobus::WorkingSet>(object)->get_active_mask() == touch.mask);
    if (mask_shown && (!moved || vt_scene_renderer::data_mask_position(x, y, mask_x, mask_y)))
    {
        return false;
    }
    {
        // The release can have come in between
        std::lock_guard<std::mutex> lock(touch_mutex);
        if (!pointing_touch.active)
        {
            return false;
        }
        pointing_touch = {};
    }
    send_pointing_event(isobus::VirtualTerminalBase::KeyActivationCode::ButtonPressAborted, touch);
    return true;
}

// While the finger stays down, "held" every 200 ms (4.6.23, H.6); the
// working set treats a gap over 300 ms as a release. The terminal reports no
// drag support (Get Hardware byte 4 bits 6/7), so every state carries the
// press position.
void service_pointing_still_held()
{
    if (abort_lost_pointing_touch(false, 0, 0))
    {
        return;
    }
    PointingTouch touch;
    {
        std::lock_guard<std::mutex> lock(touch_mutex);
        if (!pointing_touch.active ||
            !isobus::SystemTiming::time_expired_ms(pointing_touch.last_sent_ms, KEY_STILL_HELD_INTERVAL_MS))
        {
            return;
        }
        pointing_touch.last_sent_ms = isobus::SystemTiming::get_timestamp_ms();
        touch = pointing_touch;
    }
    send_pointing_event(isobus::VirtualTerminalBase::KeyActivationCode::ButtonStillHeld, touch);
}

void send_pointing_release()
{
    PointingTouch touch;
    {
        std::lock_guard<std::mutex> lock(touch_mutex);
        touch = pointing_touch;
        pointing_touch = {};
    }
    if (touch.active)
    {
        send_pointing_event(isobus::VirtualTerminalBase::KeyActivationCode::ButtonUnlatchedOrReleased, touch);
    }
}

// Fields of the screenshot settings page, edited with the local text editor
enum class CaptureField : std::uint16_t
{
    WifiSsid,
    WifiPassword,
    ShareUrl,
    ShareUser,
    SharePassword,
    WifiNetworkList, ///< List of the networks found by the scan
};

void open_capture_field_editor(CaptureField field);

// Set while a Wi-Fi scan for the network list runs; the list opens when it ends
std::atomic<bool> wifi_scan_pending{ false };
std::vector<std::string> offered_networks;

void open_wifi_network_list()
{
    offered_networks = network_share::scan_results();
    if (offered_networks.empty())
    {
        // Only the notice, so the operator sees it; "Change" scans again
        vt_scene_renderer::set_notice(ui_text::Id::NoticeWifiNoneFound);
        return;
    }
    std::vector<std::string> items = offered_networks;
    items.push_back(ui_text::get(ui_text::Id::CaptureWifiManual));
    vt_scene_renderer::open_local_list_editor(static_cast<std::uint16_t>(CaptureField::WifiNetworkList),
                                              ui_text::get(ui_text::Id::CaptureWifiNetwork), items);
}

// Called about once a second: opens the network list when the scan has ended.
// Returns true if the screen has to be drawn again.
bool service_wifi_scan()
{
    if (!wifi_scan_pending.load())
    {
        return false;
    }
    const auto scan = network_share::scan_state();
    if ((scan == network_share::ScanState::Scanning) || (scan == network_share::ScanState::Idle))
    {
        return false;
    }
    wifi_scan_pending.store(false);
    if (vt_scene_renderer::is_menu_open() && !vt_scene_renderer::is_input_editor_open())
    {
        open_wifi_network_list();
    }
    return true;
}

void open_capture_field_editor(CaptureField field)
{
    auto settings = screen_capture::get_settings();
    struct Editable
    {
        ui_text::Id label;
        std::string value;
        std::size_t maximum_length;
    };
    const Editable editable = (field == CaptureField::WifiSsid)     ? Editable{ ui_text::Id::CaptureWifiNetwork, settings.network.wifi_ssid, 32 } :
                              (field == CaptureField::WifiPassword) ? Editable{ ui_text::Id::CaptureWifiPassword, settings.network.wifi_password, 63 } :
                              (field == CaptureField::ShareUrl)     ? Editable{ ui_text::Id::CaptureShareAddress, settings.network.url, 200 } :
                              (field == CaptureField::ShareUser)    ? Editable{ ui_text::Id::CaptureShareUser, settings.network.user, 64 } :
                                                                      Editable{ ui_text::Id::CaptureSharePassword, settings.network.password, 64 };
    vt_scene_renderer::open_local_text_editor(static_cast<std::uint16_t>(field), ui_text::get(editable.label),
                                              editable.value, editable.maximum_length);
}

void apply_local_field(std::uint16_t field, const std::string &value, std::uint16_t selected_index)
{
    auto settings = screen_capture::get_settings();
    switch (static_cast<CaptureField>(field))
    {
        case CaptureField::WifiNetworkList:
            if (selected_index >= offered_networks.size())
            {
                // "Enter name ..."
                open_capture_field_editor(CaptureField::WifiSsid);
                return;
            }
            settings.network.wifi_ssid = offered_networks[selected_index];
            break;
        case CaptureField::WifiSsid:
            settings.network.wifi_ssid = value;
            break;
        case CaptureField::WifiPassword:
            settings.network.wifi_password = value;
            break;
        case CaptureField::ShareUrl:
            settings.network.url = value;
            break;
        case CaptureField::ShareUser:
            settings.network.user = value;
            break;
        case CaptureField::SharePassword:
            settings.network.password = value;
            break;
        default:
            return;
    }
    vt_scene_renderer::set_notice(screen_capture::set_settings(settings) ? ui_text::Id::NoticeCaptureSaved :
                                                                           ui_text::Id::NoticeCaptureFailed);
}

#if ISOVT_ENABLE_AGISOSTACK
namespace
{
// There is one press at a time: while a finger is down the keypad is ignored
// and the other way round. The one that began the press also ends it.
enum class PressSource : std::uint8_t
{
    None,
    Touch,
    Keypad,
};
std::atomic<PressSource> press_source{ PressSource::None };
std::atomic<int> pressed_soft_key{ 0 }; // 1 to 12, 0 for none

bool begin_press(PressSource source)
{
    auto expected = PressSource::None;
    return press_source.compare_exchange_strong(expected, source) || (expected == source);
}
}
#endif

static bool press_at(std::uint16_t x, std::uint16_t y)
{
#if ISOVT_ENABLE_AGISOSTACK
    if (vt_view::handle_alert_touch(x, y))
    {
        if (!vt_view::is_alert_open())
        {
            // Acknowledged: redraw what the box covered
            vt_scene_renderer::request_full_redraw();
            render_working_set(terminal_server ? terminal_server->get_ui_active_working_set() : nullptr);
        }
        return true;
    }
    auto target = vt_scene_renderer::hit_test(x, y);
    if ((target.kind == vt_scene_renderer::HitKind::None) &&
        vt_view::is_idle_menu_touch(x, y))
    {
        target.kind = vt_scene_renderer::HitKind::Terminal;
        target.terminal_action = vt_scene_renderer::TerminalAction::ToggleMenu;
    }
    if (target.kind == vt_scene_renderer::HitKind::Editor)
    {
        std::shared_ptr<isobus::VirtualTerminalServerManagedWorkingSet> working_set;
        {
            std::lock_guard<std::mutex> lock(touch_mutex);
            working_set = editor_working_set.lock();
            if (!working_set)
            {
                working_set = rendered_working_set.lock();
            }
            pressed_target = {};
        }
        const auto result = vt_scene_renderer::apply_editor_action(target.editor_action,
                                                                   target.editor_character,
                                                                   target.editor_index);
        if (result.local)
        {
            if (result.committed)
            {
                apply_local_field(result.object_id, result.value, result.selected_index);
            }
            render_working_set(terminal_server ? terminal_server->get_ui_active_working_set() : nullptr);
        }
        else if (result.committed || result.cancelled)
        {
            commit_input_editor(result, working_set);
        }
        else
        {
            render_displayed_working_set(working_set);
        }
        return result.handled;
    }
    if (target.kind == vt_scene_renderer::HitKind::None)
    {
        return send_pointing_press(x, y);
    }
    if ((target.kind == vt_scene_renderer::HitKind::Terminal) &&
        (target.terminal_action == vt_scene_renderer::TerminalAction::ToggleMenu) &&
        !vt_scene_renderer::is_menu_open() && screen_capture::is_supported() &&
        !menu_press_replay.load())
    {
        menu_press_started_us = esp_timer_get_time();
        menu_press_x = x;
        menu_press_y = y;
        menu_press_pending.store(true);
        return true;
    }
    if (target.kind == vt_scene_renderer::HitKind::Terminal)
    {
        const auto working_set = terminal_server ? terminal_server->get_ui_active_working_set() : nullptr;
        const bool menu_was_open = vt_scene_renderer::is_menu_open();
        // The working set the menu was opened over, for the actions on it
        const std::uint64_t menu_hidden_name = menu_hidden_working_set.load();
        const auto menu_working_set = working_set ? working_set :
                                      (terminal_server && (menu_hidden_name != 0)) ? terminal_server->find_working_set(menu_hidden_name) :
                                                                                       nullptr;
        bool result = true;
        switch (target.terminal_action)
        {
            case vt_scene_renderer::TerminalAction::CycleLanguage:
            case vt_scene_renderer::TerminalAction::CycleDateFormat:
            case vt_scene_renderer::TerminalAction::ToggleTimeFormat:
            case vt_scene_renderer::TerminalAction::ToggleDecimalSymbol:
            case vt_scene_renderer::TerminalAction::ToggleUnits:
            case vt_scene_renderer::TerminalAction::UnitsPresetMetric:
            case vt_scene_renderer::TerminalAction::UnitsPresetImperial:
            case vt_scene_renderer::TerminalAction::UnitsPresetUs:
            case vt_scene_renderer::TerminalAction::CycleUnitDistance:
            case vt_scene_renderer::TerminalAction::CycleUnitArea:
            case vt_scene_renderer::TerminalAction::CycleUnitVolume:
            case vt_scene_renderer::TerminalAction::CycleUnitMass:
            case vt_scene_renderer::TerminalAction::CycleUnitTemperature:
            case vt_scene_renderer::TerminalAction::CycleUnitPressure:
            case vt_scene_renderer::TerminalAction::CycleUnitForce:
            case vt_scene_renderer::TerminalAction::CycleUnitGeneric:
            case vt_scene_renderer::TerminalAction::PickerSelect:
            {
                vt_scene_renderer::apply_terminal_action(target.terminal_action, target.picker_value);
                const bool saved = save_terminal_settings();
                result = !terminal_server || configure_language_and_units(true);
                vt_scene_renderer::set_notice((result && saved) ? ui_text::Id::NoticeSettingsSent :
                                                                    ui_text::Id::NoticeSettingsFailed);
                break;
            }
            case vt_scene_renderer::TerminalAction::CycleTerminalNumber:
                vt_scene_renderer::apply_terminal_action(target.terminal_action);
                result = save_terminal_settings();
                vt_scene_renderer::set_notice(result ? ui_text::Id::NoticeVtNumberSaved :
                                                        ui_text::Id::NoticeVtNumberFailed);
                break;
            case vt_scene_renderer::TerminalAction::ToggleDiagnostics:
                vt_scene_renderer::apply_terminal_action(target.terminal_action);
                result = save_terminal_settings();
                vt_scene_renderer::set_notice(result ? ui_text::Id::NoticeDiagnosticsSaved :
                                                        ui_text::Id::NoticeDiagnosticsFailed);
                break;
            case vt_scene_renderer::TerminalAction::CycleDataMaskSize:
            case vt_scene_renderer::TerminalAction::CycleSoftKeySize:
                vt_scene_renderer::apply_terminal_action(target.terminal_action);
                result = save_terminal_settings();
                if (result)
                {
                    result = object_pool_store::erase_all();
                }
                vt_scene_renderer::set_notice(result ? ui_text::Id::NoticeAreaSaved :
                                                        ui_text::Id::NoticeAreaFailed);
                break;
            case vt_scene_renderer::TerminalAction::ToggleMaskScale:
                vt_scene_renderer::apply_terminal_action(target.terminal_action);
                result = save_terminal_settings();
                break;
            case vt_scene_renderer::TerminalAction::DecreaseControlVolume:
            case vt_scene_renderer::TerminalAction::IncreaseControlVolume:
            case vt_scene_renderer::TerminalAction::DecreaseAlarmVolume:
            case vt_scene_renderer::TerminalAction::IncreaseAlarmVolume:
            case vt_scene_renderer::TerminalAction::ToggleAudioMute:
            {
                vt_scene_renderer::apply_terminal_action(target.terminal_action);
                const auto settings = vt_scene_renderer::get_terminal_settings();
                vt_audio::set_control_volume(settings.control_volume);
                vt_audio::set_alarm_volume(settings.alarm_volume);
                vt_audio::set_muted(settings.audio_muted);
                result = save_terminal_settings();
                vt_scene_renderer::set_notice(result ? ui_text::Id::NoticeAudioSaved : ui_text::Id::NoticeAudioFailed);
                break;
            }
            case vt_scene_renderer::TerminalAction::DecreaseKeyLight:
            case vt_scene_renderer::TerminalAction::IncreaseKeyLight:
            case vt_scene_renderer::TerminalAction::DecreaseStripLight:
            case vt_scene_renderer::TerminalAction::IncreaseStripLight:
                vt_scene_renderer::apply_terminal_action(target.terminal_action);
                result = save_terminal_settings();
                vt_scene_renderer::set_notice(result ? ui_text::Id::NoticeLightSaved : ui_text::Id::NoticeLightFailed);
                break;
#if CONFIG_ISOVT_KEYPAD
            case vt_scene_renderer::TerminalAction::SetLightTest:
                keypad::set_light_test(static_cast<keypad::LightTest>(target.picker_value));
                break;
#endif
            case vt_scene_renderer::TerminalAction::SelectVtVersion:
                vt_scene_renderer::apply_terminal_action(target.terminal_action, target.picker_value);
                result = save_terminal_settings();
                vt_scene_renderer::set_notice(result ? ui_text::Id::NoticeVtVersionSaved :
                                                        ui_text::Id::NoticeVtVersionFailed);
                break;
            case vt_scene_renderer::TerminalAction::TestControlAudio:
                vt_audio::play_test_control();
                vt_scene_renderer::set_notice(vt_audio::is_muted() ? ui_text::Id::NoticeMuted : ui_text::Id::TestSignal);
                break;
            case vt_scene_renderer::TerminalAction::TakeScreenshot:
                // Close the menu first, so the screenshot shows the working set
                if (!screen_capture::is_media_ready())
                {
                    vt_scene_renderer::set_notice((screen_capture::get_settings().target == screen_capture::Target::NetworkShare) ?
                                                      ui_text::Id::NoticeScreenshotNoShare :
                                                      ui_text::Id::NoticeScreenshotNoStick);
                }
                else if (screen_capture::request(1000, nullptr))
                {
                    vt_scene_renderer::apply_terminal_action(vt_scene_renderer::TerminalAction::ToggleMenu);
                }
                else
                {
                    vt_scene_renderer::set_notice(ui_text::Id::NoticeScreenshotBusy);
                }
                break;
            case vt_scene_renderer::TerminalAction::SelectCaptureUsb:
            case vt_scene_renderer::TerminalAction::SelectCaptureNetwork:
            {
                auto settings = screen_capture::get_settings();
                settings.target = (target.terminal_action == vt_scene_renderer::TerminalAction::SelectCaptureNetwork) ?
                                      screen_capture::Target::NetworkShare :
                                      screen_capture::Target::UsbStick;
                result = screen_capture::set_settings(settings);
                vt_scene_renderer::set_notice(result ? ui_text::Id::NoticeCaptureSaved : ui_text::Id::NoticeCaptureFailed);
                break;
            }
            case vt_scene_renderer::TerminalAction::EditCaptureWifiSsid:
                if (network_share::is_supported())
                {
                    // The list of networks opens when the scan has ended
                    wifi_scan_pending.store(true);
                    network_share::request_scan();
                    vt_scene_renderer::set_notice(ui_text::Id::NoticeWifiScanning);
                }
                else
                {
                    open_capture_field_editor(CaptureField::WifiSsid);
                }
                break;
            case vt_scene_renderer::TerminalAction::EditCaptureWifiPassword:
                open_capture_field_editor(CaptureField::WifiPassword);
                break;
            case vt_scene_renderer::TerminalAction::EditCaptureShareUrl:
                open_capture_field_editor(CaptureField::ShareUrl);
                break;
            case vt_scene_renderer::TerminalAction::EditCaptureShareUser:
                open_capture_field_editor(CaptureField::ShareUser);
                break;
            case vt_scene_renderer::TerminalAction::EditCaptureSharePassword:
                open_capture_field_editor(CaptureField::SharePassword);
                break;
            case vt_scene_renderer::TerminalAction::TestAlarmAudio:
                vt_audio::play_test_alarm();
                vt_scene_renderer::set_notice(vt_audio::is_muted() ? ui_text::Id::NoticeMuted : ui_text::Id::TestAlarm);
                break;
            case vt_scene_renderer::TerminalAction::ResetIsobusAddress:
                result = reset_stored_terminal_address();
                vt_scene_renderer::set_notice(result ? ui_text::Id::NoticeAddressReset : ui_text::Id::NoticeAddressResetFailed);
                break;
            case vt_scene_renderer::TerminalAction::RefreshNetwork:
                result = can_monitor::request_address_claims();
                vt_scene_renderer::set_notice(result ? ui_text::Id::NoticeRefreshStarted : ui_text::Id::NoticeRefreshFailed);
                break;
            case vt_scene_renderer::TerminalAction::EraseActivePool:
                result = menu_working_set && object_pool_store::erase_all(client_name(menu_working_set));
                vt_scene_renderer::set_notice(result ? ui_text::Id::NoticeActivePoolDeleted : ui_text::Id::NoticeActivePoolFailed);
                break;
            case vt_scene_renderer::TerminalAction::EraseAllPools:
                result = object_pool_store::erase_all();
                vt_scene_renderer::set_notice(result ? ui_text::Id::NoticeAllPoolsDeleted : ui_text::Id::NoticeAllPoolsFailed);
                break;
            case vt_scene_renderer::TerminalAction::ClearAuxAssignments:
                result = menu_working_set && menu_working_set->get_control_function() &&
                         aux_n::unassign_all(menu_working_set->get_control_function(), true);
                vt_scene_renderer::set_notice(result ? ui_text::Id::NoticeAuxUnassignAllSent : ui_text::Id::NoticeAuxUnassignAllFailed);
                break;
            case vt_scene_renderer::TerminalAction::UnassignSelectedAux:
                result = aux_n::unassign_selected();
                vt_scene_renderer::set_notice(result ? ui_text::Id::NoticeAuxUnassignSent :
                                                        ui_text::Id::NoticeAuxSelectFirst);
                break;
            case vt_scene_renderer::TerminalAction::UserLayoutPickerSelect:
                result = vt_scene_renderer::apply_user_layout_selection(target.working_set_name, target.object_id);
                break;
            case vt_scene_renderer::TerminalAction::ToggleAuxLearn:
            {
                const auto aux = aux_n::get_catalog();
                if (aux.learning)
                {
                    aux_n::cancel_learning();
                    result = true;
                    vt_scene_renderer::set_notice(ui_text::Id::NoticeAuxLearnCancelled);
                }
                else
                {
                    result = aux_n::begin_learning();
                    vt_scene_renderer::set_notice(result ? ui_text::Id::NoticeAuxMoveInput :
                                                            ui_text::Id::NoticeAuxLearnFailed);
                }
                break;
            }
            default:
                vt_scene_renderer::apply_terminal_action(target.terminal_action, target.picker_value);
                break;
        }
        // Mapping changes of the User-Layout screen are kept in NVS (4.7.4, 4.7.9).
        user_layout::save_if_changed();
        // Closing the menu without a working set shows the status screen again;
        // the screenshot button closes the menu too
        const bool menu_closed = menu_was_open && !vt_scene_renderer::is_menu_open();
        if (((target.terminal_action == vt_scene_renderer::TerminalAction::ToggleMenu) ||
             (target.terminal_action == vt_scene_renderer::TerminalAction::TakeScreenshot)) &&
            menu_closed && !working_set && !user_layout::is_open())
        {
            vt_scene_renderer::clear();
            return result;
        }
        render_working_set(working_set);
        return result;
    }
    if ((target.kind == vt_scene_renderer::HitKind::AuxFunction) ||
        (target.kind == vt_scene_renderer::HitKind::AuxInput))
    {
        const auto protocol = target.aux_protocol == static_cast<std::uint8_t>(aux_n::Protocol::LegacyType1) ?
                                  aux_n::Protocol::LegacyType1 : aux_n::Protocol::Type2;
        bool result = false;
        if (target.kind == vt_scene_renderer::HitKind::AuxFunction)
        {
            result = aux_n::select_function(protocol, target.working_set_name, target.object_id);
            vt_scene_renderer::set_notice(result ? ui_text::Id::NoticeAuxFunctionSelected :
                                                   ui_text::Id::NoticeAuxFunctionFailed);
        }
        else
        {
            result = aux_n::assign_selected(protocol, target.working_set_name, target.object_id);
            vt_scene_renderer::set_notice(result ? ui_text::Id::NoticeAuxAssignmentSent :
                                                   ui_text::Id::NoticeAuxAssignmentFailed);
        }
        render_working_set(terminal_server ? terminal_server->get_ui_active_working_set() : nullptr);
        return result;
    }
    if (target.kind == vt_scene_renderer::HitKind::WorkingSet)
    {
        if (!terminal_server)
        {
            return false;
        }
        const ui_text::Text suspension = vt_scene_renderer::working_set_suspension(target.working_set_name);
        if (suspension)
        {
            // A suspended working set has no pool to show: tell why instead
            show_alert_on_top(suspension, terminal_server->get_ui_active_working_set());
            return true;
        }
        vt_scene_renderer::close_menu();
        pending_working_set_selection.store(target.working_set_name);
        std::lock_guard<std::mutex> lock(touch_mutex);
        pressed_target = target;
        return true;
    }

    std::shared_ptr<isobus::VirtualTerminalServerManagedWorkingSet> working_set;
    {
        std::lock_guard<std::mutex> lock(touch_mutex);
        working_set = rendered_working_set.lock();
        pressed_target = {};
    }
    // On the User-Layout screen and in external objects each target names the
    // working set it belongs to.
    if ((target.working_set_name != 0) && terminal_server)
    {
        working_set = terminal_server->find_working_set(target.working_set_name);
    }
    if (!working_set || !working_set->get_control_function())
    {
        return false;
    }

    const auto destination = working_set->get_control_function();
    bool sent = false;
    switch (target.kind)
    {
        case vt_scene_renderer::HitKind::Button:
        case vt_scene_renderer::HitKind::SoftKey:
        case vt_scene_renderer::HitKind::Input:
        case vt_scene_renderer::HitKind::InputList:
        case vt_scene_renderer::HitKind::InputBoolean:
            // Operator input unlocks a locked mask first (ISO 11783-6 F.46, F.47 bit 6)
            terminal_server->release_mask_lock_for_operator(working_set);
            if (target.working_set_name != 0)
            {
                // An external object is shown in the mask of another working set
                terminal_server->release_mask_lock_for_operator(terminal_server->get_ui_active_working_set());
            }
            break;

        default:
            break;
    }
    switch (target.kind)
    {
        case vt_scene_renderer::HitKind::Button:
            sent = terminal_server->send_button_activation_message(
                isobus::VirtualTerminalBase::KeyActivationCode::ButtonPressedOrLatched,
                target.object_id,
                target.parent_id,
                target.key_code,
                destination);
            if (sent)
            {
                const auto object = object_tree_lock::find(working_set, target.object_id);
                if (object)
                {
                    terminal_server->process_operator_macro(object, isobus::EventID::OnKeyPress, working_set);
                }
            }
            break;

        case vt_scene_renderer::HitKind::SoftKey:
            sent = terminal_server->send_soft_key_activation_message(
                isobus::VirtualTerminalBase::KeyActivationCode::ButtonPressedOrLatched,
                target.object_id,
                target.parent_id,
                target.key_code,
                destination);
            ESP_LOGD(TAG,
                     "Soft key press: object=%u mask=%u code=%u sent=%u",
                     static_cast<unsigned>(target.object_id),
                     static_cast<unsigned>(target.parent_id),
                     static_cast<unsigned>(target.key_code),
                     sent ? 1U : 0U);
            if (sent)
            {
                const auto object = object_tree_lock::find(working_set, target.object_id);
                if (object)
                {
                    terminal_server->process_operator_macro(object, isobus::EventID::OnKeyPress, working_set);
                }
            }
            break;

        case vt_scene_renderer::HitKind::Input:
        case vt_scene_renderer::HitKind::InputList:
            sent = open_input_editor(object_tree_lock::find(working_set, target.object_id), working_set, true);
            break;

        case vt_scene_renderer::HitKind::InputBoolean:
        {
            const auto object = object_tree_lock::find(working_set, target.object_id);
            if ((object != nullptr) && (object->get_object_type() == isobus::VirtualTerminalObjectType::InputBoolean))
            {
                const auto input = std::static_pointer_cast<isobus::InputBoolean>(object);
                auto value_object = object;
                std::uint32_t previous_value = input->get_value();
                if (input->get_variable_reference() != isobus::NULL_OBJECT_ID)
                {
                    const auto variable = object_tree_lock::find(working_set, input->get_variable_reference());
                    if (variable && (variable->get_object_type() == isobus::VirtualTerminalObjectType::NumberVariable))
                    {
                        value_object = variable;
                        previous_value = std::static_pointer_cast<isobus::NumberVariable>(variable)->get_value();
                    }
                }
                const std::uint32_t next_value = previous_value == 0U ? 1U : 0U;
                terminal_server->process_operator_macro(input, isobus::EventID::OnEntryOfAValue, working_set);
                terminal_server->process_operator_macro(input, isobus::EventID::OnEntryOfANewValue, working_set);
                sent = terminal_server->send_change_numeric_value_message(value_object->get_id(), next_value, destination);
                if (sent)
                {
                    if (value_object == object)
                    {
                        input->set_value(static_cast<std::uint8_t>(next_value));
                    }
                    else
                    {
                        std::static_pointer_cast<isobus::NumberVariable>(value_object)->set_value(next_value);
                    }
                    terminal_server->process_operator_macro(value_object, isobus::EventID::OnChangeValue, working_set);
                    render_displayed_working_set(working_set);
                }
            }
            break;
        }

        case vt_scene_renderer::HitKind::WorkingSet:
        case vt_scene_renderer::HitKind::Terminal:
        case vt_scene_renderer::HitKind::Editor:
        case vt_scene_renderer::HitKind::AuxFunction:
        case vt_scene_renderer::HitKind::AuxInput:
        case vt_scene_renderer::HitKind::None:
            break;
    }

    if (sent && ((target.kind == vt_scene_renderer::HitKind::Button) ||
                 (target.kind == vt_scene_renderer::HitKind::SoftKey)))
    {
        {
            std::lock_guard<std::mutex> lock(touch_mutex);
            pressed_target = target;
            pressed_working_set = working_set;
            touch_x = x;
            touch_y = y;
            last_key_held_timestamp_ms = isobus::SystemTiming::get_timestamp_ms();
        }
        // Show the operator that the Button or Key is held.
        vt_scene_renderer::set_pressed_object(target.object_id, target.working_set_name);
        render_displayed_working_set(working_set);
    }
    return sent;
#else
    (void)x;
    (void)y;
    return false;
#endif
}

#if ISOVT_ENABLE_AGISOSTACK
// Ends the press of a Button or Key once: released, or aborted (ISO 11783-6
// H.2, H.4). Nothing more is sent until the next touch.
void finish_key_press(isobus::VirtualTerminalBase::KeyActivationCode code)
{
    vt_scene_renderer::HitTarget target;
    std::shared_ptr<isobus::VirtualTerminalServerManagedWorkingSet> working_set;
    {
        std::lock_guard<std::mutex> lock(touch_mutex);
        target = pressed_target;
        pressed_target = {};
        last_key_held_timestamp_ms = 0;
        working_set = pressed_working_set.lock();
        pressed_working_set.reset();
    }
    const bool is_button = target.kind == vt_scene_renderer::HitKind::Button;
    if (!is_button && (target.kind != vt_scene_renderer::HitKind::SoftKey))
    {
        return;
    }
    vt_scene_renderer::set_pressed_object(isobus::NULL_OBJECT_ID);
    const auto destination = working_set ? working_set->get_control_function() : nullptr;
    if (!terminal_server || !destination)
    {
        return;
    }
    const bool sent = is_button ?
                          terminal_server->send_button_activation_message(code, target.object_id, target.parent_id, target.key_code, destination) :
                          terminal_server->send_soft_key_activation_message(code, target.object_id, target.parent_id, target.key_code, destination);
    ESP_LOGD(TAG,
             "%s press ended: object=%u mask=%u key=%u code=%u sent=%u",
             is_button ? "Button" : "Soft key",
             static_cast<unsigned>(target.object_id),
             static_cast<unsigned>(target.parent_id),
             static_cast<unsigned>(target.key_code),
             static_cast<unsigned>(code),
             sent ? 1U : 0U);
    // An aborted press is no release. Its own event exists from VT version 7 on;
    // older object pools can't contain it.
    if (is_button || sent)
    {
        const bool released = code == isobus::VirtualTerminalBase::KeyActivationCode::ButtonUnlatchedOrReleased;
        if (const auto object = object_tree_lock::find(working_set, target.object_id))
        {
            terminal_server->process_operator_macro(
                object, released ? isobus::EventID::OnKeyRelease : isobus::EventID::OnKeyPressAborted, working_set);
        }
    }
    render_displayed_working_set(working_set);
}

// A held Button or Key that is no longer under the touch ends its press (ISO
// 11783-6 4.6.18): aborted if the finger slid off it, released if it was erased
// or moved away, for example with a new mask. From VT version 7 on, both are
// aborted. moved: the finger is now at x, y.
void check_key_press(bool moved, std::uint16_t x, std::uint16_t y)
{
    // A finger at the edge of a Key moves a little without being meant to
    constexpr int SLIDE_TOLERANCE = 12; // LCD pixels
    vt_scene_renderer::HitTarget target;
    std::uint16_t previous_x = 0;
    std::uint16_t previous_y = 0;
    {
        std::lock_guard<std::mutex> lock(touch_mutex);
        target = pressed_target;
        previous_x = touch_x;
        previous_y = touch_y;
        if (moved)
        {
            touch_x = x;
            touch_y = y;
        }
        else
        {
            x = previous_x;
            y = previous_y;
        }
    }
    if (((target.kind != vt_scene_renderer::HitKind::Button) && (target.kind != vt_scene_renderer::HitKind::SoftKey)) ||
        vt_scene_renderer::is_target_at(target, x, y, SLIDE_TOLERANCE))
    {
        return;
    }
    const bool slid_off = moved && vt_scene_renderer::is_target_at(target, previous_x, previous_y, SLIDE_TOLERANCE);
    const bool version7 = terminal_server && (terminal_server->get_version() >= isobus::VirtualTerminalBase::VTVersion::Version7);
    finish_key_press((slid_off || version7) ?
                                isobus::VirtualTerminalBase::KeyActivationCode::ButtonPressAborted :
                                isobus::VirtualTerminalBase::KeyActivationCode::ButtonUnlatchedOrReleased);
}
#endif

bool on_touch_pressed(std::uint16_t x, std::uint16_t y)
{
#if ISOVT_ENABLE_AGISOSTACK
    if (!begin_press(PressSource::Touch))
    {
        return true;
    }
#endif
    return press_at(x, y);
}

void on_touch_moved(std::uint16_t x, std::uint16_t y)
{
#if ISOVT_ENABLE_AGISOSTACK
    if (press_source.load() == PressSource::Touch)
    {
        abort_lost_pointing_touch(true, x, y);
        check_key_press(true, x, y);
    }
#else
    (void)x;
    (void)y;
#endif
}

static void end_touch()
{
#if ISOVT_ENABLE_AGISOSTACK
    if (menu_press_pending.exchange(false))
    {
        const std::int64_t held_ms = (esp_timer_get_time() - menu_press_started_us) / 1000;
        if (held_ms >= SCREENSHOT_PRESS_MS)
        {
            if (!screen_capture::is_media_ready())
            {
                ESP_LOGW(TAG, "Screenshot: the chosen storage is not available");
            }
            else if (!screen_capture::request(200, nullptr))
            {
                ESP_LOGW(TAG, "Screenshot: the previous one is still being written");
            }
        }
        else
        {
            // Short tap: the normal MENU action
            menu_press_replay.store(true);
            press_at(menu_press_x, menu_press_y);
            menu_press_replay.store(false);
        }
        return;
    }
    send_pointing_release();
    finish_key_press(isobus::VirtualTerminalBase::KeyActivationCode::ButtonUnlatchedOrReleased);
#endif
}

void on_touch_released()
{
#if ISOVT_ENABLE_AGISOSTACK
    if (press_source.load() != PressSource::Touch)
    {
        return;
    }
    end_touch();
    press_source.store(PressSource::None);
#endif
}

// A key of the keypad acts like a finger in the middle of its soft key place.
// Only soft keys and their page keys are operated this way, not what a menu or
// an input editor shows at the same place.
void on_soft_key_pressed(int number)
{
#if ISOVT_ENABLE_AGISOSTACK
    std::uint16_t x = 0;
    std::uint16_t y = 0;
    if (vt_view::is_alert_open() || !vt_scene_renderer::soft_key_position(number - 1, x, y))
    {
        return;
    }
    const auto target = vt_scene_renderer::hit_test(x, y);
    const bool page_key = (target.kind == vt_scene_renderer::HitKind::Terminal) &&
                          ((target.terminal_action == vt_scene_renderer::TerminalAction::SoftKeyPagePrevious) ||
                           (target.terminal_action == vt_scene_renderer::TerminalAction::SoftKeyPageNext));
    if (((target.kind != vt_scene_renderer::HitKind::SoftKey) && !page_key) ||
        (pressed_soft_key.load() != 0) || !begin_press(PressSource::Keypad))
    {
        return;
    }
    pressed_soft_key.store(number);
    press_at(x, y);
#else
    (void)number;
#endif
}

void on_soft_key_released(int number)
{
#if ISOVT_ENABLE_AGISOSTACK
    if (pressed_soft_key.load() != number)
    {
        return;
    }
    finish_key_press(isobus::VirtualTerminalBase::KeyActivationCode::ButtonUnlatchedOrReleased);
    pressed_soft_key.store(0);
    press_source.store(PressSource::None);
#else
    (void)number;
#endif
}
}
