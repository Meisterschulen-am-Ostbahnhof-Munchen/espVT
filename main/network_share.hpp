#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

// Wi-Fi station and file upload onto a network share (WebDAV: one HTTP PUT
// per file). On the JC8012P4 the Wi-Fi radio is the on-board ESP32-C6, reached
// through ESP-Hosted over SDIO; its slave firmware must be 2.11 or later.
namespace network_share
{
struct Config
{
    std::string wifi_ssid;
    std::string wifi_password;
    std::string url; ///< Folder on the share, e.g. http://192.168.8.1/webdav/espVT
    std::string user;
    std::string password;
};

enum class LinkState : std::uint8_t
{
    Off,              ///< No Wi-Fi network set, or not wanted
    Starting,         ///< Starting the C6 and the Wi-Fi driver
    Connecting,       ///< Looking for the network or waiting for an address
    Connected,        ///< Has an IP address
    CoprocessorTooOld, ///< The C6 runs an ESP-Hosted slave older than 2.11
    Failed,           ///< The Wi-Fi driver could not be started
};

bool is_supported();
// Applies the configuration: Wi-Fi is started (or reconnected) when enabled
// and an SSID is set, and stopped otherwise. Returns at once; the work is done
// by the network task.
void configure(const Config &config, bool enabled);
LinkState link_state();
// IP address while connected, otherwise empty.
std::string ip_address();

enum class ScanState : std::uint8_t
{
    Idle,
    Scanning,
    Done,
    Failed,
};

// Starts a scan for Wi-Fi networks in the network task (also when Wi-Fi is
// off; it is stopped again afterwards). An existing connection is dropped for
// the scan and made again.
void request_scan();
ScanState scan_state();
// Network names of the last scan, strongest first, each once.
std::vector<std::string> scan_results();

// Receives the bytes of the file being uploaded; returns false to abort.
using Sink = std::function<bool(const void *data, std::size_t size)>;
// Writes a file of exactly size bytes as url/name. produce is called once with
// a sink and must write all bytes. Blocks until the server answered.
bool upload(const char *name, std::size_t size, const std::function<bool(const Sink &)> &produce);
}
