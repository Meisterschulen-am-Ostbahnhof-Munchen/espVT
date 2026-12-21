#include "vt_font.hpp"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <mutex>
#include <unordered_map>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "stb_truetype.h"

extern "C"
{
extern const std::uint8_t roboto_mono_start[] asm("_binary_RobotoMono_Regular_ttf_start");
extern const std::uint8_t roboto_start[] asm("_binary_Roboto_Regular_ttf_start");
extern const std::uint8_t roboto_mono_italic_start[] asm("_binary_RobotoMono_Italic_ttf_start");
}

namespace
{
constexpr char TAG[] = "vt_font";
// The cell spans this much of the em square above and below the baseline, enough
// for accented capitals (A with diaeresis, Cyrillic short I) and descenders.
constexpr float CELL_ASCENT_EM = 0.92F;
constexpr float CELL_DESCENT_EM = 0.23F;
// Rendered glyphs are kept until the cache exceeds this size, then it starts over.
constexpr std::size_t CACHE_BUDGET_BYTES = 2 * 1024 * 1024;
constexpr int MAXIMUM_CELL_SIZE = 1024;
// Fixed fonts draw italic with Roboto Mono Italic. Proportional italic is the
// regular Roboto glyph sheared to the right by this much per pixel above the
// baseline (about 11 degrees). Italic cells get this much of their height as a
// margin on both sides, for the slant of either.
constexpr float ITALIC_SHEAR = 0.2F;

struct CachedGlyph
{
    vt_font::Glyph glyph;
    std::uint8_t alpha[1];
};

std::mutex cache_mutex;
std::unordered_map<std::uint64_t, CachedGlyph *> cache;
std::size_t cache_bytes = 0;
// Roboto Mono (and its italic) for the fixed ISO 11783-6 font sizes, Roboto for
// proportional fonts (Font Attributes style bit 7)
struct Face
{
    const std::uint8_t *data;
    const char *name;
    stbtt_fontinfo info;
    bool ready;
    bool failed;
};
enum FaceIndex
{
    FACE_MONO = 0,
    FACE_PROPORTIONAL = 1,
    FACE_MONO_ITALIC = 2,
};
Face faces[3] = {
    { roboto_mono_start, "Roboto Mono", {}, false, false },
    { roboto_start, "Roboto", {}, false, false },
    { roboto_mono_italic_start, "Roboto Mono Italic", {}, false, false },
};

Face *init_face(int index)
{
    Face &face = faces[index];
    if (!face.ready && !face.failed)
    {
        const int offset = stbtt_GetFontOffsetForIndex(face.data, 0);
        face.ready = (offset >= 0) && (stbtt_InitFont(&face.info, face.data, offset) != 0);
        face.failed = !face.ready;
        if (!face.ready)
        {
            ESP_LOGE(TAG, "Embedded %s could not be parsed", face.name);
        }
    }
    return face.ready ? &face : nullptr;
}

void clear_cache()
{
    for (auto &entry : cache)
    {
        heap_caps_free(entry.second);
    }
    cache.clear();
    cache_bytes = 0;
}

// The cell height covers CELL_ASCENT_EM + CELL_DESCENT_EM of the em square, so
// nothing is clipped; the advance is stretched to the cell width, so square
// ISO 11783 font sizes get wide characters instead of narrow centered ones.
int italic_pad(int height)
{
    return static_cast<int>(std::ceil(ITALIC_SHEAR * CELL_ASCENT_EM / (CELL_ASCENT_EM + CELL_DESCENT_EM) * height));
}

// A glyph may get a margin of pad pixels on both sides of its advance, so
// overhangs (j, f, the slant of italic) are not cut; its pen starts at the
// left margin. A margin grows past pad where the outline reaches further out,
// such as the caron of U+010F in the fixed face, which ends about a fifth of a
// cell to the right of the advance.
CachedGlyph *render(const stbtt_fontinfo &font, int glyph_index, int advance_width, int height, int pad, bool shear)
{
    int advance = 0;
    int left_bearing = 0;
    stbtt_GetGlyphHMetrics(&font, glyph_index, &advance, &left_bearing);
    const float em = height / (CELL_ASCENT_EM + CELL_DESCENT_EM);
    const float scale_y = stbtt_ScaleForMappingEmToPixels(&font, em);
    const float scale_x = (advance > 0) ? static_cast<float>(advance_width) / advance : scale_y;
    const float baseline = CELL_ASCENT_EM * em;
    const float baseline_floor = std::floor(baseline);

    int x0 = 0;
    int y0 = 0;
    int x1 = 0;
    int y1 = 0;
    stbtt_GetGlyphBitmapBoxSubpixel(&font, glyph_index, scale_x, scale_y, 0.0F, baseline - baseline_floor,
                                    &x0, &y0, &x1, &y1);
    const int shear_margin = shear ? italic_pad(height) : 0;
    const int left_margin = std::max(pad, -x0 + shear_margin);
    const int right_margin = std::max(pad, x1 - advance_width + shear_margin);
    const int width = advance_width + left_margin + right_margin;
    if (width > MAXIMUM_CELL_SIZE)
    {
        return nullptr;
    }

    const std::size_t pixels = static_cast<std::size_t>(width) * height;
    auto *entry = static_cast<CachedGlyph *>(
        heap_caps_calloc_prefer(1, sizeof(CachedGlyph) + pixels, 2, MALLOC_CAP_SPIRAM, MALLOC_CAP_DEFAULT));
    if (entry == nullptr)
    {
        return nullptr;
    }
    entry->glyph.width = static_cast<std::uint16_t>(width);
    entry->glyph.height = static_cast<std::uint16_t>(height);
    entry->glyph.alpha = entry->alpha;
    entry->glyph.left = static_cast<std::int16_t>(-left_margin);

    x0 += left_margin;
    x1 += left_margin;
    const int box_width = x1 - x0;
    const int box_height = y1 - y0;
    if ((box_width <= 0) || (box_height <= 0))
    {
        return entry; // blank glyph such as the space
    }

    auto *box = static_cast<std::uint8_t *>(
        heap_caps_malloc_prefer(static_cast<std::size_t>(box_width) * box_height, 2, MALLOC_CAP_SPIRAM, MALLOC_CAP_DEFAULT));
    if (box == nullptr)
    {
        heap_caps_free(entry);
        return nullptr;
    }
    stbtt_MakeGlyphBitmapSubpixel(&font, box, box_width, box_height, box_width, scale_x, scale_y,
                                  0.0F, baseline - baseline_floor, glyph_index);

    const int top = static_cast<int>(baseline_floor) + y0;
    for (int row = std::max(0, -top); row < box_height; ++row)
    {
        const int cell_y = top + row;
        if (cell_y >= height)
        {
            break;
        }
        // Sheared italic: rows above the baseline move right, rows below it left
        const int shift = shear ? static_cast<int>(std::lround((baseline - (cell_y + 0.5F)) * ITALIC_SHEAR)) : 0;
        const int left = x0 + shift;
        const int first = std::max(0, -left);
        const int last = std::min(box_width, width - left);
        if (first < last)
        {
            std::memcpy(entry->alpha + static_cast<std::size_t>(cell_y) * width + left + first,
                        box + static_cast<std::size_t>(row) * box_width + first,
                        static_cast<std::size_t>(last - first));
        }
    }
    heap_caps_free(box);
    return entry;
}

// A code point the fonts have no glyph for, drawn as its canonical
// equivalent: U+037E GREEK QUESTION MARK decomposes to U+003B SEMICOLON.
std::uint16_t drawable_codepoint(std::uint16_t codepoint)
{
    return (codepoint == 0x037EU) ? 0x003BU : codepoint;
}

const vt_font::Glyph *get_glyph(bool proportional, bool italic, std::uint16_t codepoint, int advance_width, int height, int pad)
{
    codepoint = drawable_codepoint(codepoint);
    const int width = advance_width + 2 * pad;
    if ((advance_width <= 0) || (height <= 0) || (width > MAXIMUM_CELL_SIZE) || (height > MAXIMUM_CELL_SIZE))
    {
        return nullptr;
    }

    std::lock_guard<std::mutex> lock(cache_mutex);
    // Fixed italic uses the italic face; a code point it lacks falls back to
    // the sheared regular glyph
    bool shear = italic && proportional;
    Face *face = init_face(proportional ? FACE_PROPORTIONAL : (italic ? FACE_MONO_ITALIC : FACE_MONO));
    int glyph_index = (face != nullptr) ? stbtt_FindGlyphIndex(&face->info, codepoint) : 0;
    if (italic && !proportional && (glyph_index == 0) && (codepoint != ' '))
    {
        face = init_face(FACE_MONO);
        glyph_index = (face != nullptr) ? stbtt_FindGlyphIndex(&face->info, codepoint) : 0;
        shear = true;
    }
    if ((face == nullptr) || ((glyph_index == 0) && (codepoint != ' ')))
    {
        return nullptr;
    }

    // pad is derived from the height, so the face and italic bits are enough to
    // tell the cells apart
    const std::uint64_t key = (static_cast<std::uint64_t>(italic ? 1U : 0U) << 49U) |
                              (static_cast<std::uint64_t>(proportional ? 1U : 0U) << 48U) |
                              (static_cast<std::uint64_t>(codepoint) << 32U) |
                              (static_cast<std::uint64_t>(advance_width) << 16U) |
                              static_cast<std::uint64_t>(height);
    const auto found = cache.find(key);
    if (found != cache.end())
    {
        return &found->second->glyph;
    }

    if (cache_bytes + sizeof(CachedGlyph) + static_cast<std::size_t>(width) * height > CACHE_BUDGET_BYTES)
    {
        clear_cache();
    }
    CachedGlyph *entry = render(face->info, glyph_index, advance_width, height, pad, shear);
    if (entry == nullptr)
    {
        return nullptr;
    }
    const std::size_t bytes = sizeof(CachedGlyph) + static_cast<std::size_t>(entry->glyph.width) * height;
    cache.emplace(key, entry);
    cache_bytes += bytes;
    return &entry->glyph;
}
}

namespace vt_font
{
const Glyph *get(std::uint16_t codepoint, int width, int height, bool italic)
{
    return get_glyph(false, italic, codepoint, width, height, italic ? italic_pad(height) : 0);
}

float proportional_advance(std::uint16_t codepoint)
{
    codepoint = drawable_codepoint(codepoint);
    std::lock_guard<std::mutex> lock(cache_mutex);
    Face *face = init_face(FACE_PROPORTIONAL);
    if (face == nullptr)
    {
        return -1.0F;
    }
    const int glyph_index = stbtt_FindGlyphIndex(&face->info, codepoint);
    if ((glyph_index == 0) && (codepoint != ' '))
    {
        return -1.0F;
    }
    int advance = 0;
    int left_bearing = 0;
    stbtt_GetGlyphHMetrics(&face->info, glyph_index, &advance, &left_bearing);
    const float em_units = 1.0F / stbtt_ScaleForMappingEmToPixels(&face->info, 1.0F);
    return static_cast<float>(advance) / em_units / (CELL_ASCENT_EM + CELL_DESCENT_EM);
}

int proportional_pad(int height)
{
    return std::max(1, height / 6) + italic_pad(height);
}

const Glyph *get_proportional(std::uint16_t codepoint, int advance_width, int height, bool italic)
{
    return get_glyph(true, italic, codepoint, advance_width, height, proportional_pad(height));
}
}
