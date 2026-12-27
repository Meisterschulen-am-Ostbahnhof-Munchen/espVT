// Host test: c++ -std=c++17 -Imain tools/test_pool_file_name.cpp -o /tmp/t && /tmp/t
#undef NDEBUG
#include "pool_file_name.hpp"

#include <cassert>
#include <set>

int main()
{
    using namespace pool_file_name;
    constexpr std::uint32_t CLIENT = 0x0012ABCD;

    // Pools stored by earlier firmware keep their names
    const std::vector<std::uint8_t> label = { 'V', '1', '.', '0', ' ', ' ', ' ' };
    assert(for_label(CLIENT, label) == "0012abcd_56312e30202020.iop");
    assert(for_label(CLIENT, {}) == "0012abcd_default.iop");
    assert(!is_extended(CLIENT, for_label(CLIENT, label).c_str()));

    // Labels that differ in one character only, also in the last one
    std::set<std::string> names;
    for (std::size_t position = 0; position < EXTENDED_LABEL_LENGTH; ++position)
    {
        for (char character = '0'; character <= '9'; ++character)
        {
            std::vector<std::uint8_t> extended(EXTENDED_LABEL_LENGTH, ' ');
            extended[position] = static_cast<std::uint8_t>(character);
            const auto name = for_label(CLIENT, extended);
            assert(name.size() + 2U <= 32U); // '/' and NUL in CONFIG_SPIFFS_OBJ_NAME_LEN
            assert(is_extended(CLIENT, name.c_str()));
            assert(!is_extended(CLIENT + 1U, name.c_str()));
            names.insert(name);
        }
    }
    assert(names.size() == EXTENDED_LABEL_LENGTH * 10U);

    // The same text as a 7 and as a 32 character label are separate versions
    auto padded = label;
    padded.resize(EXTENDED_LABEL_LENGTH, ' ');
    assert(for_label(CLIENT, label) != for_label(CLIENT, padded));
    std::puts("PASS: pool file names for 7 and 32 character labels");
}
