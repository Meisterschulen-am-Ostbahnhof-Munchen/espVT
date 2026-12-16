#pragma once

#include <cstdint>
#include <functional>

#include "esp_err.h"
#include "network_share.hpp"

// Screenshots of the whole LCD (ISO 11783-6 Screen Capture, item 0 "screen
// image", path 1 "VT accessible storage") onto the storage the operator chose:
// - a USB stick in the High-Speed USB port of the JC8012P4 (USB-A to C OTG
//   adapter), mounted as FAT under /usb;
// - or a network share (WebDAV over Wi-Fi, see network_share.hpp).
// Each screenshot is a lossless 24-bit BMP of the LCD as the operator sees it,
// named IMG<5 digits>.BMP after its image number. There is no fallback: if the
// chosen storage is not available, the screenshot fails.
namespace screen_capture
{
// Result bits as in the Screen Capture response (byte 4)
enum ErrorBit : std::uint8_t
{
    NoError = 0,
    Busy = 0x02,
    MediaUnavailable = 0x10,
    OtherError = 0x20,
};

enum class Target : std::uint8_t
{
    UsbStick,
    NetworkShare,
};

struct Settings
{
    Target target = Target::UsbStick;
    network_share::Config network;
};

// Called from the capture task when a screenshot is written or has failed.
using Done = std::function<void(std::uint8_t error_bits, std::uint16_t image_number)>;

// Starts the USB host, the mass storage driver and the capture task.
esp_err_t start();
bool is_supported();
// True if the network share can be chosen (Wi-Fi through the ESP32-C6).
bool is_network_supported();
// True while the chosen storage can take a screenshot: a USB stick is mounted,
// or Wi-Fi is connected and a share address is set.
bool is_media_ready();
// True while the network share is selected and its Wi-Fi is still starting
// or waiting for an address: a capture then waits for it (a few seconds)
// instead of answering "media unavailable" right after power-up.
bool is_media_coming();
// Storage choice, Wi-Fi network and share login, kept in NVS.
Settings get_settings();
// Saves and applies the settings (Wi-Fi is started or stopped as needed).
bool set_settings(const Settings &settings);
// Queues a screenshot after delay_ms (lets the screen settle, e.g. after the
// menu closed). Returns false (busy) if one is already queued or running;
// done is then not called.
bool request(std::uint32_t delay_ms, Done done);
}
