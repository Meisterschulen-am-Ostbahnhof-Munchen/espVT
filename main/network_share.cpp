#include "network_share.hpp"

#include "sdkconfig.h"

#if CONFIG_ISOVT_NETWORK_SHARE

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <vector>

#include "esp_crt_bundle.h"
#include "esp_event.h"
#include "esp_hosted.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

namespace network_share
{
namespace
{
constexpr const char *TAG = "network_share";

constexpr std::uint32_t NOTIFY_CONFIG = 1U << 0;
constexpr std::uint32_t NOTIFY_RECONNECT = 1U << 1;
constexpr std::uint32_t NOTIFY_SCAN = 1U << 2;
constexpr std::uint16_t MAX_SCAN_RECORDS = 30;
constexpr std::uint32_t RECONNECT_DELAY_MS = 3000;
// The bench once saw the C6 associate after a power cycle but never get a
// DHCP lease. Without an address after this time the connection is restarted.
constexpr std::int64_t ADDRESS_TIMEOUT_US = 15 * 1000 * 1000;
constexpr std::uint32_t WATCHDOG_PERIOD_MS = 2000;
// ESP-Hosted host and C6 slave must have the same major.minor version
constexpr std::uint32_t SLAVE_MAJOR = 2;
constexpr std::uint32_t SLAVE_MINOR = 11;

std::mutex config_mutex;
Config requested_config;
bool requested_enabled = false;
Config active_config; ///< The configuration Wi-Fi was started with, used by upload()
std::string current_ip;
std::vector<std::string> found_networks;
std::atomic<ScanState> scan{ ScanState::Idle };

TaskHandle_t task_handle = nullptr;
std::atomic<LinkState> state{ LinkState::Off };
std::atomic<bool> want_connection{ false };
std::atomic<bool> ignore_next_disconnect{ false };
std::atomic<bool> station_started{ false };
std::atomic<std::int64_t> connect_started_us{ 0 }; ///< 0: no attempt running
bool driver_ready = false; ///< Network task only
bool wifi_running = false; ///< Network task only

void set_ip(const std::string &ip)
{
    std::lock_guard<std::mutex> lock(config_mutex);
    current_ip = ip;
}

esp_err_t start_connect()
{
    connect_started_us.store(esp_timer_get_time());
    return esp_wifi_connect();
}

void event_handler(void *, esp_event_base_t base, std::int32_t id, void *data)
{
    if ((base == WIFI_EVENT) && (id == WIFI_EVENT_STA_STOP))
    {
        station_started.store(false);
    }
    else if ((base == WIFI_EVENT) && (id == WIFI_EVENT_STA_START))
    {
        station_started.store(true);
        if (want_connection.load())
        {
            start_connect();
        }
    }
    else if ((base == WIFI_EVENT) && (id == WIFI_EVENT_STA_CONNECTED))
    {
        ESP_LOGI(TAG, "Wi-Fi associated, waiting for an address (DHCP)");
    }
    else if ((base == WIFI_EVENT) && (id == WIFI_EVENT_STA_DISCONNECTED))
    {
        set_ip({});
        if (ignore_next_disconnect.exchange(false))
        {
            return;
        }
        const auto *event = static_cast<const wifi_event_sta_disconnected_t *>(data);
        ESP_LOGW(TAG, "Wi-Fi disconnected (reason %u)", static_cast<unsigned>(event->reason));
        if (want_connection.load())
        {
            state.store(LinkState::Connecting);
            xTaskNotify(task_handle, NOTIFY_RECONNECT, eSetBits);
        }
    }
    else if ((base == IP_EVENT) && (id == IP_EVENT_STA_GOT_IP))
    {
        const auto *event = static_cast<const ip_event_got_ip_t *>(data);
        char text[16];
        std::snprintf(text, sizeof(text), IPSTR, IP2STR(&event->ip_info.ip));
        set_ip(text);
        connect_started_us.store(0);
        state.store(LinkState::Connected);
        ESP_LOGI(TAG, "Wi-Fi connected, address %s", text);
    }
}

// Brings up the C6 and the Wi-Fi driver once. Sets the state on failure.
bool start_driver()
{
    esp_err_t result = esp_netif_init();
    if ((result != ESP_OK) && (result != ESP_ERR_INVALID_STATE))
    {
        ESP_LOGE(TAG, "esp_netif_init failed: %s", esp_err_to_name(result));
        state.store(LinkState::Failed);
        return false;
    }
    result = esp_event_loop_create_default();
    if ((result != ESP_OK) && (result != ESP_ERR_INVALID_STATE))
    {
        ESP_LOGE(TAG, "Event loop failed: %s", esp_err_to_name(result));
        state.store(LinkState::Failed);
        return false;
    }
    if (esp_hosted_connect_to_slave() != ESP_OK)
    {
        ESP_LOGE(TAG, "No connection to the ESP32-C6 (ESP-Hosted over SDIO)");
        state.store(LinkState::Failed);
        return false;
    }
    esp_hosted_coprocessor_fwver_t version{};
    if (esp_hosted_get_coprocessor_fwversion(&version) == ESP_OK)
    {
        ESP_LOGI(TAG, "ESP32-C6 runs ESP-Hosted %u.%u.%u",
                 static_cast<unsigned>(version.major1), static_cast<unsigned>(version.minor1),
                 static_cast<unsigned>(version.patch1));
        if ((version.major1 != SLAVE_MAJOR) || (version.minor1 < SLAVE_MINOR))
        {
            ESP_LOGE(TAG, "The ESP32-C6 firmware must be ESP-Hosted %u.%u or later: update it first",
                     static_cast<unsigned>(SLAVE_MAJOR), static_cast<unsigned>(SLAVE_MINOR));
            state.store(LinkState::CoprocessorTooOld);
            return false;
        }
    }
    else
    {
        ESP_LOGW(TAG, "Could not read the ESP32-C6 firmware version");
    }

    if (esp_netif_create_default_wifi_sta() == nullptr)
    {
        state.store(LinkState::Failed);
        return false;
    }
    wifi_init_config_t initialization = WIFI_INIT_CONFIG_DEFAULT();
    result = esp_wifi_init(&initialization);
    if (result == ESP_OK)
    {
        // The credentials live in espVT's own settings only
        esp_wifi_set_storage(WIFI_STORAGE_RAM);
        esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, &event_handler, nullptr);
        esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, &event_handler, nullptr);
        result = esp_wifi_set_mode(WIFI_MODE_STA);
    }
    if (result != ESP_OK)
    {
        ESP_LOGE(TAG, "Wi-Fi driver start failed: %s", esp_err_to_name(result));
        state.store(LinkState::Failed);
        return false;
    }
    driver_ready = true;
    return true;
}

void apply_config()
{
    Config config;
    bool enabled = false;
    {
        std::lock_guard<std::mutex> lock(config_mutex);
        config = requested_config;
        enabled = requested_enabled;
        active_config = config;
    }

    if (!enabled || config.wifi_ssid.empty())
    {
        want_connection.store(false);
        if (wifi_running)
        {
            ignore_next_disconnect.store(true);
            esp_wifi_disconnect();
            esp_wifi_stop();
            wifi_running = false;
            ESP_LOGI(TAG, "Wi-Fi stopped");
        }
        set_ip({});
        state.store(LinkState::Off);
        return;
    }

    if (!driver_ready)
    {
        state.store(LinkState::Starting);
        if (!start_driver())
        {
            return;
        }
    }

    wifi_config_t wifi = {};
    std::snprintf(reinterpret_cast<char *>(wifi.sta.ssid), sizeof(wifi.sta.ssid), "%s", config.wifi_ssid.c_str());
    std::snprintf(reinterpret_cast<char *>(wifi.sta.password), sizeof(wifi.sta.password), "%s", config.wifi_password.c_str());
    wifi.sta.threshold.authmode = config.wifi_password.empty() ? WIFI_AUTH_OPEN : WIFI_AUTH_WPA2_PSK;
    wifi.sta.pmf_cfg.capable = true;
    wifi.sta.pmf_cfg.required = false;

    want_connection.store(true);
    state.store(LinkState::Connecting);
    set_ip({});
    if (wifi_running)
    {
        ignore_next_disconnect.store(true);
        esp_wifi_disconnect();
    }
    esp_err_t result = esp_wifi_set_config(WIFI_IF_STA, &wifi);
    if (result == ESP_OK)
    {
        if (wifi_running)
        {
            result = start_connect();
        }
        else
        {
            result = esp_wifi_start(); // connects on WIFI_EVENT_STA_START
            wifi_running = result == ESP_OK;
            if (wifi_running)
            {
                esp_wifi_set_ps(WIFI_PS_NONE); // steady throughput for uploads
            }
        }
    }
    if (result != ESP_OK)
    {
        ESP_LOGE(TAG, "Wi-Fi connect failed: %s", esp_err_to_name(result));
        state.store(LinkState::Failed);
        return;
    }
    ESP_LOGI(TAG, "Connecting to Wi-Fi \"%s\"", config.wifi_ssid.c_str());
}

void network_task(void *);

void run_scan()
{
    if (!driver_ready)
    {
        if (!start_driver())
        {
            scan.store(ScanState::Failed);
            return;
        }
        state.store(LinkState::Off); // only started for the scan
    }
    const bool started_for_scan = !wifi_running;
    if (started_for_scan)
    {
        // The C6 may still hold a network from earlier firmware and connect to
        // it on start, which makes it refuse the scan (ESP_ERR_WIFI_STATE)
        wifi_config_t empty = {};
        esp_wifi_set_config(WIFI_IF_STA, &empty);
        if (esp_wifi_start() != ESP_OK)
        {
            scan.store(ScanState::Failed);
            return;
        }
        wifi_running = true;
    }
    else if (want_connection.load())
    {
        // A connection attempt in progress blocks the scan
        ignore_next_disconnect.store(true);
        esp_wifi_disconnect();
    }

    // The C6 reports the started station a moment after esp_wifi_start()
    for (int waited = 0; !station_started.load() && (waited < 3000); waited += 50)
    {
        vTaskDelay(pdMS_TO_TICKS(50));
    }
    if (!station_started.load())
    {
        ESP_LOGW(TAG, "Wi-Fi station did not report its start; scanning anyway");
    }

    wifi_scan_config_t scan_config = {};
    scan_config.show_hidden = false;
    scan_config.scan_type = WIFI_SCAN_TYPE_ACTIVE;
    scan_config.scan_time.active.min = 100;
    scan_config.scan_time.active.max = 300;

    std::vector<std::pair<std::int8_t, std::string>> networks;
    esp_err_t result = ESP_FAIL;
    if (!want_connection.load())
    {
        esp_wifi_disconnect(); // ends a connection attempt of the C6 itself
    }
    // A first scan right after the start of the C6 can come back empty, and a
    // connection attempt still running is refused with ESP_ERR_WIFI_STATE
    for (int attempt = 1; (attempt <= 3) && networks.empty(); ++attempt)
    {
        result = esp_wifi_scan_start(&scan_config, true);
        if (result != ESP_OK)
        {
            ESP_LOGW(TAG, "Wi-Fi scan %d failed: %s", attempt, esp_err_to_name(result));
            if (result == ESP_ERR_WIFI_STATE)
            {
                if (want_connection.load())
                {
                    ignore_next_disconnect.store(true);
                }
                esp_wifi_disconnect();
            }
            vTaskDelay(pdMS_TO_TICKS(700));
            continue;
        }
        // Over ESP-Hosted, get_ap_records() does not lower the count: ask for it first
        std::uint16_t count = 0;
        const esp_err_t count_result = esp_wifi_scan_get_ap_num(&count);
        const std::uint16_t reported = count;
        count = std::min(count, MAX_SCAN_RECORDS);
        std::vector<wifi_ap_record_t> records(count);
        esp_err_t records_result = ESP_OK;
        if (count > 0)
        {
            records_result = esp_wifi_scan_get_ap_records(&count, records.data());
        }
        else
        {
            esp_wifi_clear_ap_list();
        }
        ESP_LOGI(TAG, "Wi-Fi scan %d: %u access points (%s, records %s)", attempt, static_cast<unsigned>(reported),
                 esp_err_to_name(count_result), esp_err_to_name(records_result));
        if (records_result == ESP_OK)
        {
            for (std::uint16_t index = 0; index < count; ++index)
            {
                const std::string name(reinterpret_cast<const char *>(records[index].ssid),
                                       strnlen(reinterpret_cast<const char *>(records[index].ssid), sizeof(records[index].ssid)));
                ESP_LOGI(TAG, "  \"%s\" channel %u, %d dBm", name.c_str(), static_cast<unsigned>(records[index].primary),
                         static_cast<int>(records[index].rssi));
                if (!name.empty())
                {
                    networks.emplace_back(records[index].rssi, name);
                }
            }
        }
        if (networks.empty() && (attempt < 3))
        {
            vTaskDelay(pdMS_TO_TICKS(500));
        }
    }

    std::sort(networks.begin(), networks.end(), [](const auto &a, const auto &b) { return a.first > b.first; });
    std::vector<std::string> names;
    for (const auto &network : networks)
    {
        if (std::find(names.begin(), names.end(), network.second) == names.end())
        {
            names.push_back(network.second);
        }
    }
    ESP_LOGI(TAG, "Wi-Fi scan found %u networks", static_cast<unsigned>(names.size()));
    {
        std::lock_guard<std::mutex> lock(config_mutex);
        found_networks = std::move(names);
    }

    if (want_connection.load())
    {
        start_connect();
    }
    else if (started_for_scan)
    {
        esp_wifi_stop();
        wifi_running = false;
    }
    // The menu reports "none found" for an empty list as well as for a failed scan
    scan.store(result == ESP_OK ? ScanState::Done : ScanState::Failed);
}

bool ensure_task()
{
    if ((task_handle == nullptr) &&
        (xTaskCreatePinnedToCore(network_task, "network_share", 4096, nullptr, 4, &task_handle, 0) != pdPASS))
    {
        task_handle = nullptr;
        ESP_LOGE(TAG, "Network task could not be started");
        return false;
    }
    return true;
}

// Restarts a connection attempt that got no address in time, e.g. associated
// but no DHCP lease.
void check_address_timeout()
{
    const std::int64_t started = connect_started_us.load();
    if (!wifi_running || !want_connection.load() || (started == 0) || (state.load() == LinkState::Connected) ||
        (scan.load() == ScanState::Scanning) || ((esp_timer_get_time() - started) < ADDRESS_TIMEOUT_US))
    {
        return;
    }
    ESP_LOGW(TAG, "No address %lld s after connecting, connecting again",
             static_cast<long long>((esp_timer_get_time() - started) / 1000000));
    ignore_next_disconnect.store(true);
    if (esp_wifi_disconnect() != ESP_OK)
    {
        ignore_next_disconnect.store(false);
    }
    vTaskDelay(pdMS_TO_TICKS(500));
    state.store(LinkState::Connecting);
    start_connect();
}

void network_task(void *)
{
    while (true)
    {
        std::uint32_t bits = 0;
        if (xTaskNotifyWait(0, UINT32_MAX, &bits, pdMS_TO_TICKS(WATCHDOG_PERIOD_MS)) != pdTRUE)
        {
            check_address_timeout();
            continue;
        }
        if ((bits & NOTIFY_CONFIG) != 0U)
        {
            apply_config();
        }
        if ((bits & NOTIFY_SCAN) != 0U)
        {
            run_scan();
        }
        else if (((bits & NOTIFY_RECONNECT) != 0U) && want_connection.load())
        {
            // A configuration change during the wait is taken first
            if (xTaskNotifyWait(0, 0, nullptr, pdMS_TO_TICKS(RECONNECT_DELAY_MS)) == pdTRUE)
            {
                continue;
            }
            if (want_connection.load() && (state.load() != LinkState::Connected))
            {
                start_connect();
            }
        }
    }
}

std::string join_url(const std::string &folder, const char *name)
{
    std::string url = folder;
    if (url.empty() || (url.back() != '/'))
    {
        url += '/';
    }
    return url + name;
}

// Creates the share folder (WebDAV MKCOL), after a PUT was refused with 409.
void make_folder(esp_http_client_handle_t client, const std::string &folder)
{
    esp_http_client_set_url(client, folder.c_str());
    esp_http_client_set_method(client, HTTP_METHOD_MKCOL);
    if (esp_http_client_open(client, 0) == ESP_OK)
    {
        esp_http_client_fetch_headers(client);
        ESP_LOGI(TAG, "MKCOL %s: HTTP %d", folder.c_str(), esp_http_client_get_status_code(client));
        esp_http_client_flush_response(client, nullptr);
    }
    esp_http_client_close(client);
}
}

bool is_supported()
{
    return true;
}

void configure(const Config &config, bool enabled)
{
    {
        std::lock_guard<std::mutex> lock(config_mutex);
        requested_config = config;
        requested_enabled = enabled;
    }
    if (!ensure_task())
    {
        state.store(LinkState::Failed);
        return;
    }
    xTaskNotify(task_handle, NOTIFY_CONFIG, eSetBits);
}

void request_scan()
{
    if (!ensure_task())
    {
        scan.store(ScanState::Failed);
        return;
    }
    scan.store(ScanState::Scanning);
    xTaskNotify(task_handle, NOTIFY_SCAN, eSetBits);
}

ScanState scan_state()
{
    return scan.load();
}

std::vector<std::string> scan_results()
{
    std::lock_guard<std::mutex> lock(config_mutex);
    return found_networks;
}

LinkState link_state()
{
    return state.load();
}

std::string ip_address()
{
    std::lock_guard<std::mutex> lock(config_mutex);
    return current_ip;
}

bool upload(const char *name, std::size_t size, const std::function<bool(const Sink &)> &produce)
{
    if (state.load() != LinkState::Connected)
    {
        ESP_LOGW(TAG, "Upload of %s failed: Wi-Fi not connected", name);
        return false;
    }
    Config config;
    {
        std::lock_guard<std::mutex> lock(config_mutex);
        config = active_config;
    }
    if (config.url.empty())
    {
        ESP_LOGW(TAG, "Upload of %s failed: no share address set", name);
        return false;
    }
    const std::string url = join_url(config.url, name);

    esp_http_client_config_t http = {};
    http.url = url.c_str();
    http.method = HTTP_METHOD_PUT;
    http.timeout_ms = 15000;
    http.buffer_size_tx = 2048;
    if (!config.user.empty())
    {
        http.username = config.user.c_str();
        http.password = config.password.c_str();
        http.auth_type = HTTP_AUTH_TYPE_BASIC; // replaced by Digest if the server asks for it
    }
    if (url.rfind("https://", 0) == 0)
    {
        http.crt_bundle_attach = esp_crt_bundle_attach;
    }
    esp_http_client_handle_t client = esp_http_client_init(&http);
    if (client == nullptr)
    {
        return false;
    }

    bool ok = false;
    bool authenticated = false;
    bool folder_made = false;
    // Repeated once after a 401 (Digest) and once after a 409 (missing folder)
    for (int attempt = 0; attempt < 3; ++attempt)
    {
        esp_http_client_set_url(client, url.c_str());
        esp_http_client_set_method(client, HTTP_METHOD_PUT);
        esp_err_t result = esp_http_client_open(client, static_cast<int>(size));
        if (result != ESP_OK)
        {
            ESP_LOGW(TAG, "Upload of %s: no connection to the share (%s)", name, esp_err_to_name(result));
            break;
        }
        std::size_t written = 0;
        const bool produced = produce([client, &written](const void *data, std::size_t length) {
            const char *bytes = static_cast<const char *>(data);
            while (length > 0)
            {
                const int sent = esp_http_client_write(client, bytes, static_cast<int>(length));
                if (sent <= 0)
                {
                    return false;
                }
                bytes += sent;
                length -= static_cast<std::size_t>(sent);
                written += static_cast<std::size_t>(sent);
            }
            return true;
        });
        if (!produced || (written != size))
        {
            ESP_LOGW(TAG, "Upload of %s broke off after %u of %u bytes", name,
                     static_cast<unsigned>(written), static_cast<unsigned>(size));
            esp_http_client_close(client);
            break;
        }
        esp_http_client_fetch_headers(client);
        const int status = esp_http_client_get_status_code(client);
        esp_http_client_flush_response(client, nullptr);
        if ((status == 401) && !authenticated && !config.user.empty())
        {
            authenticated = true;
            esp_http_client_add_auth(client);
            esp_http_client_close(client);
            continue;
        }
        esp_http_client_close(client);
        if ((status == 409) && !folder_made)
        {
            folder_made = true;
            make_folder(client, config.url);
            continue;
        }
        ok = (status >= 200) && (status < 300);
        if (ok)
        {
            ESP_LOGI(TAG, "Uploaded %s (HTTP %d)", url.c_str(), status);
        }
        else
        {
            ESP_LOGW(TAG, "Upload of %s refused: HTTP %d", url.c_str(), status);
        }
        break;
    }
    esp_http_client_cleanup(client);
    return ok;
}
}

#else

namespace network_share
{
bool is_supported()
{
    return false;
}

void configure(const Config &, bool)
{
}

LinkState link_state()
{
    return LinkState::Off;
}

std::string ip_address()
{
    return {};
}

void request_scan()
{
}

ScanState scan_state()
{
    return ScanState::Failed;
}

std::vector<std::string> scan_results()
{
    return {};
}

bool upload(const char *, std::size_t, const std::function<bool(const Sink &)> &)
{
    return false;
}
}

#endif
