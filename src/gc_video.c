/*
 * Game.com picture to the Game & Watch LCD, scaled 1.5x (200x160 -> 300x240) in one pass.
 *
 * Nearest neighbour, exactly as scaling the 200x160 picture with dest(x, y) = src(x * 2 / 3,
 * y * 2 / 3): source columns 2k and 2k+1 become destination columns 3k, 3k+1 and 3k+2, and the
 * same for rows. The video RAM is read once, column by column (it is stored that way).
 */
#include <stdint.h>
#include "gamecom.h"
#include "gc_video.h"

void gc_video_fit(uint16_t *dst, int pitch, const uint16_t colors[5])
{
    uint8_t pens[4];
    const uint8_t *vram = gc_screen(pens);
    if (!vram) {
        for (int y = 0; y < 240; y++)
            for (int x = 0; x < 300; x++) dst[y * pitch + x] = colors[4];
        return;
    }
    const uint16_t c[4] = { colors[pens[0]], colors[pens[1]], colors[pens[2]], colors[pens[3]] };
    for (int x = 0; x < GC_SCREEN_W; x++) {
        const uint8_t *col = vram + 40 * x;
        /* source column x -> destination columns 3*(x/2) + (x odd ? 2 : 0 and 1) */
        uint16_t *d0 = dst + 3 * (x >> 1) + ((x & 1) ? 2 : 0);
        const int two = !(x & 1);
        for (int i = 0; i < 40; i++) {
            uint8_t p = col[i];
            uint16_t a = c[(p >> 6) & 3], b = c[(p >> 4) & 3], e = c[(p >> 2) & 3], f = c[p & 3];
            /* source rows 4i..4i+3 -> destination rows 6i..6i+5: a a b e e f */
            uint16_t *d = d0 + 6 * i * pitch;
            d[0] = a; d += pitch; d[0] = a; d += pitch; d[0] = b; d += pitch;
            d[0] = e; d += pitch; d[0] = e; d += pitch; d[0] = f;
            if (two) {
                d = d0 + 1 + 6 * i * pitch;
                d[0] = a; d += pitch; d[0] = a; d += pitch; d[0] = b; d += pitch;
                d[0] = e; d += pitch; d[0] = e; d += pitch; d[0] = f;
            }
        }
    }
}

/* Same size, smoothed: each 2x2 block of source pixels becomes 3x3, the middle row and column being
   the average of their neighbours. Fine dithering (clothes, shading) then keeps its look while a
   sprite moves, instead of its single and doubled columns trading places from one frame to the
   next. */
static inline uint16_t mix2(uint16_t a, uint16_t b)
{
    /* average of two RGB565 colours */
    return (uint16_t)(((a ^ b) & 0xF7DEu) >> 1) + (a & b);
}

void gc_video_fit_smooth(uint16_t *dst, int pitch, const uint16_t colors[5])
{
    uint8_t pens[4];
    const uint8_t *vram = gc_screen(pens);
    if (!vram) {
        for (int y = 0; y < 240; y++)
            for (int x = 0; x < 300; x++) dst[y * pitch + x] = colors[4];
        return;
    }
    const uint16_t c[4] = { colors[pens[0]], colors[pens[1]], colors[pens[2]], colors[pens[3]] };
    for (int k = 0; k < GC_SCREEN_W / 2; k++) {
        const uint8_t *c0 = vram + 40 * (2 * k), *c1 = c0 + 40;   /* columns 2k and 2k+1 */
        uint16_t *d = dst + 3 * k;
        for (int i = 0; i < 40; i++) {
            uint8_t p = c0[i], q = c1[i];
            for (int h = 0; h < 2; h++) {   /* source rows 4i+2h and 4i+2h+1 */
                int sh = 6 - 4 * h;
                uint16_t a = c[(p >> sh) & 3], b = c[(q >> sh) & 3];
                uint16_t e = c[(p >> (sh - 2)) & 3], f = c[(q >> (sh - 2)) & 3];
                uint16_t ab = mix2(a, b), ef = mix2(e, f);
                uint16_t *r = d + (6 * i + 3 * h) * pitch;
                r[0] = a;           r[1] = ab;            r[2] = b;            r += pitch;
                r[0] = mix2(a, e);  r[1] = mix2(ab, ef);  r[2] = mix2(b, f);   r += pitch;
                r[0] = e;           r[1] = ef;            r[2] = f;
            }
        }
    }
}
