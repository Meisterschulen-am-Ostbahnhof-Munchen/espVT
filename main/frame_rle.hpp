#pragma once

// Run-length coding of an RGB565 frame for the screenshot upload queue. VT
// screens are mostly flat colour, so a 2 MB frame shrinks to tens of KB and
// many screenshots can wait for their upload at once (the AEF IVA asks for
// bursts of up to 12 within about a second). Runs never cross a row, and the
// index of each row's first run is kept, so rows decode in any order (the BMP
// is written bottom-up). Pure logic, also compiled by tools/test_frame_rle.cpp.

#include <cstddef>
#include <cstdint>

namespace frame_rle
{
// One run: pixel value in the low 16 bits, length - 1 (0..65535) in the high
// 16 bits.
constexpr std::uint32_t make_run(std::uint16_t pixel, std::uint32_t length)
{
    return (static_cast<std::uint32_t>(length - 1U) << 16U) | pixel;
}

// Number of runs needed for the frame
inline std::size_t count_runs(const std::uint16_t *frame, int width, int height)
{
    std::size_t runs = 0;
    for (int y = 0; y < height; ++y)
    {
        const std::uint16_t *row = frame + (static_cast<std::size_t>(y) * width);
        int x = 0;
        while (x < width)
        {
            const std::uint16_t pixel = row[x];
            int end = x + 1;
            while ((end < width) && (row[end] == pixel) && ((end - x) < 65536))
            {
                ++end;
            }
            ++runs;
            x = end;
        }
    }
    return runs;
}

// Bytes for the encoded frame: height + 1 row start indices, then the runs
inline std::size_t encoded_bytes(std::size_t runs, int height)
{
    return (static_cast<std::size_t>(height) + 1U + runs) * sizeof(std::uint32_t);
}

// Encodes into target, which holds encoded_bytes(count_runs(...), height)
inline void encode(const std::uint16_t *frame, int width, int height, std::uint32_t *target)
{
    std::uint32_t *row_start = target;
    std::uint32_t *runs = target + height + 1;
    std::uint32_t run_index = 0;
    for (int y = 0; y < height; ++y)
    {
        row_start[y] = run_index;
        const std::uint16_t *row = frame + (static_cast<std::size_t>(y) * width);
        int x = 0;
        while (x < width)
        {
            const std::uint16_t pixel = row[x];
            int end = x + 1;
            while ((end < width) && (row[end] == pixel) && ((end - x) < 65536))
            {
                ++end;
            }
            runs[run_index++] = make_run(pixel, static_cast<std::uint32_t>(end - x));
            x = end;
        }
    }
    row_start[height] = run_index;
}

// Decodes row y of an encoded frame into row (width pixels)
inline void decode_row(const std::uint32_t *encoded, int width, int height, int y, std::uint16_t *row)
{
    const std::uint32_t *runs = encoded + height + 1;
    int x = 0;
    for (std::uint32_t index = encoded[y]; (index < encoded[y + 1]) && (x < width); ++index)
    {
        const std::uint32_t run = runs[index];
        const auto pixel = static_cast<std::uint16_t>(run & 0xFFFFU);
        const int length = static_cast<int>(run >> 16U) + 1;
        for (int i = 0; (i < length) && (x < width); ++i)
        {
            row[x++] = pixel;
        }
    }
    while (x < width)
    {
        row[x++] = 0;
    }
}
} // namespace frame_rle
