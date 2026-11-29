#ifndef CONTENT_CJK_FONT_H
#define CONTENT_CJK_FONT_H

#include <stdint.h>

/* Bitmap font embedded from content/cjk16.bin (see tools/gen_cjk_font.py):
 * 8x16 half-width Latin and 16x16 full-width GB2312 glyphs. The font lives in
 * flash and is read in place; nothing is copied to RAM. */
typedef struct {
    const uint8_t *latin;   /* 16 bytes per glyph, bit7 = leftmost */
    const uint8_t *cjk;     /* 32 bytes per glyph, bit15 = leftmost */
    const uint8_t *index;   /* { u16 codepoint; u16 glyph } sorted by codepoint */
    uint16_t latin_count;
    uint16_t cjk_count;
} cjk_font_t;

/* NULL when the embedded blob is missing or malformed. */
const cjk_font_t *cjk_font_get(void);

/* Cell width in pixels: 8 for Latin-1, 16 for everything else. */
int cjk_font_width(uint32_t codepoint);

/* Glyph rows, or NULL when the codepoint has no glyph. `width` receives 8 or
 * 16. Missing glyphs are drawn as an empty box by the page renderer. */
const uint8_t *cjk_font_glyph(uint32_t codepoint, int *width);

#endif /* CONTENT_CJK_FONT_H */
