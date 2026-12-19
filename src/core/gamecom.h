/* license:BSD-3-Clause
 * copyright-holders:Wilbert Pol, Robbbert (original MAME driver), nugget-tgc contributors (C port)
 *
 * Tiger Game.com machine emulation (platform independent, no SDL dependency).
 */
#ifndef TGC_GAMECOM_H
#define TGC_GAMECOM_H

#include <stdint.h>
#include <stddef.h>

#define GC_SCREEN_W 200
#define GC_SCREEN_H 160
/* CPU (system) clock. The default, 4.9152 MHz (9.8304 MHz crystal / 2), is derived from cycle-counted
   delay loops in Tiger's official SDK. MAME uses 5.5296 MHz (11.0592 MHz / 2). Everything else that
   is clocked in hardware (sound generators, timers, LCD refresh, clock timer) derives from this clock. */
#define GC_DEFAULT_CPU_CLOCK 4915200u
#define GC_MAME_CPU_CLOCK    5529600u

/* Buttons (bitmask passed to gc_set_buttons; 1 = pressed) */
enum {
    GC_BTN_UP     = 1 << 0,
    GC_BTN_DOWN   = 1 << 1,
    GC_BTN_LEFT   = 1 << 2,
    GC_BTN_RIGHT  = 1 << 3,
    GC_BTN_MENU   = 1 << 4,
    GC_BTN_PAUSE  = 1 << 5,
    GC_BTN_SOUND  = 1 << 6,
    GC_BTN_A      = 1 << 7,
    GC_BTN_B      = 1 << 8,
    GC_BTN_C      = 1 << 9,
    GC_BTN_D      = 1 << 10,
    GC_BTN_POWER  = 1 << 11
};

/* File loaders (not built with TGC_NO_FILEIO). Load firmware. Returns 0 on success, otherwise fills err. */
int  gc_load_bios(const char *internal_path, const char *external_path, char *err, size_t errlen);
/* Load firmware from a MAME-style gamecom.zip containing internal.bin and external.bin. */
int  gc_load_bios_zip(const char *zip_path, char *err, size_t errlen);
/* Use firmware already in memory (e.g. memory-mapped flash), without copying the 256 KB kernel.
   The buffers must stay valid until gc_shutdown or the next firmware load. */
int  gc_load_bios_rom(const uint8_t *internal, const uint8_t *external, size_t external_size,
                      char *err, size_t errlen);
/* Verify firmware CRC32s; returns 1 if both match known good dumps. */
int  gc_bios_crc_ok(uint32_t *crc_internal, uint32_t *crc_external);

/* Load a cartridge into slot 0 or 1 from memory or file (.bin/.tgc, or a .zip containing one). */
int  gc_load_cart_file(int slot, const char *path, char *err, size_t errlen);
int  gc_load_cart_mem(int slot, const uint8_t *data, size_t size, char *err, size_t errlen);
/* Use a cartridge image already in memory (e.g. memory-mapped flash) without copying it.
   Sizes: 32 KB to 2 MB (powers of two) or 1.75 MB. The buffer must stay valid while loaded. */
int  gc_load_cart_rom(int slot, const uint8_t *data, size_t size, char *err, size_t errlen);
void gc_unload_cart(int slot);
/* Internal name from the cartridge header (e.g. "PCConnect" for Web Link), or "" */
void gc_cart_name(int slot, char *out, size_t len);

void gc_init(void);
/* Set the CPU clock in Hz (call before gc_reset). Clamped to 1-20 MHz. */
void gc_set_cpu_clock(uint32_t hz);
uint32_t gc_cpu_clock(void);
/* Timer prescaler model: 0 = nugget-tgc default (measured against real hardware), 1 = MAME (all halved),
   2 = no halving. For experiments. */
void gc_set_timer_mode(int mode);
/* Force the LCD refresh rate in Hz (0 = use the LCD register formula). Call before gc_reset. */
void gc_set_refresh_override(double hz);
void gc_reset(void);
void gc_shutdown(void);

/* Run until the next frame is complete. */
void gc_run_frame(void);

/* Framebuffer: GC_SCREEN_W*GC_SCREEN_H bytes, each a "pen" 0..4 (0 = darkest, 4 = lightest). */
const uint8_t *gc_framebuffer(void);
/* Draw the current frame straight from video RAM as RGB565 (no intermediate framebuffer).
   pitch is in pixels; colors[pen] gives the color of each pen 0..4 (0 = darkest).
   Call right after gc_run_frame. With TGC_NO_FRAMEBUF defined, gc_framebuffer returns NULL. */
void gc_render_rgb565(uint16_t *dst, int pitch, const uint16_t colors[5]);
/* The video RAM page shown now (200 columns of 40 bytes, 4 pixels per byte, MSB = top pixel), and
   the pen (0..4) of each 2-bit pixel value; NULL when the LCD is off (everything is pen 4). */
const uint8_t *gc_screen(uint8_t pens[4]);
/* Pen (0..4) of one pixel of the current frame, read straight from video RAM */
uint8_t gc_pixel_pen(int x, int y);
/* Emulated refresh rate in Hz (depends on LCD registers the game programs). */
double gc_refresh_rate(void);

/* Input */
void gc_set_buttons(uint32_t mask);
/* Touch screen: x 0..199, y 0..159, pressed 0/1 */
void gc_set_stylus(int x, int y, int pressed);

/* Audio: mono signed 16-bit. Set output rate (call before running). */
void gc_set_sample_rate(double rate);
void gc_set_noise_enabled(int enabled);
/* Record full-screen redraws and run them only when the screen is needed (default on; same result) */
void gc_set_deferred_blits(int e);
/* Copy up to max samples generated so far; returns count copied. */
size_t gc_read_audio(int16_t *dst, size_t max);

/* Battery-backed extended RAM (8 KB) for optional persistence */
uint8_t *gc_extended_ram(void);
const uint8_t *gc_internal_ram(void);   /* 1 KB at 0000-03FF */
size_t   gc_extended_ram_size(void);

/* Save states */
size_t gc_state_size(void);
int    gc_state_save(uint8_t *dst, size_t len);
int    gc_state_load(const uint8_t *src, size_t len);

/* Serial port (UART) for the Internet / Web Link cartridges.
   The callback receives each byte the Game.com transmits. Bytes pushed with gc_serial_rx_push are
   delivered to the Game.com at the current baud rate. */
typedef void (*gc_serial_tx_fn)(uint8_t byte, void *user);
void   gc_set_serial_tx(gc_serial_tx_fn fn, void *user);
size_t gc_serial_rx_push(const uint8_t *data, size_t len);
size_t gc_serial_rx_space(void);
int    gc_serial_baud(void);          /* current baud rate as programmed by the software */
uint8_t gc_serial_control(void);      /* URTC register (bit 4 = TX enabled, bit 3 = RX enabled) */

/* Timing instrumentation (not part of save states) */
typedef struct {
    uint64_t cycles;         /* total CPU cycles */
    uint64_t halted_cycles;  /* cycles spent in HALT (idle) */
    uint32_t frames;         /* LCD frames */
    uint32_t page_flips;     /* LCDC display page changes = game's real frame rate */
    uint32_t vram_writes_frames; /* frames in which VRAM changed */
    uint32_t dma_ops;
    uint32_t dac_writes;     /* 8-bit PCM samples output */
    uint32_t tim0_irqs, tim1_irqs, clk_irqs;
    uint32_t lcdc_irqs_taken;
    uint32_t tim1_matches;   /* timer 1 counter matches (each should produce one interrupt) */
} gc_stats_t;
void gc_get_stats(gc_stats_t *out);
void gc_reset_stats(void);

uint32_t gc_crc32(const uint8_t *data, size_t len);

#endif
