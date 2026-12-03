#pragma once

#include <cstdint>
#include <functional>

#include "esp_err.h"

// Screenshots of the whole LCD onto a USB stick (ISO 11783-6 Screen Capture,
// item 0 "screen image", path 1 "VT accessible storage"). The stick is plugged
// into the High-Speed USB port of the JC8012P4 (USB-A to C OTG adapter) and
// mounted as FAT under /usb. Each screenshot is a lossless 24-bit BMP of the
// LCD as the operator sees it, named IMG<5 digits>.BMP after its image number.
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

// Called from the capture task when a screenshot is written or has failed.
using Done = std::function<void(std::uint8_t error_bits, std::uint16_t image_number)>;

// Starts the USB host, the mass storage driver and the capture task.
esp_err_t start();
bool is_supported();
// True while a USB stick is mounted.
bool is_media_ready();
// Queues a screenshot after delay_ms (lets the screen settle, e.g. after the
// menu closed). Returns false (busy) if one is already queued or running;
// done is then not called.
bool request(std::uint32_t delay_ms, Done done);
}
