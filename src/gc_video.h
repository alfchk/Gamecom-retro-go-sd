#ifndef GC_VIDEO_H
#define GC_VIDEO_H
#include <stdint.h>
/* Draw the current Game.com frame at 300x240 (1.5x) at dst; pitch in pixels; colors[pen]. */
void gc_video_fit(uint16_t *dst, int pitch, const uint16_t colors[5]);
/* The same, with the in-between rows and columns averaged (smooth) */
void gc_video_fit_smooth(uint16_t *dst, int pitch, const uint16_t colors[5]);
#endif
