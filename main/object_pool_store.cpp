#include "object_pool_store.hpp"
#include "pool_file_name.hpp"

#include "esp_err.h"
#include "esp_log.h"
#include "esp_spiffs.h"

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <limits>
#include <unistd.h>

namespace
{
constexpr char TAG[] = "pool_store";
constexpr char BASE_PATH[] = "/spiffs";
constexpr char CACHE_SCHEMA_MARKER[] = "/spiffs/.pool_cache_v2";
constexpr std::uint64_t CLIENT_FILE_KEY_MASK = 0x00000000FFFFFFFFULL;

std::string path_for(std::uint64_t client_name, const std::vector<std::uint8_t> &version_label)
{
    return std::string(BASE_PATH) + "/" +
           pool_file_name::for_label(static_cast<std::uint32_t>(client_name & CLIENT_FILE_KEY_MASK), version_label);
}

bool has_iop_extension(const char *name)
{
    const std::size_t length = std::strlen(name);
    return (length > 4U) && (std::strcmp(name + length - 4U, ".iop") == 0);
}

bool decode_hex_byte(const char high, const char low, std::uint8_t &value)
{
    const auto to_nibble = [](const char character) -> int {
        if ((character >= '0') && (character <= '9'))
        {
            return character - '0';
        }
        if ((character >= 'a') && (character <= 'f'))
        {
            return character - 'a' + 10;
        }
        return -1;
    };

    const int high_nibble = to_nibble(high);
    const int low_nibble = to_nibble(low);
    if ((high_nibble < 0) || (low_nibble < 0))
    {
        return false;
    }

    value = static_cast<std::uint8_t>((high_nibble << 4) | low_nibble);
    return true;
}
}

namespace object_pool_store
{
bool init()
{
    esp_vfs_spiffs_conf_t config = {};
    config.base_path = BASE_PATH;
    config.partition_label = "storage";
    config.max_files = 16;
    config.format_if_mount_failed = true;

    const esp_err_t result = esp_vfs_spiffs_register(&config);
    if ((result != ESP_OK) && (result != ESP_ERR_INVALID_STATE))
    {
        ESP_LOGE(TAG, "SPIFFS mount failed: %s", esp_err_to_name(result));
        return false;
    }

    // Pools saved by older firmware can still pass the client's unchanged
    // version label while no longer containing its newer dynamic string
    // objects. Invalidate that cache once so the ECU transfers a complete,
    // current pool and AUX designator labels can be resolved correctly.
    FILE *schema_marker = std::fopen(CACHE_SCHEMA_MARKER, "rb");
    if (schema_marker == nullptr)
    {
        const bool cleared = erase_all();
        schema_marker = std::fopen(CACHE_SCHEMA_MARKER, "wb");
        if (schema_marker == nullptr)
        {
            ESP_LOGE(TAG, "Could not create object-pool cache schema marker");
            return false;
        }
        constexpr char SCHEMA[] = "2";
        const bool marker_written = std::fwrite(SCHEMA, 1, sizeof(SCHEMA) - 1U, schema_marker) == (sizeof(SCHEMA) - 1U);
        std::fclose(schema_marker);
        if (!cleared || !marker_written)
        {
            ESP_LOGE(TAG, "Could not migrate object-pool cache");
            return false;
        }
        ESP_LOGI(TAG, "Old object-pool cache cleared; clients will transfer current pools");
    }
    else
    {
        std::fclose(schema_marker);
    }
    return true;
}

// The label of the version a client stored last, in a small file next to its
// pools, one for each label length. The VT server takes the last entry of
// get_versions() and get_extended_versions() as "the version stored last" for a
// blank label (ISO 11783-6 E.4, E.8), and readdir() order says nothing about that.
std::string last_label_path(std::uint64_t client_name, std::size_t label_length)
{
    char path[48] = {};
    std::snprintf(path, sizeof(path), "%s/%08llx_%s", BASE_PATH,
                  static_cast<unsigned long long>(client_name & CLIENT_FILE_KEY_MASK),
                  (label_length == pool_file_name::EXTENDED_LABEL_LENGTH) ? "lastx" : "last");
    return path;
}

template<std::size_t LENGTH>
bool read_last_label(std::uint64_t client_name, std::array<std::uint8_t, LENGTH> &label)
{
    const int file = ::open(last_label_path(client_name, LENGTH).c_str(), O_RDONLY);
    if (file < 0)
    {
        return false;
    }
    const ssize_t result = ::read(file, label.data(), label.size());
    ::close(file);
    return result == static_cast<ssize_t>(label.size());
}

void write_last_label(std::uint64_t client_name, std::vector<std::uint8_t> label)
{
    label.resize((label.size() == pool_file_name::EXTENDED_LABEL_LENGTH) ? pool_file_name::EXTENDED_LABEL_LENGTH :
                                                                          pool_file_name::LABEL_LENGTH,
                 ' ');
    const int file = ::open(last_label_path(client_name, label.size()).c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0666);
    if (file < 0)
    {
        return;
    }
    if (::write(file, label.data(), label.size()) != static_cast<ssize_t>(label.size()))
    {
        ESP_LOGW(TAG, "Could not record the last stored version");
    }
    ::close(file);
}

// The version stored last goes to the end of the list
template<std::size_t LENGTH>
void move_last_stored_to_end(std::uint64_t client_name, std::vector<std::array<std::uint8_t, LENGTH>> &versions)
{
    std::array<std::uint8_t, LENGTH> last = {};
    if (read_last_label(client_name, last))
    {
        const auto found = std::find(versions.begin(), versions.end(), last);
        if (found != versions.end())
        {
            std::rotate(found, found + 1, versions.end());
        }
    }
}

bool write_all(int file, const std::uint8_t *data, std::size_t size)
{
    std::size_t written = 0;
    while (written < size)
    {
        const ssize_t result = ::write(file, data + written, size - written);
        if (result > 0)
        {
            written += static_cast<std::size_t>(result);
        }
        else if ((result == 0) || (errno != EINTR))
        {
            return false;
        }
    }
    return true;
}

// The label at the start of a file with an extended version
bool read_extended_label(const std::string &path, std::array<std::uint8_t, pool_file_name::EXTENDED_LABEL_LENGTH> &label)
{
    const int file = ::open(path.c_str(), O_RDONLY);
    if (file < 0)
    {
        return false;
    }
    const ssize_t result = ::read(file, label.data(), label.size());
    ::close(file);
    return result == static_cast<ssize_t>(label.size());
}

bool save(std::uint64_t client_name, const std::vector<std::uint8_t> &version_label, const std::vector<std::uint8_t> &data)
{
    const auto path = path_for(client_name, version_label);
    // This callback runs immediately after a potentially large object pool was
    // parsed, when internal RAM can be extremely tight. stdio's fopen() lazily
    // allocates a recursive FILE lock and can abort if that allocation fails.
    // The unbuffered POSIX path uses the already configured SPIFFS VFS without
    // allocating a new stdio stream or lock.
    const int file = ::open(path.c_str(), O_WRONLY | O_CREAT | O_APPEND, 0666);
    if (file < 0)
    {
        ESP_LOGE(TAG, "Could not open %s for writing: errno=%d", path.c_str(), errno);
        return false;
    }

    // The file name of an extended version is only a hash, so its label comes
    // first. The server calls save() once per transfer of the pool, and each
    // call after the first one appends.
    bool complete = true;
    if (version_label.size() == pool_file_name::EXTENDED_LABEL_LENGTH)
    {
        const off_t size = ::lseek(file, 0, SEEK_END);
        if (size == 0)
        {
            complete = write_all(file, version_label.data(), version_label.size());
        }
        else
        {
            std::array<std::uint8_t, pool_file_name::EXTENDED_LABEL_LENGTH> stored = {};
            complete = (size > 0) && read_extended_label(path, stored) &&
                       std::equal(stored.begin(), stored.end(), version_label.begin());
        }
    }
    complete = complete && write_all(file, data.data(), data.size());
    const int close_result = ::close(file);
    if (!complete || (close_result != 0))
    {
        ESP_LOGE(TAG, "Could not store %u object-pool bytes in %s",
                 static_cast<unsigned>(data.size()),
                 path.c_str());
        return false;
    }
    ESP_LOGI(TAG, "Stored %u object-pool bytes in %s",
             static_cast<unsigned>(data.size()),
             path.c_str());
    write_last_label(client_name, version_label);
    return true;
}

std::vector<std::uint8_t> load(std::uint64_t client_name, const std::vector<std::uint8_t> &version_label)
{
    const auto path = path_for(client_name, version_label);
    FILE *file = std::fopen(path.c_str(), "rb");
    if (file == nullptr)
    {
        return {};
    }

    std::fseek(file, 0, SEEK_END);
    const long length = std::ftell(file);
    if (length < 0)
    {
        std::fclose(file);
        return {};
    }
    std::rewind(file);

    std::vector<std::uint8_t> data(static_cast<std::size_t>(length));
    const auto read = data.empty() ? 0U : std::fread(data.data(), 1, data.size(), file);
    std::fclose(file);
    if (read != data.size())
    {
        return {};
    }
    if (version_label.size() == pool_file_name::EXTENDED_LABEL_LENGTH)
    {
        if ((data.size() < version_label.size()) ||
            !std::equal(version_label.begin(), version_label.end(), data.begin()))
        {
            return {};
        }
        data.erase(data.begin(), data.begin() + static_cast<std::ptrdiff_t>(version_label.size()));
    }
    return data;
}

std::vector<std::array<std::uint8_t, 7>> list_versions(std::uint64_t client_name)
{
    std::vector<std::array<std::uint8_t, 7>> versions;
    char prefix[32] = {};
    std::snprintf(prefix, sizeof(prefix), "%08llx_",
                  static_cast<unsigned long long>(client_name & CLIENT_FILE_KEY_MASK));

    DIR *directory = opendir(BASE_PATH);
    if (directory == nullptr)
    {
        return versions;
    }

    while (const dirent *entry = readdir(directory))
    {
        const char *filename = entry->d_name;
        constexpr std::size_t VERSION_HEX_LENGTH = 14;
        const std::size_t prefix_length = std::strlen(prefix);
        const std::size_t filename_length = std::strlen(filename);
        if ((std::strncmp(filename, prefix, prefix_length) != 0) ||
            (filename_length != (prefix_length + VERSION_HEX_LENGTH + 4U)) ||
            !has_iop_extension(filename))
        {
            continue;
        }

        std::array<std::uint8_t, 7> version = {};
        bool valid = true;
        for (std::size_t index = 0; index < version.size(); ++index)
        {
            valid = decode_hex_byte(filename[prefix_length + (index * 2U)],
                                    filename[prefix_length + (index * 2U) + 1U],
                                    version[index]);
            if (!valid)
            {
                break;
            }
        }
        if (valid)
        {
            versions.push_back(version);
        }
    }
    closedir(directory);

    move_last_stored_to_end(client_name, versions);
    return versions;
}

std::vector<std::array<std::uint8_t, 32>> list_extended_versions(std::uint64_t client_name)
{
    std::vector<std::array<std::uint8_t, 32>> versions;
    DIR *directory = opendir(BASE_PATH);
    if (directory == nullptr)
    {
        return versions;
    }
    while (const dirent *entry = readdir(directory))
    {
        std::array<std::uint8_t, 32> label = {};
        if (pool_file_name::is_extended(static_cast<std::uint32_t>(client_name & CLIENT_FILE_KEY_MASK), entry->d_name) &&
            read_extended_label(std::string(BASE_PATH) + "/" + entry->d_name, label))
        {
            versions.push_back(label);
        }
    }
    closedir(directory);
    move_last_stored_to_end(client_name, versions);
    return versions;
}

bool erase(std::uint64_t client_name, const std::vector<std::uint8_t> &version_label)
{
    return std::remove(path_for(client_name, version_label).c_str()) == 0;
}

static bool erase_matching(std::uint64_t client_name, bool standard_versions, bool extended_versions)
{
    char prefix[32] = {};
    std::snprintf(prefix, sizeof(prefix), "%08llx_",
                  static_cast<unsigned long long>(client_name & CLIENT_FILE_KEY_MASK));

    DIR *directory = opendir(BASE_PATH);
    if (directory == nullptr)
    {
        return false;
    }

    bool success = true;
    while (const dirent *entry = readdir(directory))
    {
        if ((std::strncmp(entry->d_name, prefix, std::strlen(prefix)) != 0) || !has_iop_extension(entry->d_name))
        {
            continue;
        }
        const bool extended = pool_file_name::is_extended(static_cast<std::uint32_t>(client_name & CLIENT_FILE_KEY_MASK), entry->d_name);
        if (extended ? !extended_versions : !standard_versions)
        {
            continue;
        }

        const std::string path = std::string(BASE_PATH) + "/" + entry->d_name;
        if (std::remove(path.c_str()) != 0)
        {
            success = false;
        }
    }
    closedir(directory);
    return success;
}

bool erase_all(std::uint64_t client_name)
{
    return erase_matching(client_name, true, true);
}

bool erase_all(std::uint64_t client_name, std::size_t label_length)
{
    const bool extended = (label_length == pool_file_name::EXTENDED_LABEL_LENGTH);
    return erase_matching(client_name, !extended, extended);
}

bool erase_all()
{
    DIR *directory = opendir(BASE_PATH);
    if (directory == nullptr)
    {
        return false;
    }

    bool success = true;
    while (const dirent *entry = readdir(directory))
    {
        if (!has_iop_extension(entry->d_name))
        {
            continue;
        }

        const std::string path = std::string(BASE_PATH) + "/" + entry->d_name;
        if (std::remove(path.c_str()) != 0)
        {
            success = false;
        }
    }
    closedir(directory);
    return success;
}

std::size_t available_bytes()
{
    std::size_t total = 0;
    std::size_t used = 0;
    if (esp_spiffs_info("storage", &total, &used) != ESP_OK)
    {
        return 0;
    }
    return total >= used ? total - used : 0;
}

Statistics get_statistics()
{
    Statistics result = {};
    esp_spiffs_info("storage", &result.total_bytes, &result.used_bytes);

    DIR *directory = opendir(BASE_PATH);
    if (directory == nullptr)
    {
        return result;
    }
    while (const dirent *entry = readdir(directory))
    {
        if (has_iop_extension(entry->d_name))
        {
            ++result.object_pool_count;
        }
    }
    closedir(directory);
    return result;
}
}
