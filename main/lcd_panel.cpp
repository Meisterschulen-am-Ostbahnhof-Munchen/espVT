#include "lcd_panel.hpp"
#include "alpha_layer_model.hpp"
#include "scaled_graphic_model.hpp"

#include "board_pins.hpp"
#include "lcd_backend.hpp"
#include "vt_font.hpp"

#include <algorithm>
#include <limits>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <cstdlib>

#include "esp_check.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"

namespace
{
constexpr char TAG[] = "lcd";

SemaphoreHandle_t frame_mutex = nullptr;
std::uint16_t *frame = nullptr;
// Size of the buffer drawing goes into: the LCD, or an offscreen buffer
int target_width = board::LCD_WIDTH;
int target_height = board::LCD_HEIGHT;
bool frame_in_progress = false;
// False after a present that failed: the draw buffer then holds a frame the
// LCD does not show, so copy_frame() must not hand it out as a screenshot.
bool last_present_ok = false;
std::uint32_t frame_generation_count = 0;
bool frame_clip_active = false;
lcd_panel::Rect frame_clip;

struct ViewTransform
{
    // Drawing area all coordinates are relative to: the whole LCD, or the
    // centered 1024x600 window used by the menu and status screens.
    int area_x = 0;
    int area_y = 0;
    int area_width = board::LCD_WIDTH;
    int area_height = board::LCD_HEIGHT;
    int area_scale_numerator = 1;
    int area_scale_denominator = 1;
    int offset_x = 0;
    int offset_y = 0;
    int scale_numerator = 1;
    int scale_denominator = 1;
    int scale_y_numerator = 1;
    int scale_y_denominator = 1;
    int clip_x = 0;
    int clip_y = 0;
    int clip_width = board::LCD_WIDTH;
    int clip_height = board::LCD_HEIGHT;
    // Nearest physical pixel (VT objects) or rounded down (soft key column)
    bool round_to_nearest = true;
};

ViewTransform view_transform;

// Reads one UTF-8 sequence and advances text past it. Malformed input yields '?'.
std::uint16_t next_utf8_codepoint(const unsigned char *&text)
{
    const unsigned char lead = *text++;
    if (lead < 0x80U)
    {
        return lead;
    }
    int continuation = 0;
    std::uint32_t codepoint = 0;
    if ((lead & 0xE0U) == 0xC0U)
    {
        continuation = 1;
        codepoint = lead & 0x1FU;
    }
    else if ((lead & 0xF0U) == 0xE0U)
    {
        continuation = 2;
        codepoint = lead & 0x0FU;
    }
    else if ((lead & 0xF8U) == 0xF0U)
    {
        continuation = 3;
        codepoint = lead & 0x07U;
    }
    else
    {
        return '?';
    }
    for (int index = 0; index < continuation; ++index)
    {
        if ((*text & 0xC0U) != 0x80U)
        {
            return '?';
        }
        codepoint = (codepoint << 6U) | (*text++ & 0x3FU);
    }
    return codepoint <= 0xFFFFU ? static_cast<std::uint16_t>(codepoint) : '?';
}

// value * numerator / denominator rounded to the nearest pixel (halves up),
// also for negative values. VT pixel edges land where the AEF IVA expects the
// scaled object: at round(v * s), e.g. x 10 at 5/3 scale starts at 17, not 16.
int scale_rounded(int value, int numerator, int denominator)
{
    const long long twice = 2LL * value * numerator + denominator;
    const long long divisor = 2LL * denominator;
    long long quotient = twice / divisor;
    if ((twice % divisor != 0) && (twice < 0))
    {
        --quotient;
    }
    return static_cast<int>(quotient);
}

// value * numerator / denominator in the rounding of the view transform
int scale_view(long long value, int numerator, int denominator)
{
    if (view_transform.round_to_nearest)
    {
        return scale_rounded(static_cast<int>(value), numerator, denominator);
    }
    return static_cast<int>((value * numerator) / denominator);
}

std::uint16_t decode_character(std::uint8_t value, lcd_panel::TextEncoding encoding)
{
    static constexpr std::uint16_t ISO_8859_2_HIGH[96] = {
        0x00A0, 0x0104, 0x02D8, 0x0141, 0x00A4, 0x013D, 0x015A, 0x00A7,
        0x00A8, 0x0160, 0x015E, 0x0164, 0x0179, 0x00AD, 0x017D, 0x017B,
        0x00B0, 0x0105, 0x02DB, 0x0142, 0x00B4, 0x013E, 0x015B, 0x02C7,
        0x00B8, 0x0161, 0x015F, 0x0165, 0x017A, 0x02DD, 0x017E, 0x017C,
        0x0154, 0x00C1, 0x00C2, 0x0102, 0x00C4, 0x0139, 0x0106, 0x00C7,
        0x010C, 0x00C9, 0x0118, 0x00CB, 0x011A, 0x00CD, 0x00CE, 0x010E,
        0x0110, 0x0143, 0x0147, 0x00D3, 0x00D4, 0x0150, 0x00D6, 0x00D7,
        0x0158, 0x016E, 0x00DA, 0x0170, 0x00DC, 0x00DD, 0x0162, 0x00DF,
        0x0155, 0x00E1, 0x00E2, 0x0103, 0x00E4, 0x013A, 0x0107, 0x00E7,
        0x010D, 0x00E9, 0x0119, 0x00EB, 0x011B, 0x00ED, 0x00EE, 0x010F,
        0x0111, 0x0144, 0x0148, 0x00F3, 0x00F4, 0x0151, 0x00F6, 0x00F7,
        0x0159, 0x016F, 0x00FA, 0x0171, 0x00FC, 0x00FD, 0x0163, 0x02D9,
    };
    static constexpr std::uint16_t ISO_8859_4_HIGH[96] = {
        0x00A0, 0x0104, 0x0138, 0x0156, 0x00A4, 0x0128, 0x013B, 0x00A7,
        0x00A8, 0x0160, 0x0112, 0x0122, 0x0166, 0x00AD, 0x017D, 0x00AF,
        0x00B0, 0x0105, 0x02DB, 0x0157, 0x00B4, 0x0129, 0x013C, 0x02C7,
        0x00B8, 0x0161, 0x0113, 0x0123, 0x0167, 0x014A, 0x017E, 0x014B,
        0x0100, 0x00C1, 0x00C2, 0x00C3, 0x00C4, 0x00C5, 0x00C6, 0x012E,
        0x010C, 0x00C9, 0x0118, 0x00CB, 0x0116, 0x00CD, 0x00CE, 0x012A,
        0x0110, 0x0145, 0x014C, 0x0136, 0x00D4, 0x00D5, 0x00D6, 0x00D7,
        0x00D8, 0x0172, 0x00DA, 0x00DB, 0x00DC, 0x0168, 0x016A, 0x00DF,
        0x0101, 0x00E1, 0x00E2, 0x00E3, 0x00E4, 0x00E5, 0x00E6, 0x012F,
        0x010D, 0x00E9, 0x0119, 0x00EB, 0x0117, 0x00ED, 0x00EE, 0x012B,
        0x0111, 0x0146, 0x014D, 0x0137, 0x00F4, 0x00F5, 0x00F6, 0x00F7,
        0x00F8, 0x0173, 0x00FA, 0x00FB, 0x00FC, 0x0169, 0x016B, 0x02D9,
    };
    static constexpr std::uint16_t ISO_8859_5_HIGH[96] = {
        0x00A0, 0x0401, 0x0402, 0x0403, 0x0404, 0x0405, 0x0406, 0x0407,
        0x0408, 0x0409, 0x040A, 0x040B, 0x040C, 0x00AD, 0x040E, 0x040F,
        0x0410, 0x0411, 0x0412, 0x0413, 0x0414, 0x0415, 0x0416, 0x0417,
        0x0418, 0x0419, 0x041A, 0x041B, 0x041C, 0x041D, 0x041E, 0x041F,
        0x0420, 0x0421, 0x0422, 0x0423, 0x0424, 0x0425, 0x0426, 0x0427,
        0x0428, 0x0429, 0x042A, 0x042B, 0x042C, 0x042D, 0x042E, 0x042F,
        0x0430, 0x0431, 0x0432, 0x0433, 0x0434, 0x0435, 0x0436, 0x0437,
        0x0438, 0x0439, 0x043A, 0x043B, 0x043C, 0x043D, 0x043E, 0x043F,
        0x0440, 0x0441, 0x0442, 0x0443, 0x0444, 0x0445, 0x0446, 0x0447,
        0x0448, 0x0449, 0x044A, 0x044B, 0x044C, 0x044D, 0x044E, 0x044F,
        0x2116, 0x0451, 0x0452, 0x0453, 0x0454, 0x0455, 0x0456, 0x0457,
        0x0458, 0x0459, 0x045A, 0x045B, 0x045C, 0x00A7, 0x045E, 0x045F,
    };
    static constexpr std::uint16_t ISO_8859_7_HIGH[96] = {
        0x00A0, 0x2018, 0x2019, 0x00A3, 0x20AC, 0x20AF, 0x00A6, 0x00A7,
        0x00A8, 0x00A9, 0x037A, 0x00AB, 0x00AC, 0x00AD, 0x003F, 0x2015,
        0x00B0, 0x00B1, 0x00B2, 0x00B3, 0x0384, 0x0385, 0x0386, 0x00B7,
        0x0388, 0x0389, 0x038A, 0x00BB, 0x038C, 0x00BD, 0x038E, 0x038F,
        0x0390, 0x0391, 0x0392, 0x0393, 0x0394, 0x0395, 0x0396, 0x0397,
        0x0398, 0x0399, 0x039A, 0x039B, 0x039C, 0x039D, 0x039E, 0x039F,
        0x03A0, 0x03A1, 0x003F, 0x03A3, 0x03A4, 0x03A5, 0x03A6, 0x03A7,
        0x03A8, 0x03A9, 0x03AA, 0x03AB, 0x03AC, 0x03AD, 0x03AE, 0x03AF,
        0x03B0, 0x03B1, 0x03B2, 0x03B3, 0x03B4, 0x03B5, 0x03B6, 0x03B7,
        0x03B8, 0x03B9, 0x03BA, 0x03BB, 0x03BC, 0x03BD, 0x03BE, 0x03BF,
        0x03C0, 0x03C1, 0x03C2, 0x03C3, 0x03C4, 0x03C5, 0x03C6, 0x03C7,
        0x03C8, 0x03C9, 0x03CA, 0x03CB, 0x03CC, 0x03CD, 0x03CE, 0x003F,
    };

    if (value < 0x80)
    {
        return value;
    }
    if (value < 0xA0)
    {
        return '?';
    }
    if (encoding == lcd_panel::TextEncoding::ISO8859_2)
    {
        return ISO_8859_2_HIGH[value - 0xA0];
    }
    if (encoding == lcd_panel::TextEncoding::ISO8859_4)
    {
        return ISO_8859_4_HIGH[value - 0xA0];
    }
    if (encoding == lcd_panel::TextEncoding::ISO8859_5)
    {
        return ISO_8859_5_HIGH[value - 0xA0];
    }
    if (encoding == lcd_panel::TextEncoding::ISO8859_7)
    {
        // 0xAE, 0xD2 and 0xFF are unassigned in ISO 8859-7 and map to '?'
        return ISO_8859_7_HIGH[value - 0xA0];
    }
    if (encoding == lcd_panel::TextEncoding::ISO8859_15)
    {
        switch (value)
        {
            case 0xA4: return 0x20AC;
            case 0xA6: return 0x0160;
            case 0xA8: return 0x0161;
            case 0xB4: return 0x017D;
            case 0xB8: return 0x017E;
            case 0xBC: return 0x0152;
            case 0xBD: return 0x0153;
            case 0xBE: return 0x0178;
            default: break;
        }
    }
    return value;
}

int transform_x(int x)
{
    const int area_relative = view_transform.offset_x + scale_view(x, view_transform.scale_numerator, view_transform.scale_denominator);
    return view_transform.area_x +
           (area_relative * view_transform.area_scale_numerator) / view_transform.area_scale_denominator;
}

int transform_y(int y)
{
    const int area_relative = view_transform.offset_y + scale_view(y, view_transform.scale_y_numerator, view_transform.scale_y_denominator);
    return view_transform.area_y +
           (area_relative * view_transform.area_scale_numerator) / view_transform.area_scale_denominator;
}

// transform_x / transform_y of the logical position base + part / parts, with
// the same rounding, so the edges of image pixels between logical pixels land
// where the edges of drawn objects of the same size land
int transform_x_fraction(int base, int part, int parts)
{
    const int area_relative = view_transform.offset_x +
                              scale_view(static_cast<long long>(base) * parts + part,
                                         view_transform.scale_numerator,
                                         view_transform.scale_denominator * parts);
    return view_transform.area_x +
           (area_relative * view_transform.area_scale_numerator) / view_transform.area_scale_denominator;
}

int transform_y_fraction(int base, int part, int parts)
{
    const int area_relative = view_transform.offset_y +
                              scale_view(static_cast<long long>(base) * parts + part,
                                         view_transform.scale_y_numerator,
                                         view_transform.scale_y_denominator * parts);
    return view_transform.area_y +
           (area_relative * view_transform.area_scale_numerator) / view_transform.area_scale_denominator;
}

const std::uint8_t *glyph_for(char character)
{
    static constexpr std::uint8_t ALPHABET[][5] = {
        {0x7E, 0x09, 0x09, 0x7E, 0x00}, // A
        {0x7F, 0x49, 0x49, 0x36, 0x00}, // B
        {0x3E, 0x41, 0x41, 0x22, 0x00}, // C
        {0x7F, 0x41, 0x41, 0x3E, 0x00}, // D
        {0x7F, 0x49, 0x49, 0x41, 0x00}, // E
        {0x7F, 0x09, 0x09, 0x01, 0x00}, // F
        {0x3E, 0x41, 0x49, 0x7A, 0x00}, // G
        {0x7F, 0x08, 0x08, 0x7F, 0x00}, // H
        {0x41, 0x7F, 0x41, 0x00, 0x00}, // I
        {0x20, 0x40, 0x41, 0x3F, 0x00}, // J
        {0x7F, 0x08, 0x14, 0x63, 0x00}, // K
        {0x7F, 0x40, 0x40, 0x40, 0x00}, // L
        {0x7F, 0x02, 0x04, 0x02, 0x7F}, // M
        {0x7F, 0x06, 0x18, 0x7F, 0x00}, // N
        {0x3E, 0x41, 0x41, 0x3E, 0x00}, // O
        {0x7F, 0x09, 0x09, 0x06, 0x00}, // P
        {0x3E, 0x41, 0x61, 0x7E, 0x00}, // Q
        {0x7F, 0x09, 0x19, 0x66, 0x00}, // R
        {0x26, 0x49, 0x49, 0x32, 0x00}, // S
        {0x01, 0x7F, 0x01, 0x00, 0x00}, // T
        {0x3F, 0x40, 0x40, 0x3F, 0x00}, // U
        {0x1F, 0x20, 0x40, 0x20, 0x1F}, // V
        {0x7F, 0x20, 0x18, 0x20, 0x7F}, // W
        {0x63, 0x14, 0x08, 0x14, 0x63}, // X
        {0x07, 0x08, 0x70, 0x08, 0x07}, // Y
        {0x61, 0x51, 0x49, 0x45, 0x43}, // Z
    };
    static constexpr std::uint8_t DIGITS[][5] = {
        {0x3E, 0x51, 0x49, 0x45, 0x3E}, // 0
        {0x00, 0x42, 0x7F, 0x40, 0x00}, // 1
        {0x62, 0x51, 0x49, 0x49, 0x46}, // 2
        {0x22, 0x41, 0x49, 0x49, 0x36}, // 3
        {0x18, 0x14, 0x12, 0x7F, 0x10}, // 4
        {0x2F, 0x49, 0x49, 0x49, 0x31}, // 5
        {0x3E, 0x49, 0x49, 0x49, 0x32}, // 6
        {0x01, 0x71, 0x09, 0x05, 0x03}, // 7
        {0x36, 0x49, 0x49, 0x49, 0x36}, // 8
        {0x26, 0x49, 0x49, 0x49, 0x3E}, // 9
    };
    static constexpr std::uint8_t SPACE[] = {0x00, 0x00, 0x00, 0x00, 0x00};
    static constexpr std::uint8_t HYPHEN[] = {0x08, 0x08, 0x08, 0x08, 0x00};
    static constexpr std::uint8_t COLON[] = {0x00, 0x36, 0x36, 0x00, 0x00};
    static constexpr std::uint8_t SLASH[] = {0x60, 0x18, 0x06, 0x00, 0x00};
    static constexpr std::uint8_t PERCENT[] = {0x23, 0x13, 0x08, 0x64, 0x62};
    static constexpr std::uint8_t PERIOD[] = {0x00, 0x60, 0x60, 0x00, 0x00};
    static constexpr std::uint8_t COMMA[] = {0x00, 0x40, 0x20, 0x00, 0x00};
    static constexpr std::uint8_t UNDERSCORE[] = {0x40, 0x40, 0x40, 0x40, 0x40};
    static constexpr std::uint8_t PLUS[] = {0x08, 0x08, 0x3E, 0x08, 0x08};
    static constexpr std::uint8_t EQUALS[] = {0x14, 0x14, 0x14, 0x14, 0x00};
    static constexpr std::uint8_t EXCLAMATION[] = {0x00, 0x00, 0x5F, 0x00, 0x00};
    static constexpr std::uint8_t QUESTION[] = {0x02, 0x01, 0x51, 0x09, 0x06};
    static constexpr std::uint8_t OPEN_PAREN[] = {0x00, 0x1C, 0x22, 0x41, 0x00};
    static constexpr std::uint8_t CLOSE_PAREN[] = {0x00, 0x41, 0x22, 0x1C, 0x00};
    static constexpr std::uint8_t OPEN_BRACKET[] = {0x00, 0x7F, 0x41, 0x41, 0x00};
    static constexpr std::uint8_t CLOSE_BRACKET[] = {0x00, 0x41, 0x41, 0x7F, 0x00};
    static constexpr std::uint8_t LESS_THAN[] = {0x08, 0x14, 0x22, 0x41, 0x00};
    static constexpr std::uint8_t GREATER_THAN[] = {0x41, 0x22, 0x14, 0x08, 0x00};
    static constexpr std::uint8_t UNKNOWN[] = {0x02, 0x01, 0x59, 0x05, 0x02};

    if ((character >= 'A') && (character <= 'Z'))
    {
        return ALPHABET[character - 'A'];
    }
    if ((character >= '0') && (character <= '9'))
    {
        return DIGITS[character - '0'];
    }
    switch (character)
    {
        case ' ':
            return SPACE;
        case '-':
            return HYPHEN;
        case ':':
            return COLON;
        case '/':
            return SLASH;
        case '%':
            return PERCENT;
        case '.':
            return PERIOD;
        case ',':
            return COMMA;
        case '_':
            return UNDERSCORE;
        case '+':
            return PLUS;
        case '=':
            return EQUALS;
        case '!':
            return EXCLAMATION;
        case '?':
            return QUESTION;
        case '(':
            return OPEN_PAREN;
        case ')':
            return CLOSE_PAREN;
        case '[':
            return OPEN_BRACKET;
        case ']':
            return CLOSE_BRACKET;
        case '<':
            return LESS_THAN;
        case '>':
            return GREATER_THAN;
        default:
            return UNKNOWN;
    }
}

void write_pixel(int x, int y, std::uint16_t color)
{
    if ((x < view_transform.clip_x) || (x >= view_transform.clip_x + view_transform.clip_width) ||
        (y < view_transform.clip_y) || (y >= view_transform.clip_y + view_transform.clip_height) ||
        (x < 0) || (x >= target_width) || (y < 0) || (y >= target_height))
    {
        return;
    }

    const std::size_t offset = static_cast<std::size_t>(y) * target_width + x;
    frame[offset] = color;
}

std::uint16_t blend_rgb565(std::uint16_t background, std::uint16_t foreground, std::uint8_t alpha)
{
    if (alpha == 0)
    {
        return background;
    }
    if (alpha == 255)
    {
        return foreground;
    }
    const int inverse = 255 - alpha;
    const int red = (((background >> 11U) & 0x1FU) * inverse + ((foreground >> 11U) & 0x1FU) * alpha + 127) / 255;
    const int green = (((background >> 5U) & 0x3FU) * inverse + ((foreground >> 5U) & 0x3FU) * alpha + 127) / 255;
    const int blue = ((background & 0x1FU) * inverse + (foreground & 0x1FU) * alpha + 127) / 255;
    return static_cast<std::uint16_t>((red << 11U) | (green << 5U) | blue);
}

void fill_rgb565(std::uint16_t *destination, std::size_t count, std::uint16_t color)
{
    if ((destination == nullptr) || (count == 0))
    {
        return;
    }
    if ((reinterpret_cast<std::uintptr_t>(destination) & 0x03U) != 0U)
    {
        *destination++ = color;
        --count;
    }
    const std::uint32_t packed = static_cast<std::uint32_t>(color) |
                                 (static_cast<std::uint32_t>(color) << 16U);
    auto *wide_destination = reinterpret_cast<std::uint32_t *>(destination);
    std::fill_n(wide_destination, count / 2U, packed);
    if ((count & 1U) != 0U)
    {
        destination[count - 1U] = color;
    }
}

// Draws one character cell. The glyph is rasterized at the physical size of the
// transformed cell, so scaled VT content stays sharp.
// Blends a glyph's coverage into the frame at physical position left/top. Bold
// smears each covered pixel bold_extra pixels to the right, but not past
// smear_right: a bold glyph stays inside its character cell, so it looks the
// same in an object exactly as wide as the cell, which clips at the cell edge
// (AEF IVA 38298: 6x8 bold in a 6 px wide Output String against a 10 px one).
void blit_glyph(const vt_font::Glyph &glyph,
                int left,
                int top,
                std::uint16_t color,
                int bold_extra,
                int smear_right = std::numeric_limits<int>::max())
{
    const int width = glyph.width;
    const int height = glyph.height;
    const int clip_left = std::max(0, view_transform.clip_x);
    const int clip_top = std::max(0, view_transform.clip_y);
    const int clip_right = std::min(target_width, view_transform.clip_x + view_transform.clip_width);
    const int clip_bottom = std::min(target_height, view_transform.clip_y + view_transform.clip_height);
    for (int row = std::max(0, clip_top - top); row < height; ++row)
    {
        const int physical_y = top + row;
        if (physical_y >= clip_bottom)
        {
            break;
        }
        const std::uint8_t *coverage = glyph.alpha + static_cast<std::size_t>(row) * width;
        std::uint16_t *line = frame + static_cast<std::size_t>(physical_y) * target_width;
        for (int column = 0; column < width; ++column)
        {
            const std::uint8_t alpha = coverage[column];
            if (alpha == 0)
            {
                continue;
            }
            const int physical_left = std::max(clip_left, left + column);
            const int own_right = left + column + 1;
            const int physical_right =
                std::min(clip_right, std::max(own_right, std::min(own_right + bold_extra, smear_right)));
            for (int physical_x = physical_left; physical_x < physical_right; ++physical_x)
            {
                line[physical_x] = blend_rgb565(line[physical_x], color, alpha);
            }
        }
    }
}

// Bold strokes are widened by about 5 % of the cell height (Roboto Bold's
// stems are about that much wider than Regular's), at least 1 pixel
int bold_extra_pixels(int physical_height)
{
    return std::max(1, (physical_height + 10) / 20);
}

bool draw_glyph(int x, int y, int character_width, int character_height,
                std::uint16_t codepoint, std::uint16_t color, bool bold, bool italic = false)
{
    const int left = transform_x(x);
    const int top = transform_y(y);
    const int width = transform_x(x + character_width) - left;
    const int height = transform_y(y + character_height) - top;
    if ((width <= 0) || (height <= 0))
    {
        return true;
    }
    const vt_font::Glyph *glyph = vt_font::get(codepoint, width, height, italic);
    if (glyph == nullptr)
    {
        return false;
    }

    const int bold_extra = bold ? bold_extra_pixels(height) : 0;
    blit_glyph(*glyph, left + glyph->left, top, color, bold_extra, left + width);
    return true;
}

esp_err_t fill_rect_raw(int x, int y, int width, int height, std::uint16_t color)
{
    if (!lcd_panel::is_ready() || !frame_in_progress)
    {
        return ESP_ERR_INVALID_STATE;
    }
    if ((width <= 0) || (height <= 0))
    {
        return ESP_OK;
    }

    const int x_start = std::max({0, x, view_transform.clip_x});
    const int y_start = std::max({0, y, view_transform.clip_y});
    const int x_end = std::min({target_width, x + width, view_transform.clip_x + view_transform.clip_width});
    const int y_end = std::min({target_height, y + height, view_transform.clip_y + view_transform.clip_height});
    if ((x_start >= x_end) || (y_start >= y_end))
    {
        return ESP_OK;
    }

    for (int row = y_start; row < y_end; ++row)
    {
        std::uint16_t *line = frame + static_cast<std::size_t>(row) * target_width + x_start;
        fill_rgb565(line, static_cast<std::size_t>(x_end - x_start), color);
    }
    return ESP_OK;
}
}

namespace lcd_panel
{
std::uint16_t decode_iso8859(std::uint8_t value, TextEncoding encoding)
{
    return decode_character(value, encoding);
}

esp_err_t init()
{
    if (frame_mutex != nullptr)
    {
        return ESP_OK;
    }

    ESP_RETURN_ON_ERROR(lcd_backend::init(), TAG, "LCD init failed");
    frame_mutex = xSemaphoreCreateMutex();
    if (frame_mutex == nullptr)
    {
        ESP_LOGE(TAG, "LCD frame mutex allocation failed");
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

bool is_ready()
{
    return (frame_mutex != nullptr) && (lcd_backend::draw_buffer() != nullptr);
}

esp_err_t begin_frame()
{
    if (!is_ready())
    {
        return ESP_ERR_INVALID_STATE;
    }

    if (xSemaphoreTake(frame_mutex, pdMS_TO_TICKS(150)) != pdTRUE)
    {
        return ESP_ERR_TIMEOUT;
    }

    frame = lcd_backend::draw_buffer();
    frame_in_progress = true;
    frame_clip_active = false;
    ++frame_generation_count;
    use_full_screen();
    return ESP_OK;
}

void set_view_transform(int offset_x, int offset_y, int scale_numerator, int scale_denominator)
{
    set_view_transform_xy(offset_x,
                          offset_y,
                          scale_numerator,
                          scale_denominator,
                          scale_numerator,
                          scale_denominator);
}

void set_view_transform_xy(int offset_x,
                           int offset_y,
                           int scale_x_numerator,
                           int scale_x_denominator,
                           int scale_y_numerator,
                           int scale_y_denominator)
{
    view_transform.offset_x = offset_x;
    view_transform.offset_y = offset_y;
    view_transform.scale_numerator = std::max(1, scale_x_numerator);
    view_transform.scale_denominator = std::max(1, scale_x_denominator);
    view_transform.scale_y_numerator = std::max(1, scale_y_numerator);
    view_transform.scale_y_denominator = std::max(1, scale_y_denominator);
}

bool set_view_rounding(bool nearest)
{
    const bool previous = view_transform.round_to_nearest;
    view_transform.round_to_nearest = nearest;
    return previous;
}

void reset_view_transform()
{
    view_transform.offset_x = 0;
    view_transform.offset_y = 0;
    view_transform.scale_numerator = 1;
    view_transform.scale_denominator = 1;
    view_transform.scale_y_numerator = 1;
    view_transform.scale_y_denominator = 1;
}

void apply_frame_clip()
{
    if (!frame_clip_active)
    {
        return;
    }
    const int left = std::max(view_transform.clip_x, frame_clip.x);
    const int top = std::max(view_transform.clip_y, frame_clip.y);
    const int right = std::min(view_transform.clip_x + view_transform.clip_width, frame_clip.x + frame_clip.width);
    const int bottom = std::min(view_transform.clip_y + view_transform.clip_height, frame_clip.y + frame_clip.height);
    view_transform.clip_x = left;
    view_transform.clip_y = top;
    view_transform.clip_width = std::max(0, right - left);
    view_transform.clip_height = std::max(0, bottom - top);
}

void set_clip_rect(int x, int y, int width, int height)
{
    view_transform.clip_x = to_lcd_x(x);
    view_transform.clip_y = to_lcd_y(y);
    view_transform.clip_width = std::max(0, to_lcd_x(x + width) - view_transform.clip_x);
    view_transform.clip_height = std::max(0, to_lcd_y(y + height) - view_transform.clip_y);
    apply_frame_clip();
}

void reset_clip_rect()
{
    view_transform.clip_x = view_transform.area_x;
    view_transform.clip_y = view_transform.area_y;
    view_transform.clip_width = view_transform.area_width;
    view_transform.clip_height = view_transform.area_height;
    apply_frame_clip();
}

Rect get_clip_rect()
{
    return Rect{ view_transform.clip_x, view_transform.clip_y, view_transform.clip_width, view_transform.clip_height };
}

void restore_clip_rect(const Rect &rect)
{
    view_transform.clip_x = rect.x;
    view_transform.clip_y = rect.y;
    view_transform.clip_width = rect.width;
    view_transform.clip_height = rect.height;
    apply_frame_clip();
}

void intersect_clip_rect(int x, int y, int width, int height)
{
    const Rect rect = to_lcd_rect(x, y, width, height);
    const int left = std::max(view_transform.clip_x, rect.x);
    const int top = std::max(view_transform.clip_y, rect.y);
    const int right = std::min(view_transform.clip_x + view_transform.clip_width, rect.x + rect.width);
    const int bottom = std::min(view_transform.clip_y + view_transform.clip_height, rect.y + rect.height);
    view_transform.clip_x = left;
    view_transform.clip_y = top;
    view_transform.clip_width = std::max(0, right - left);
    view_transform.clip_height = std::max(0, bottom - top);
}

void set_frame_clip(const Rect &rect)
{
    frame_clip = rect;
    frame_clip_active = true;
    reset_clip_rect();
}

void clear_frame_clip()
{
    frame_clip_active = false;
    reset_clip_rect();
}

Rect to_lcd_rect(int x, int y, int width, int height)
{
    const int left = transform_x(x);
    const int top = transform_y(y);
    return Rect{ left, top, transform_x(x + width) - left, transform_y(y + height) - top };
}

std::uint32_t frame_generation()
{
    return frame_generation_count;
}

bool supports_partial_present()
{
    return lcd_backend::supports_partial_present();
}

esp_err_t present_rects(const Rect *rects, int count)
{
    if (!is_ready() || !frame_in_progress)
    {
        return ESP_ERR_INVALID_STATE;
    }

    esp_err_t result = ESP_OK;
    for (int index = 0; (index < count) && (result == ESP_OK); ++index)
    {
        const int left = std::max(0, rects[index].x);
        const int top = std::max(0, rects[index].y);
        const int right = std::min(board::LCD_WIDTH, rects[index].x + rects[index].width);
        const int bottom = std::min(board::LCD_HEIGHT, rects[index].y + rects[index].height);
        if ((left < right) && (top < bottom))
        {
            result = lcd_backend::present_rect(left, top, right - left, bottom - top);
        }
    }
    if ((result != ESP_OK) && last_present_ok)
    {
        ESP_LOGW(TAG, "Partial present failed: %s", esp_err_to_name(result));
    }
    last_present_ok = (result == ESP_OK);
    frame_clip_active = false;
    frame_in_progress = false;
    xSemaphoreGive(frame_mutex);
    return result;
}

void use_full_screen()
{
    view_transform.area_x = 0;
    view_transform.area_y = 0;
    view_transform.area_width = target_width;
    view_transform.area_height = target_height;
    view_transform.area_scale_numerator = 1;
    view_transform.area_scale_denominator = 1;
    reset_view_transform();
    reset_clip_rect();
}

void use_ui_area()
{
    view_transform.area_x = board::UI_X;
    view_transform.area_y = board::UI_Y;
    view_transform.area_width = board::UI_SCREEN_WIDTH;
    view_transform.area_height = board::UI_SCREEN_HEIGHT;
    view_transform.area_scale_numerator = board::UI_SCALE_NUMERATOR;
    view_transform.area_scale_denominator = board::UI_SCALE_DENOMINATOR;
    reset_view_transform();
    reset_clip_rect();
}

int to_lcd_x(int x)
{
    return view_transform.area_x + (x * view_transform.area_scale_numerator) / view_transform.area_scale_denominator;
}

int to_lcd_y(int y)
{
    return view_transform.area_y + (y * view_transform.area_scale_numerator) / view_transform.area_scale_denominator;
}

bool copy_frame(std::uint16_t *destination)
{
    if (!is_ready() || (destination == nullptr) || !lcd_backend::supports_partial_present())
    {
        ESP_LOGW(TAG, "Screenshot: no draw buffer to copy");
        return false;
    }
    // The capture task can wait: a long render (large patterns, wide
    // ellipses) holds the frame for more than half a second, and a discarded
    // frame leaves the buffer stale until the next frame is shown
    const std::int64_t started = esp_timer_get_time();
    constexpr std::int64_t LIMIT_US = 3000LL * 1000;
    while (true)
    {
        const std::int64_t left_ms = (LIMIT_US - (esp_timer_get_time() - started)) / 1000;
        if ((left_ms <= 0) || (xSemaphoreTake(frame_mutex, pdMS_TO_TICKS(left_ms)) != pdTRUE))
        {
            ESP_LOGW(TAG, "Screenshot: no shown frame within 3000 ms (%s)",
                     last_present_ok ? "frame still being drawn" : "last frame not shown");
            return false;
        }
        if (last_present_ok)
        {
            break;
        }
        xSemaphoreGive(frame_mutex);
        vTaskDelay(pdMS_TO_TICKS(20));
    }
    const std::int64_t waited_ms = (esp_timer_get_time() - started) / 1000;
    if (waited_ms >= 500)
    {
        ESP_LOGI(TAG, "Screenshot: waited %lld ms for the frame", static_cast<long long>(waited_ms));
    }
    std::memcpy(destination,
                lcd_backend::draw_buffer(),
                static_cast<std::size_t>(board::LCD_WIDTH) * board::LCD_HEIGHT * sizeof(std::uint16_t));
    xSemaphoreGive(frame_mutex);
    return true;
}

void discard_frame()
{
    if (!is_ready() || !frame_in_progress)
    {
        return;
    }
    // The draw buffer no longer holds what the LCD shows
    last_present_ok = false;
    frame_clip_active = false;
    frame_in_progress = false;
    xSemaphoreGive(frame_mutex);
}

esp_err_t present()
{
    if (!is_ready() || !frame_in_progress)
    {
        return ESP_ERR_INVALID_STATE;
    }

    const esp_err_t result = lcd_backend::present();
    if ((result != ESP_OK) && last_present_ok)
    {
        ESP_LOGW(TAG, "Present failed: %s", esp_err_to_name(result));
    }
    last_present_ok = (result == ESP_OK);
    frame_clip_active = false;
    frame_in_progress = false;
    xSemaphoreGive(frame_mutex);
    return result;
}

// State of the LCD frame while an offscreen buffer is drawn into
struct SavedTarget
{
    std::uint16_t *frame = nullptr;
    bool frame_in_progress = false;
    bool frame_clip_active = false;
    lcd_panel::Rect frame_clip;
    ViewTransform view_transform;
};
SavedTarget saved_target;
bool offscreen_active = false;

esp_err_t begin_offscreen(std::uint16_t *pixels, int width, int height)
{
    if ((frame_mutex == nullptr) || (pixels == nullptr) || (width <= 0) || (height <= 0))
    {
        return ESP_ERR_INVALID_ARG;
    }
    if (xSemaphoreTake(frame_mutex, pdMS_TO_TICKS(500)) != pdTRUE)
    {
        return ESP_ERR_TIMEOUT;
    }
    saved_target = SavedTarget{ frame, frame_in_progress, frame_clip_active, frame_clip, view_transform };
    offscreen_active = true;
    frame = pixels;
    target_width = width;
    target_height = height;
    frame_in_progress = true;
    frame_clip_active = false;
    use_full_screen();
    return ESP_OK;
}

void end_offscreen()
{
    if (!offscreen_active)
    {
        return;
    }
    frame = saved_target.frame;
    frame_in_progress = saved_target.frame_in_progress;
    frame_clip_active = saved_target.frame_clip_active;
    frame_clip = saved_target.frame_clip;
    view_transform = saved_target.view_transform;
    target_width = board::LCD_WIDTH;
    target_height = board::LCD_HEIGHT;
    offscreen_active = false;
    xSemaphoreGive(frame_mutex);
}

esp_err_t fill(std::uint16_t color)
{
    if (!is_ready() || !frame_in_progress)
    {
        return ESP_ERR_INVALID_STATE;
    }

    if (frame_clip_active)
    {
        return fill_rect_raw(frame_clip.x, frame_clip.y, frame_clip.width, frame_clip.height, color);
    }
    fill_rgb565(frame, static_cast<std::size_t>(target_width) * target_height, color);
    return ESP_OK;
}

std::uint16_t read_pixel(int x, int y, std::uint16_t fallback)
{
    const int lcd_x = transform_x(x);
    const int lcd_y = transform_y(y);
    if (!lcd_panel::is_ready() || !frame_in_progress || (frame == nullptr) || (lcd_x < 0) || (lcd_y < 0) ||
        (lcd_x >= target_width) || (lcd_y >= target_height))
    {
        return fallback;
    }
    return frame[static_cast<std::size_t>(lcd_y) * target_width + lcd_x];
}

esp_err_t fill_lcd_rect(int x, int y, int width, int height, std::uint16_t color)
{
    return fill_rect_raw(x, y, width, height, color);
}

esp_err_t fill_rect(int x, int y, int width, int height, std::uint16_t color)
{
    const int transformed_x = transform_x(x);
    const int transformed_y = transform_y(y);
    const int transformed_right = transform_x(x + width);
    const int transformed_bottom = transform_y(y + height);
    return fill_rect_raw(transformed_x,
                         transformed_y,
                         transformed_right - transformed_x,
                         transformed_bottom - transformed_y,
                         color);
}

esp_err_t blend_rect(int x, int y, int width, int height, std::uint16_t color, std::uint8_t alpha)
{
    if (alpha == 255)
    {
        return fill_rect(x, y, width, height, color);
    }
    if (!is_ready() || !frame_in_progress)
    {
        return ESP_ERR_INVALID_STATE;
    }
    const Rect rect = to_lcd_rect(x, y, width, height);
    const int x_start = std::max({0, rect.x, view_transform.clip_x});
    const int y_start = std::max({0, rect.y, view_transform.clip_y});
    const int x_end = std::min({target_width, rect.x + rect.width, view_transform.clip_x + view_transform.clip_width});
    const int y_end = std::min({target_height, rect.y + rect.height, view_transform.clip_y + view_transform.clip_height});
    for (int row = y_start; row < y_end; ++row)
    {
        std::uint16_t *line = frame + static_cast<std::size_t>(row) * target_width;
        for (int column = x_start; column < x_end; ++column)
        {
            line[column] = blend_rgb565(line[column], color, alpha);
        }
    }
    return ESP_OK;
}

// Both planes have the width of the LCD and a quarter of its height: taller
// objects are drawn in several bands, which saves PSRAM. Allocated for the
// first object with a non-opaque colour, then kept.
constexpr int LAYER_ROWS = board::LCD_HEIGHT / 4;
std::uint16_t *layer_planes = nullptr;
struct LayerState
{
    bool active = false;
    Rect area;
    std::uint16_t *frame = nullptr;
    bool frame_clip_active = false;
    Rect frame_clip;
    Rect clip;
};
LayerState layer;

// Row layer.area.y of the frame is row 0 of the plane
std::uint16_t *layer_plane(int plane)
{
    return layer_planes + static_cast<std::size_t>(plane) * LAYER_ROWS * board::LCD_WIDTH;
}

void clear_layer_plane(int plane, std::uint16_t value)
{
    for (int row = 0; row < layer.area.height; ++row)
    {
        fill_rgb565(layer_plane(plane) + static_cast<std::size_t>(row) * target_width + layer.area.x,
                    static_cast<std::size_t>(layer.area.width),
                    value);
    }
    // Drawing is clipped to the area, so only its rows are ever addressed
    frame = layer_plane(plane) - static_cast<std::ptrdiff_t>(layer.area.y) * target_width;
}

bool begin_layer(Rect &area)
{
    if (!is_ready() || !frame_in_progress || layer.active || (target_width > board::LCD_WIDTH))
    {
        return false;
    }
    if (layer_planes == nullptr)
    {
        layer_planes = static_cast<std::uint16_t *>(heap_caps_malloc(
            2U * static_cast<std::size_t>(LAYER_ROWS) * board::LCD_WIDTH * sizeof(std::uint16_t), MALLOC_CAP_SPIRAM));
        if (layer_planes == nullptr)
        {
            static bool logged = false;
            if (!logged)
            {
                logged = true;
                ESP_LOGW(TAG, "No memory for transparent colours, drawing them opaque");
            }
            return false;
        }
    }
    const int left = std::max({0, area.x, view_transform.clip_x});
    const int top = std::max({0, area.y, view_transform.clip_y});
    const int right = std::min({target_width, area.x + area.width, view_transform.clip_x + view_transform.clip_width});
    const int bottom = std::min({target_height, area.y + area.height, view_transform.clip_y + view_transform.clip_height});
    if ((left >= right) || (top >= bottom))
    {
        return false;
    }
    area = Rect{ left, top, right - left, std::min(bottom - top, LAYER_ROWS) };
    layer = LayerState{ true, area, frame, frame_clip_active, frame_clip, get_clip_rect() };
    // As the frame clip, so that every clip set while drawing stays inside it
    frame_clip = area;
    frame_clip_active = true;
    apply_frame_clip();
    clear_layer_plane(0, alpha_layer::EMPTY_COLOUR);
    return true;
}

void next_layer_plane()
{
    if (layer.active)
    {
        clear_layer_plane(1, alpha_layer::EMPTY_TRANSMITTANCE);
    }
}

void end_layer(bool show)
{
    if (!layer.active)
    {
        return;
    }
    frame = layer.frame;
    frame_clip_active = layer.frame_clip_active;
    frame_clip = layer.frame_clip;
    restore_clip_rect(layer.clip);
    layer.active = false;
    if (!show)
    {
        return;
    }
    for (int row = 0; row < layer.area.height; ++row)
    {
        const std::size_t offset = static_cast<std::size_t>(row) * target_width + layer.area.x;
        const std::uint16_t *colours = layer_plane(0) + offset;
        const std::uint16_t *through = layer_plane(1) + offset;
        std::uint16_t *line = frame + static_cast<std::size_t>(layer.area.y + row) * target_width + layer.area.x;
        for (int column = 0; column < layer.area.width; ++column)
        {
            if (through[column] != alpha_layer::EMPTY_TRANSMITTANCE)
            {
                line[column] = alpha_layer::composite(line[column], colours[column], through[column]);
            }
        }
    }
}

esp_err_t draw_rgb565(int x, int y, int width, int height, const std::uint16_t *pixels,
                      int source_width, int source_height)
{
    // The image fills the logical width x height rectangle; its pixel data may
    // have a different resolution (source_width x source_height, 0 = same).
    source_width = source_width > 0 ? source_width : width;
    source_height = source_height > 0 ? source_height : height;
    if (!is_ready() || !frame_in_progress)
    {
        return ESP_ERR_INVALID_STATE;
    }
    if ((pixels == nullptr) || (width <= 0) || (height <= 0))
    {
        return ESP_ERR_INVALID_ARG;
    }

    const int transformed_x = transform_x(x);
    const int transformed_y = transform_y(y);
    const int transformed_right = transform_x(x + width);
    const int transformed_bottom = transform_y(y + height);
    const int transformed_width = transformed_right - transformed_x;
    const int transformed_height = transformed_bottom - transformed_y;
    const int x_start = std::max({0, transformed_x, view_transform.clip_x});
    const int y_start = std::max({0, transformed_y, view_transform.clip_y});
    const int x_end = std::min({target_width, transformed_right, view_transform.clip_x + view_transform.clip_width});
    const int y_end = std::min({target_height, transformed_bottom, view_transform.clip_y + view_transform.clip_height});
    if ((x_start >= x_end) || (y_start >= y_end))
    {
        return ESP_OK;
    }

    // Image pixel i covers the physical pixels from the transformed position of
    // its left edge, x + i * width / source_width, up to that of the next one,
    // rounded like every other edge (scale_rounded). A linear mapping of the
    // physical span puts some image pixel edges one pixel off the edges of
    // drawn objects at a fractional scale (AEF IVA Graphics Context pixels).
    const auto x_edge = [&](int index) { return transform_x_fraction(x, index * width, source_width); };
    const auto y_edge = [&](int index) { return transform_y_fraction(y, index * height, source_height); };
    const auto first_index = [](int physical, int start, int span, int count, const auto &edge) {
        int index = std::clamp(((physical - start) * count) / std::max(1, span), 0, count - 1);
        while ((index > 0) && (edge(index) > physical))
        {
            --index;
        }
        while ((index < count - 1) && (edge(index + 1) <= physical))
        {
            ++index;
        }
        return index;
    };
    const bool same_width = (transformed_width == source_width);
    const int first_source_x = same_width ? (x_start - transformed_x) :
                                            first_index(x_start, transformed_x, transformed_width, source_width, x_edge);
    int source_y = first_index(y_start, transformed_y, transformed_height, source_height, y_edge);
    int next_y_edge = (source_y < source_height - 1) ? y_edge(source_y + 1) : y_end;
    for (int row = y_start; row < y_end; ++row)
    {
        while ((source_y < source_height - 1) && (next_y_edge <= row))
        {
            ++source_y;
            next_y_edge = (source_y < source_height - 1) ? y_edge(source_y + 1) : y_end;
        }
        std::uint16_t *destination = frame + static_cast<std::size_t>(row) * target_width + x_start;
        const std::uint16_t *source_row = pixels + static_cast<std::size_t>(source_y) * source_width;
        if (same_width)
        {
            std::memcpy(destination,
                        source_row + first_source_x,
                        static_cast<std::size_t>(x_end - x_start) * sizeof(std::uint16_t));
            continue;
        }
        int source_x = first_source_x;
        int next_x_edge = (source_x < source_width - 1) ? x_edge(source_x + 1) : x_end;
        for (int column = x_start; column < x_end; ++column)
        {
            while ((source_x < source_width - 1) && (next_x_edge <= column))
            {
                ++source_x;
                next_x_edge = (source_x < source_width - 1) ? x_edge(source_x + 1) : x_end;
            }
            *destination++ = source_row[source_x];
        }
    }
    return ESP_OK;
}

esp_err_t draw_rgba(int x, int y, int width, int height, const std::uint32_t *pixels, int source_width, int source_height)
{
    if (!is_ready() || !frame_in_progress)
    {
        return ESP_ERR_INVALID_STATE;
    }
    if ((pixels == nullptr) || (width <= 0) || (height <= 0) || (source_width <= 0) || (source_height <= 0))
    {
        return ESP_ERR_INVALID_ARG;
    }
    const int left = transform_x(x);
    const int top = transform_y(y);
    const int right = transform_x(x + width);
    const int bottom = transform_y(y + height);
    const int x_start = std::max({0, left, view_transform.clip_x});
    const int y_start = std::max({0, top, view_transform.clip_y});
    const int x_end = std::min({target_width, right, view_transform.clip_x + view_transform.clip_width});
    const int y_end = std::min({target_height, bottom, view_transform.clip_y + view_transform.clip_height});
    for (int row = y_start; row < y_end; ++row)
    {
        int first_y = 0;
        int last_y = 0;
        scaled_graphic::source_span(row - top, bottom - top, source_height, first_y, last_y);
        std::uint16_t *line = frame + static_cast<std::size_t>(row) * target_width;
        for (int column = x_start; column < x_end; ++column)
        {
            int first_x = 0;
            int last_x = 0;
            scaled_graphic::source_span(column - left, right - left, source_width, first_x, last_x);
            line[column] = scaled_graphic::blend(
                line[column], scaled_graphic::average(pixels, source_width, first_x, last_x, first_y, last_y));
        }
    }
    return ESP_OK;
}

namespace
{
int physical_thickness(int thickness)
{
    const int numerator = view_transform.scale_numerator * view_transform.area_scale_numerator;
    const int denominator = view_transform.scale_denominator * view_transform.area_scale_denominator;
    // Nearest physical width: AEF IVA 34865 expects a 20 px pen at 5/3 as
    // round(33.3) = 33 px, like the rectangle edges from to_lcd_rect()
    return std::max(1, (thickness * numerator + denominator / 2) / denominator);
}

void map_line_ends_to_pixels(int start, int end, int thickness, int brush, int (*transform)(int),
                             int &physical_start, int &physical_end)
{
    // The pen covers thickness / 2 logical pixels before the centre and
    // (thickness - 1) / 2 after it. Each end is placed so the physical brush
    // covers the physical pixels of that logical pen, also at a fractional
    // scale; at 1:1 this is the centre itself.
    const int before = thickness / 2;
    const int after = (thickness - 1) / 2;
    const int brush_before = brush / 2;
    const int brush_after = (brush - 1) / 2;
    const auto low_end = [&](int centre) { return transform(centre - before) + brush_before; };
    const auto high_end = [&](int centre) { return transform(centre + after + 1) - 1 - brush_after; };
    if (start == end)
    {
        physical_start = (low_end(start) + high_end(start)) / 2;
        physical_end = physical_start;
        return;
    }
    const bool ascending = start < end;
    physical_start = ascending ? low_end(start) : high_end(start);
    physical_end = ascending ? high_end(end) : low_end(end);
    if (ascending ? (physical_start > physical_end) : (physical_start < physical_end))
    {
        // Shorter than the brush: one position in the middle
        physical_start = (physical_start + physical_end) / 2;
        physical_end = physical_start;
    }
}

// Bresenham line in physical pixels with a square brush exactly thickness
// pixels wide, thickness / 2 before the centre and (thickness - 1) / 2 after it
void draw_physical_line(int x0, int y0, int x1, int y1, std::uint16_t color, int thickness)
{
    const int delta_x = std::abs(x1 - x0);
    const int delta_y = -std::abs(y1 - y0);
    const int step_x = x0 < x1 ? 1 : -1;
    const int step_y = y0 < y1 ? 1 : -1;
    int error = delta_x + delta_y;
    const int before = thickness / 2;
    const int after = (thickness - 1) / 2;

    // The whole brush at the first point; after each step only the brush's
    // leading column (x step) and leading row (y step) are new, so the
    // result is the same union of brush squares at length x thickness cost
    // instead of length x thickness^2 (AEF IVA 34865 uses a 33 px pen).
    for (int offset_y = -before; offset_y <= after; ++offset_y)
    {
        for (int offset_x = -before; offset_x <= after; ++offset_x)
        {
            write_pixel(x0 + offset_x, y0 + offset_y, color);
        }
    }
    while ((x0 != x1) || (y0 != y1))
    {
        const int doubled_error = 2 * error;
        bool moved_x = false;
        bool moved_y = false;
        if (doubled_error >= delta_y)
        {
            error += delta_y;
            x0 += step_x;
            moved_x = true;
        }
        if (doubled_error <= delta_x)
        {
            error += delta_x;
            y0 += step_y;
            moved_y = true;
        }
        if (moved_x)
        {
            const int column = x0 + ((step_x > 0) ? after : -before);
            for (int offset_y = -before; offset_y <= after; ++offset_y)
            {
                write_pixel(column, y0 + offset_y, color);
            }
        }
        if (moved_y)
        {
            const int row = y0 + ((step_y > 0) ? after : -before);
            for (int offset_x = -before; offset_x <= after; ++offset_x)
            {
                write_pixel(x0 + offset_x, row, color);
            }
        }
    }
}
}

void draw_line(int x0, int y0, int x1, int y1, std::uint16_t color, int thickness)
{
    if (!is_ready() || !frame_in_progress || (thickness <= 0))
    {
        return;
    }
    draw_physical_line(transform_x(x0), transform_y(y0), transform_x(x1), transform_y(y1), color,
                       physical_thickness(thickness));
}

void draw_line_covering_ends(int x0, int y0, int x1, int y1, std::uint16_t color, int thickness)
{
    if (!is_ready() || !frame_in_progress || (thickness <= 0))
    {
        return;
    }
    const int brush = physical_thickness(thickness);
    int physical_x0 = 0;
    int physical_x1 = 0;
    int physical_y0 = 0;
    int physical_y1 = 0;
    map_line_ends_to_pixels(x0, x1, thickness, brush, transform_x, physical_x0, physical_x1);
    map_line_ends_to_pixels(y0, y1, thickness, brush, transform_y, physical_y0, physical_y1);
    draw_physical_line(physical_x0, physical_y0, physical_x1, physical_y1, color, brush);
}

void hatch_rect(int x, int y, int width, int height, int spacing, std::uint16_t color)
{
    if (!is_ready() || !frame_in_progress || (width <= 0) || (height <= 0) || (spacing <= 0))
    {
        return;
    }
    const Rect rect = to_lcd_rect(x, y, width, height);
    const int numerator = view_transform.scale_numerator * view_transform.area_scale_numerator;
    const int denominator = view_transform.scale_denominator * view_transform.area_scale_denominator;
    const int step = std::max(2, (spacing * numerator + (denominator / 2)) / denominator);
    const int thickness = std::min(step - 1, std::max(1, (numerator + denominator - 1) / denominator));
    const int left = std::max({ rect.x, view_transform.clip_x, 0 });
    const int top = std::max({ rect.y, view_transform.clip_y, 0 });
    const int right = std::min({ rect.x + rect.width, view_transform.clip_x + view_transform.clip_width, board::LCD_WIDTH });
    const int bottom = std::min({ rect.y + rect.height, view_transform.clip_y + view_transform.clip_height, board::LCD_HEIGHT });
    for (int row = top; row < bottom; ++row)
    {
        // Lines are anchored to the rectangle's corner, so clipping never moves
        // them: a line ends in each pixel whose diagonal index is a multiple of
        // step and covers the thickness - 1 pixels to its left. Start one line
        // early, as that line's band may still reach into the clip.
        const int diagonal = (left - rect.x) + (row - rect.y) + 1;
        int column = left + ((step - (diagonal % step)) % step) - (thickness - 1) - step;
        for (; column < right; column += step)
        {
            for (int offset = 0; offset < thickness; ++offset)
            {
                // The band of the last line can reach past the right edge
                if (((column + offset) >= left) && ((column + offset) < right))
                {
                    write_pixel(column + offset, row, color);
                }
            }
        }
    }
}

void draw_text(int x, int y, int scale, const char *text, std::uint16_t color)
{
    if ((text == nullptr) || (scale <= 0))
    {
        return;
    }

    // Cells 6 px wide per scale step and tall enough for accents and descenders;
    // the capitals cover the 5x7 box of the former bitmap font at (x, y), so
    // layouts keep their positions.
    const int cell_height = (23 * scale + 1) / 2;
    const int capital_top = (cell_height * 182 + 500) / 1000;
    draw_text_sized(x, y - capital_top, 6 * scale, cell_height, text, color, false, false, false, TextEncoding::UTF8);
}

void draw_text_sized(int x,
                     int y,
                     int character_width,
                     int character_height,
                     const char *text,
                     std::uint16_t color,
                     bool bold,
                     bool underlined,
                     bool crossed_out,
                     TextEncoding encoding,
                     bool italic)
{
    if (!is_ready() || !frame_in_progress || (text == nullptr) ||
        (character_width <= 0) || (character_height <= 0))
    {
        return;
    }

    // Rows and characters outside the clip are skipped early: VT strings can be
    // 65 KB long and mostly clipped away (AEF UT 11_1 data mask 4)
    const int row_top = transform_y(y);
    const int row_bottom = transform_y(y + character_height);
    if ((row_bottom <= view_transform.clip_y) || (row_top >= view_transform.clip_y + view_transform.clip_height))
    {
        return;
    }
    const int clip_left = view_transform.clip_x;
    const int clip_right = view_transform.clip_x + view_transform.clip_width;

    int cursor_x = x;
    int character_count = 0;
    for (const auto *character = reinterpret_cast<const unsigned char *>(text); *character != '\0';)
    {
        const std::uint16_t codepoint = (encoding == TextEncoding::UTF8) ?
                                            next_utf8_codepoint(character) :
                                            decode_character(*character++, encoding);
        ++character_count;
        const int glyph_left = transform_x(cursor_x);
        const int glyph_right = transform_x(cursor_x + character_width + (bold ? 1 : 0));
        if ((glyph_right <= clip_left) || (glyph_left >= clip_right))
        {
            cursor_x += character_width;
            continue;
        }
        if (draw_glyph(cursor_x, y, character_width, character_height, codepoint, color, bold, italic) ||
            draw_glyph(cursor_x, y, character_width, character_height, '?', color, bold, italic))
        {
            cursor_x += character_width;
            continue;
        }

        char upper = static_cast<char>((codepoint <= 0x7F) ? codepoint : '?');
        if ((upper >= 'a') && (upper <= 'z'))
        {
            upper = static_cast<char>(upper - ('a' - 'A'));
        }
        const std::uint8_t *glyph = glyph_for(upper);
        const int painted_width = std::max(1, character_width - std::max(1, character_width / 6));
        for (int column = 0; column < 5; ++column)
        {
            const int left = cursor_x + (column * painted_width) / 5;
            const int right = cursor_x + ((column + 1) * painted_width) / 5;
            for (int row = 0; row < 7; ++row)
            {
                if ((glyph[column] & (1U << row)) == 0U)
                {
                    continue;
                }
                const int top = y + (row * character_height) / 7;
                const int bottom = y + ((row + 1) * character_height) / 7;
                fill_rect(left, top, std::max(1, right - left), std::max(1, bottom - top), color);
                if (bold && (right < cursor_x + painted_width))
                {
                    fill_rect(right, top, 1, std::max(1, bottom - top), color);
                }
            }
        }
        cursor_x += character_width;
    }

    const int text_width = character_count * character_width;
    if (underlined)
    {
        fill_rect(x, y + character_height - 1, text_width, 1, color);
    }
    if (crossed_out)
    {
        fill_rect(x, y + character_height / 2, text_width, 1, color);
    }
}

float proportional_text_width(const char *text, int character_height)
{
    float width = 0.0F;
    if ((text == nullptr) || (character_height <= 0))
    {
        return width;
    }
    for (const auto *character = reinterpret_cast<const unsigned char *>(text); *character != '\0';)
    {
        width += proportional_advance(next_utf8_codepoint(character), character_height);
    }
    return width;
}

float proportional_advance(std::uint16_t codepoint, int character_height)
{
    float advance = vt_font::proportional_advance(codepoint);
    if (advance < 0.0F)
    {
        advance = vt_font::proportional_advance('?');
    }
    return std::max(0.0F, advance) * static_cast<float>(character_height);
}

void draw_text_proportional(int x,
                            int y,
                            int character_height,
                            const char *text,
                            std::uint16_t color,
                            bool bold,
                            bool underlined,
                            bool crossed_out,
                            bool italic)
{
    if (!is_ready() || !frame_in_progress || (text == nullptr) || (character_height <= 0))
    {
        return;
    }
    const int left = transform_x(x);
    const int top = transform_y(y);
    const int height = transform_y(y + character_height) - top;
    if ((height <= 0) || (top + height <= view_transform.clip_y) ||
        (top >= view_transform.clip_y + view_transform.clip_height))
    {
        return;
    }
    // Physical pixels per VT pixel horizontally; the pen runs in physical pixels
    // so the rounding of the glyph positions does not add up along the row
    constexpr int SCALE_PROBE = 1024;
    const float scale_x = static_cast<float>(transform_x(x + SCALE_PROBE) - left) / SCALE_PROBE;
    const int bold_extra = bold ? bold_extra_pixels(height) : 0;
    const int pad = vt_font::proportional_pad(height);
    const int clip_left = view_transform.clip_x;
    const int clip_right = view_transform.clip_x + view_transform.clip_width;

    float pen = 0.0F;
    for (const auto *character = reinterpret_cast<const unsigned char *>(text); *character != '\0';)
    {
        std::uint16_t codepoint = next_utf8_codepoint(character);
        if (vt_font::proportional_advance(codepoint) < 0.0F)
        {
            codepoint = '?';
        }
        const float advance = proportional_advance(codepoint, character_height) * scale_x;
        const int glyph_left = left + static_cast<int>(std::lround(pen));
        const int glyph_right = left + static_cast<int>(std::lround(pen + advance));
        pen += advance;
        if (glyph_left - pad >= clip_right)
        {
            break;
        }
        if ((glyph_right <= glyph_left) || (glyph_right + pad + bold_extra <= clip_left) || (codepoint == ' '))
        {
            continue;
        }
        const vt_font::Glyph *glyph = vt_font::get_proportional(codepoint, glyph_right - glyph_left, height, italic);
        if (glyph != nullptr)
        {
            blit_glyph(*glyph, glyph_left + glyph->left, top, color, bold_extra);
        }
    }

    const int text_width = static_cast<int>(std::lround(pen / std::max(scale_x, 0.001F)));
    if (underlined)
    {
        fill_rect(x, y + character_height - 1, text_width, 1, color);
    }
    if (crossed_out)
    {
        fill_rect(x, y + character_height / 2, text_width, 1, color);
    }
}

int text_length(const char *text)
{
    if (text == nullptr)
    {
        return 0;
    }
    int count = 0;
    for (const auto *character = reinterpret_cast<const unsigned char *>(text); *character != '\0';)
    {
        next_utf8_codepoint(character);
        ++count;
    }
    return count;
}
}
