#pragma once

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

// File names of stored object pools. No ESP-IDF dependencies, so that
// tools/test_pool_file_name.cpp runs on the host.
//
// A 7 character version label (ISO 11783-6 E.4) is in the name as hexadecimal
// digits: "<client>_<14 digits>.iop". A 32 character label (E.1.3) would need 64
// digits, more than a SPIFFS name holds (CONFIG_SPIFFS_OBJ_NAME_LEN, 32 with the
// leading '/' and the final NUL). Such a pool is named after a hash of its label,
// "<client>_x<14 digits>.iop", and the file starts with the label itself.
namespace pool_file_name
{
constexpr std::size_t LABEL_LENGTH = 7;
constexpr std::size_t EXTENDED_LABEL_LENGTH = 32;
constexpr std::size_t HASH_DIGITS = 14;

inline std::uint64_t label_hash(const std::vector<std::uint8_t> &label)
{
    std::uint64_t hash = 0xCBF29CE484222325ULL; // FNV-1a
    for (const auto byte : label)
    {
        hash = (hash ^ byte) * 0x100000001B3ULL;
    }
    return (hash ^ (hash >> 56U)) & 0x00FFFFFFFFFFFFFFULL;
}

inline std::string for_label(std::uint32_t client, const std::vector<std::uint8_t> &label)
{
    char text[32] = {};
    std::snprintf(text, sizeof(text), "%08lx_", static_cast<unsigned long>(client));
    std::string name = text;
    if (label.size() == EXTENDED_LABEL_LENGTH)
    {
        std::snprintf(text, sizeof(text), "x%014llx", static_cast<unsigned long long>(label_hash(label)));
        name += text;
    }
    else if (label.empty())
    {
        name += "default";
    }
    else
    {
        for (const auto byte : label)
        {
            std::snprintf(text, sizeof(text), "%02x", static_cast<unsigned>(byte));
            name += text;
        }
    }
    return name + ".iop";
}

// True for the name of an extended version of this client
inline bool is_extended(std::uint32_t client, const char *name)
{
    char prefix[16] = {};
    std::snprintf(prefix, sizeof(prefix), "%08lx_x", static_cast<unsigned long>(client));
    const std::size_t length = std::strlen(prefix);
    return (std::strncmp(name, prefix, length) == 0) &&
           (std::strlen(name) == length + HASH_DIGITS + 4U) &&
           (std::strcmp(name + length + HASH_DIGITS, ".iop") == 0);
}
}
