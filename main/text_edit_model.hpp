#pragma once

// Pure model of the on-screen text editor (Input String / Input Number): a text
// with a cursor between characters, editing at the cursor, horizontal scrolling
// so the cursor stays visible, the touch zones that map a tap in the edit field
// to a character boundary, and the WideString (UTF-16 LE with BOM FF FE)
// conversion. No ESP-IDF or AgIsoStack++ dependencies, so the host test
// tools/test_text_edit.py compiles this header directly.
//
// The cursor and the scroll position count characters, not bytes. An 8-bit
// code-page text has one byte per character; a UTF-8 text (decoded WideString)
// has one to four, and the cursor never stops inside a multi-byte sequence.

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace text_edit
{
enum class Encoding : std::uint8_t
{
    SingleByte, ///< ISO 8859 code page: one byte per character
    Utf8,
};

struct Buffer
{
    std::string text;
    std::size_t cursor = 0; ///< Characters before the cursor
    std::size_t scroll = 0; ///< First character shown in the edit field
    Encoding encoding = Encoding::SingleByte;
};

inline bool is_continuation(char byte)
{
    return (static_cast<std::uint8_t>(byte) & 0xC0U) == 0x80U;
}

inline std::size_t length(const std::string &text, Encoding encoding)
{
    if (encoding == Encoding::SingleByte)
    {
        return text.size();
    }
    // A stray continuation byte belongs to the character before it.
    std::size_t count = 0;
    for (std::size_t index = 0; index < text.size(); ++index)
    {
        if ((index == 0) || !is_continuation(text[index]))
        {
            ++count;
        }
    }
    return count;
}

inline std::size_t length(const Buffer &buffer)
{
    return length(buffer.text, buffer.encoding);
}

// Byte offset of the boundary before character `character` (text.size() past the end).
inline std::size_t byte_offset(const std::string &text, Encoding encoding, std::size_t character)
{
    if (encoding == Encoding::SingleByte)
    {
        return std::min(character, text.size());
    }
    std::size_t count = 0;
    for (std::size_t index = 0; index < text.size(); ++index)
    {
        if ((index == 0) || !is_continuation(text[index]))
        {
            if (count == character)
            {
                return index;
            }
            ++count;
        }
    }
    return text.size();
}

// Characters [first, first + count) of the text.
inline std::string slice(const std::string &text, Encoding encoding, std::size_t first, std::size_t count)
{
    const std::size_t begin = byte_offset(text, encoding, first);
    const std::size_t end = byte_offset(text, encoding, first + count);
    return text.substr(begin, end - begin);
}

// Scroll position that keeps the cursor inside a field of `columns` characters.
// The boundary after the last visible character is still visible, so the cursor
// may sit at scroll + columns. The field never scrolls past the text end.
inline std::size_t scroll_for_cursor(std::size_t cursor, std::size_t scroll, std::size_t columns, std::size_t text_length)
{
    columns = std::max<std::size_t>(1, columns);
    if (cursor < scroll)
    {
        scroll = cursor;
    }
    else if (cursor > scroll + columns)
    {
        scroll = cursor - columns;
    }
    const std::size_t last_scroll = (text_length > columns) ? (text_length - columns) : 0;
    return std::min(scroll, last_scroll);
}

inline void keep_cursor_visible(Buffer &buffer, std::size_t columns)
{
    buffer.scroll = scroll_for_cursor(buffer.cursor, buffer.scroll, columns, length(buffer));
}

inline void set_cursor(Buffer &buffer, std::size_t cursor)
{
    buffer.cursor = std::min(cursor, length(buffer));
}

inline void move_left(Buffer &buffer)
{
    if (buffer.cursor > 0)
    {
        --buffer.cursor;
    }
}

inline void move_right(Buffer &buffer)
{
    set_cursor(buffer, buffer.cursor + 1);
}

inline void move_home(Buffer &buffer)
{
    buffer.cursor = 0;
}

inline void move_end(Buffer &buffer)
{
    buffer.cursor = length(buffer);
}

// Inserts one character (its bytes in the buffer's encoding) at the cursor.
inline bool insert(Buffer &buffer, const std::string &character, std::size_t maximum_length)
{
    if (character.empty() || (length(buffer) >= maximum_length))
    {
        return false;
    }
    set_cursor(buffer, buffer.cursor);
    buffer.text.insert(byte_offset(buffer.text, buffer.encoding, buffer.cursor), character);
    ++buffer.cursor;
    return true;
}

// Deletes the character before the cursor.
inline bool backspace(Buffer &buffer)
{
    set_cursor(buffer, buffer.cursor);
    if (buffer.cursor == 0)
    {
        return false;
    }
    const std::size_t begin = byte_offset(buffer.text, buffer.encoding, buffer.cursor - 1);
    const std::size_t end = byte_offset(buffer.text, buffer.encoding, buffer.cursor);
    buffer.text.erase(begin, end - begin);
    --buffer.cursor;
    return true;
}

inline void clear(Buffer &buffer)
{
    buffer.text.clear();
    buffer.cursor = 0;
    buffer.scroll = 0;
}

// Input Number: digits anywhere, one leading '-', one decimal symbol ('.' or ','),
// nothing in front of the '-'.
inline bool insert_number_character(Buffer &buffer, char character, std::size_t maximum_length)
{
    const bool digit = (character >= '0') && (character <= '9');
    const bool decimal = (character == '.') || (character == ',');
    if (!digit && !decimal && (character != '-'))
    {
        return false;
    }
    set_cursor(buffer, buffer.cursor);
    const bool has_minus = !buffer.text.empty() && (buffer.text.front() == '-');
    if ((buffer.cursor == 0) && has_minus)
    {
        return false;
    }
    if ((character == '-') && ((buffer.cursor != 0) || has_minus))
    {
        return false;
    }
    if (decimal && (buffer.text.find_first_of(".,") != std::string::npos))
    {
        return false;
    }
    return insert(buffer, std::string(1, character), maximum_length);
}

// Touch zones of the edit field: the zone of boundary k is centred on it and
// reaches halfway to its neighbours, so a tap moves the cursor to the nearest
// character boundary. The first and last zones reach the field edges.
struct TapZone
{
    int x = 0;
    int width = 0;
    std::size_t index = 0; ///< Cursor position (characters)
};

inline std::vector<TapZone> tap_zones(int field_x,
                                      int field_width,
                                      int text_x,
                                      int cell_width,
                                      std::size_t scroll,
                                      std::size_t columns,
                                      std::size_t text_length)
{
    std::vector<TapZone> zones;
    const std::size_t first = std::min(scroll, text_length);
    const std::size_t last = std::min(text_length, first + columns);
    const int field_end = field_x + field_width;
    int zone_start = field_x;
    for (std::size_t index = first; index <= last; ++index)
    {
        const int boundary_x = text_x + static_cast<int>(index - first) * cell_width;
        const int zone_end = (index == last) ? field_end : std::min(field_end, boundary_x + cell_width / 2);
        if (zone_end > zone_start)
        {
            zones.push_back({ zone_start, zone_end - zone_start, index });
            zone_start = zone_end;
        }
    }
    return zones;
}

// --- WideString (ISO 11783-6 WideString: UTF-16 LE, BOM FF FE) ---

inline bool is_utf16_le(const std::string &value)
{
    return (value.size() >= 2) &&
           (static_cast<std::uint8_t>(value[0]) == 0xFFU) &&
           (static_cast<std::uint8_t>(value[1]) == 0xFEU);
}

inline void append_utf8(std::string &out, std::uint32_t codepoint)
{
    if (codepoint < 0x80U)
    {
        out.push_back(static_cast<char>(codepoint));
    }
    else if (codepoint < 0x800U)
    {
        out.push_back(static_cast<char>(0xC0U | (codepoint >> 6)));
        out.push_back(static_cast<char>(0x80U | (codepoint & 0x3FU)));
    }
    else if (codepoint < 0x10000U)
    {
        out.push_back(static_cast<char>(0xE0U | (codepoint >> 12)));
        out.push_back(static_cast<char>(0x80U | ((codepoint >> 6) & 0x3FU)));
        out.push_back(static_cast<char>(0x80U | (codepoint & 0x3FU)));
    }
    else
    {
        out.push_back(static_cast<char>(0xF0U | (codepoint >> 18)));
        out.push_back(static_cast<char>(0x80U | ((codepoint >> 12) & 0x3FU)));
        out.push_back(static_cast<char>(0x80U | ((codepoint >> 6) & 0x3FU)));
        out.push_back(static_cast<char>(0x80U | (codepoint & 0x3FU)));
    }
}

// WideString value (with BOM) to UTF-8, up to a NUL, trailing spaces removed.
// An unpaired surrogate becomes U+FFFD.
inline std::string utf16_le_to_utf8(const std::string &value)
{
    std::string decoded;
    const std::size_t start = is_utf16_le(value) ? 2 : 0;
    for (std::size_t index = start; (index + 1) < value.size(); index += 2)
    {
        std::uint32_t codepoint = static_cast<std::uint8_t>(value[index]) |
                                  (static_cast<std::uint32_t>(static_cast<std::uint8_t>(value[index + 1])) << 8);
        if (codepoint == 0U)
        {
            break;
        }
        if ((codepoint >= 0xD800U) && (codepoint < 0xDC00U) && ((index + 3) < value.size()))
        {
            const std::uint32_t low = static_cast<std::uint8_t>(value[index + 2]) |
                                      (static_cast<std::uint32_t>(static_cast<std::uint8_t>(value[index + 3])) << 8);
            if ((low >= 0xDC00U) && (low < 0xE000U))
            {
                codepoint = 0x10000U + ((codepoint - 0xD800U) << 10) + (low - 0xDC00U);
                index += 2;
            }
        }
        if ((codepoint >= 0xD800U) && (codepoint < 0xE000U))
        {
            codepoint = 0xFFFDU;
        }
        append_utf8(decoded, codepoint);
    }
    while (!decoded.empty() && (decoded.back() == ' '))
    {
        decoded.pop_back();
    }
    return decoded;
}

// UTF-8 to a WideString value of exactly target_size bytes (BOM, the text,
// padded with spaces). Characters that do not fit are dropped whole, never
// half a surrogate pair. Malformed UTF-8 bytes become U+FFFD.
inline std::string utf8_to_utf16_le(const std::string &value, std::size_t target_size)
{
    target_size &= ~std::size_t{ 1 };
    std::string encoded{ static_cast<char>(0xFF), static_cast<char>(0xFE) };
    auto put = [&encoded](std::uint32_t unit) {
        encoded.push_back(static_cast<char>(unit & 0xFFU));
        encoded.push_back(static_cast<char>((unit >> 8) & 0xFFU));
    };
    for (std::size_t index = 0; index < value.size();)
    {
        const auto lead = static_cast<std::uint8_t>(value[index]);
        std::size_t extra = (lead >= 0xF0U) ? 3 : (lead >= 0xE0U) ? 2 : (lead >= 0xC0U) ? 1 : 0;
        std::uint32_t codepoint = (extra == 3) ? (lead & 0x07U) : (extra == 2) ? (lead & 0x0FU) : (extra == 1) ? (lead & 0x1FU) : lead;
        bool valid = (lead < 0x80U) || (extra > 0 && lead < 0xF8U);
        std::size_t used = 1;
        for (std::size_t byte = 1; valid && (byte <= extra); ++byte)
        {
            if (((index + byte) >= value.size()) || !is_continuation(value[index + byte]))
            {
                valid = false;
                break;
            }
            codepoint = (codepoint << 6) | (static_cast<std::uint8_t>(value[index + byte]) & 0x3FU);
            used = byte + 1;
        }
        if (!valid || (codepoint > 0x10FFFFU) || ((codepoint >= 0xD800U) && (codepoint < 0xE000U)))
        {
            codepoint = 0xFFFDU;
        }
        index += valid ? used : std::max<std::size_t>(1, used);
        const std::size_t needed = (codepoint >= 0x10000U) ? 4 : 2;
        if ((encoded.size() + needed) > target_size)
        {
            break;
        }
        if (codepoint >= 0x10000U)
        {
            put(0xD800U + ((codepoint - 0x10000U) >> 10));
            put(0xDC00U + ((codepoint - 0x10000U) & 0x3FFU));
        }
        else
        {
            put(codepoint);
        }
    }
    while ((encoded.size() + 2) <= target_size)
    {
        put(' ');
    }
    return encoded;
}
}
