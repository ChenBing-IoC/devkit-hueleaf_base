#include "cjk_font.h"

#include <stdbool.h>
#include <stddef.h>
#include <string.h>

#include "esp_log.h"

/* EMBED_FILES in main/CMakeLists.txt; IDF names the symbol after the file's
 * basename only. */
extern const uint8_t _binary_cjk16_bin_start[]
    asm("_binary_cjk16_bin_start");

static const char *TAG = "font";

#define FONT_HEADER_BYTES 16
#define FONT_WIDTH_LATIN  8
#define FONT_WIDTH_CJK    16
#define FONT_HEIGHT       16

static cjk_font_t s_font;
static bool s_ready;

static uint16_t read_u16(const uint8_t *p)
{
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t read_u32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static int latin_index(uint32_t cp)
{
    if (cp >= 0x20 && cp <= 0x7E) return (int)(cp - 0x20);
    if (cp >= 0xA0 && cp <= 0xFF) return (0x7E - 0x20 + 1) + (int)(cp - 0xA0);
    return -1;
}

/* Sorted by codepoint, four bytes per entry: u16 codepoint, u16 glyph index. */
static const uint8_t *index_entry(uint32_t cp)
{
    uint16_t lo = 0;
    uint16_t hi = s_font.cjk_count;
    while (lo < hi) {
        const uint16_t mid = (uint16_t)(lo + (hi - lo) / 2);
        const uint8_t *entry = s_font.index + (size_t)mid * 4;
        const uint32_t value = read_u16(entry);
        if (value == cp) return entry;
        if (value < cp) {
            lo = (uint16_t)(mid + 1);
        } else {
            hi = mid;
        }
    }
    return NULL;
}

static bool font_load(void)
{
    const uint8_t *base = _binary_cjk16_bin_start;
    if (memcmp(base, "HLF1", 4) != 0) {
        ESP_LOGE(TAG, "cjk16.bin: bad magic");
        return false;
    }
    const uint16_t version = read_u16(base + 4);
    const uint16_t latin = read_u16(base + 6);
    const uint16_t cjk = read_u16(base + 8);
    const uint32_t cjk_off = read_u32(base + 12);
    if (version != 1 || latin == 0 || cjk == 0) {
        ESP_LOGE(TAG, "cjk16.bin: version %u latin %u cjk %u", version, latin, cjk);
        return false;
    }
    if (cjk_off < FONT_HEADER_BYTES + (uint32_t)latin * FONT_HEIGHT) {
        ESP_LOGE(TAG, "cjk16.bin: cjk offset %u", (unsigned)cjk_off);
        return false;
    }
    s_font.latin = base + FONT_HEADER_BYTES;
    s_font.latin_count = latin;
    s_font.cjk = base + cjk_off;
    s_font.cjk_count = cjk;
    s_font.index = s_font.cjk + (size_t)cjk * (FONT_WIDTH_CJK / 8) * FONT_HEIGHT;
    ESP_LOGI(TAG, "cjk16: %u latin, %u cjk glyphs", latin, cjk);
    return true;
}

const cjk_font_t *cjk_font_get(void)
{
    if (!s_ready) {
        s_ready = font_load();
    }
    return s_ready ? &s_font : NULL;
}

int cjk_font_width(uint32_t cp)
{
    return latin_index(cp) >= 0 ? FONT_WIDTH_LATIN : FONT_WIDTH_CJK;
}

const uint8_t *cjk_font_glyph(uint32_t cp, int *width)
{
    if (!cjk_font_get()) return NULL;

    const int latin = latin_index(cp);
    if (latin >= 0) {
        if (latin >= s_font.latin_count) return NULL;
        if (width) *width = FONT_WIDTH_LATIN;
        return s_font.latin + (size_t)latin * FONT_HEIGHT;
    }

    const uint8_t *entry = index_entry(cp);
    if (!entry) return NULL;
    const uint16_t glyph = read_u16(entry + 2);
    if (glyph >= s_font.cjk_count) return NULL;
    if (width) *width = FONT_WIDTH_CJK;
    return s_font.cjk + (size_t)glyph * 2 * FONT_HEIGHT;
}
