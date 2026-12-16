// Host test for main/frame_rle.hpp: run-length coded screenshot frames decode
// to the original rows in any order.
//   c++ -std=c++17 -Imain tools/test_frame_rle.cpp -o /tmp/rle && /tmp/rle
#include "frame_rle.hpp"

#include <cstdio>
#include <cstdlib>
#include <random>
#include <vector>

namespace
{
int failures = 0;

void check(bool condition, const char *what)
{
    if (!condition)
    {
        std::printf("FAIL: %s\n", what);
        ++failures;
    }
}

void round_trip(const std::vector<std::uint16_t> &frame, int width, int height, const char *what)
{
    const std::size_t runs = frame_rle::count_runs(frame.data(), width, height);
    std::vector<std::uint32_t> encoded(frame_rle::encoded_bytes(runs, height) / sizeof(std::uint32_t), 0xDEADBEEFU);
    frame_rle::encode(frame.data(), width, height, encoded.data());
    check(encoded[height] == runs, what);
    std::vector<std::uint16_t> row(width);
    bool same = true;
    for (int y = height - 1; y >= 0; --y) // bottom-up, like the BMP
    {
        frame_rle::decode_row(encoded.data(), width, height, y, row.data());
        for (int x = 0; x < width; ++x)
        {
            same = same && (row[x] == frame[static_cast<std::size_t>(y) * width + x]);
        }
    }
    check(same, what);
}
} // namespace

int main()
{
    constexpr int width = 1280;
    constexpr int height = 800;
    std::vector<std::uint16_t> frame(static_cast<std::size_t>(width) * height, 0x07E0U);

    // A flat screen: one run per row, a few KB instead of 2 MB
    round_trip(frame, width, height, "flat frame");
    const std::size_t flat_bytes = frame_rle::encoded_bytes(frame_rle::count_runs(frame.data(), width, height), height);
    check(flat_bytes < 8 * 1024, "flat frame codes to under 8 KB");

    // A VT-like screen: rectangles, text-like noise in a band
    std::mt19937 random(42);
    for (int y = 100; y < 300; ++y)
    {
        for (int x = 200; x < 900; ++x)
        {
            frame[static_cast<std::size_t>(y) * width + x] = 0xF800U;
        }
    }
    for (int y = 400; y < 440; ++y)
    {
        for (int x = 0; x < width; ++x)
        {
            frame[static_cast<std::size_t>(y) * width + x] = (random() % 3 == 0) ? 0x0000U : 0xFFFFU;
        }
    }
    round_trip(frame, width, height, "mixed frame");

    // Every pixel differs: still exact; the caller keeps the raw frame then
    for (auto &pixel : frame)
    {
        pixel = static_cast<std::uint16_t>(random());
    }
    round_trip(frame, width, height, "noise frame");
    const std::size_t noise_bytes = frame_rle::encoded_bytes(frame_rle::count_runs(frame.data(), width, height), height);
    check(noise_bytes > frame.size() * sizeof(std::uint16_t), "noise frame codes larger than raw");

    // Tiny frames and a run across a whole long row
    round_trip(std::vector<std::uint16_t>{ 1, 1, 2, 3, 3, 3 }, 3, 2, "small frame");
    round_trip(std::vector<std::uint16_t>(70000, 5U), 70000, 1, "row longer than one run");

    if (failures == 0)
    {
        std::printf("frame_rle: all checks passed\n");
    }
    return failures == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
}
