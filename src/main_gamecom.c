/*
 * Tiger Game.com for the Game & Watch (Retro-Go SD).
 *
 * Standalone core (sdk/): the launcher loads /cores/gamecom.bin from the SD card.
 * Porting layer for the nugget-tgc core (core/, BSD-3-Clause): firmware and cartridge loading,
 * video scaling, audio, buttons and a stylus cursor, save states and the battery-backed RAM.
 *
 * Files on the SD card:
 *   /bios/gamecom/internal.bin   SM8521 internal ROM, 4096 bytes   (CRC32 a0cec361)
 *   /bios/gamecom/external.bin   system kernel ROM, 262144 bytes   (CRC32 e235a589)
 *   /roms/gamecom/<game>.bin     cartridges (32 KB to 2 MB, or 1.75 MB)
 *
 * Controls (Mario and Zelda units):
 *   D-pad, A, B       Game.com D-pad, A, B (or C, D: see "A/B buttons" in the game menu)
 *   GAME              Game.com PAUSE
 *   TIME              stylus mode on/off. In stylus mode the D-pad moves a cursor and A touches
 *                     the screen; B or TIME leaves stylus mode.
 *   START / SELECT    Game.com C / D (Zelda unit only)
 *   PAUSE/SET         Retro-Go menu: palette, A/B mapping, Game.com MENU and SOUND buttons,
 *                     start cartridge automatically
 *
 * Timing: the Game & Watch LCD runs at 50 Hz and the emulation is paced by audio. Each 50 Hz
 * frame consumes exactly 1/50 s of emulated sound, running as many Game.com frames (about
 * 49 Hz, programmed by the game) as needed to produce it, so the game runs at its real speed.
 */
#include <odroid_system.h>
#include <stdint.h>
#include <stdbool.h>
#include <string.h>
#include <stdio.h>

#include "main.h"
#include "stm32h7xx.h"
#include "gw_lcd.h"
#include "gw_audio.h"
#include "gw_malloc.h"
#include "common.h"
#include "rom_manager.h"
#include "odroid_settings.h"
#include "odroid_overlay.h"
#include "appid.h"
#include "rg_storage.h"
#include "gw_core_bridge.h"

#include "gamecom.h"
#include "gc_autostart.h"
#include "gc_video.h"

int app_main_gamecom(uint8_t load_state, uint8_t start_paused, int8_t save_slot);

#define GC_FPS            50
#define GC_SAMPLE_RATE    32000
#define GC_AUDIO_LEN      (GC_SAMPLE_RATE / GC_FPS)        /* 640 samples per LCD frame */

#define GC_BIOS_INTERNAL  "/bios/gamecom/internal.bin"
#define GC_BIOS_EXTERNAL  "/bios/gamecom/external.bin"
#define GC_IROM_SIZE      4096
#define GC_KERNEL_SIZE    0x40000

/* One Game.com frame in RGB565 for the 1:1 and full-screen modes (1.5x draws straight to the LCD) */
static uint16_t gc_frame[GC_SCREEN_W * GC_SCREEN_H];

/* Audio produced by the core, waiting to be played: at most one LCD frame's worth plus one
   Game.com frame's worth (32000 / ~49 Hz = ~660 samples) */
static int16_t audio_acc[GC_AUDIO_LEN + 1024];
static int     audio_fill;

/* ------------------------------------------------------------------ */
/* Palettes: colour of pens 0 (darkest) to 4 (lightest) */
#define RGB565(r, g, b) ((uint16_t)((((r) & 0xF8) << 8) | (((g) & 0xFC) << 3) | ((b) >> 3)))
static const uint16_t palettes[][5] = {
    { RGB565(0x00, 0x00, 0x00), RGB565(0x55, 0x55, 0x55), RGB565(0x8A, 0x8A, 0x8A),
      RGB565(0xC0, 0xC0, 0xC0), RGB565(0xF4, 0xF4, 0xF4) },                       /* Grey */
    { RGB565(0x1E, 0x24, 0x1A), RGB565(0x4A, 0x55, 0x3E), RGB565(0x78, 0x85, 0x66),
      RGB565(0xA4, 0xB2, 0x8E), RGB565(0xCB, 0xD5, 0xB4) },                       /* LCD */
    { RGB565(0xF4, 0xF4, 0xF4), RGB565(0xC0, 0xC0, 0xC0), RGB565(0x8A, 0x8A, 0x8A),
      RGB565(0x55, 0x55, 0x55), RGB565(0x00, 0x00, 0x00) },                       /* Inverted */
};
static const char *palette_names[] = { "Grey", "LCD", "Inverted" };
#define PALETTE_COUNT ((int)(sizeof(palettes) / sizeof(palettes[0])))
static int palette_index;

/* ------------------------------------------------------------------ */
/* Input state */
static bool     ab_are_cd;          /* A/B buttons send C/D instead */
static bool     stylus_mode;        /* D-pad moves the cursor, A touches */
static int      cursor_x = GC_SCREEN_W / 2, cursor_y = GC_SCREEN_H / 2;
static int      cursor_held;        /* frames the D-pad has been held, for acceleration */
static bool     prev_time, prev_b;
static int      press_menu_frames;  /* Game.com MENU / SOUND pressed from the Retro-Go menu */
static int      press_sound_frames;
static bool     autostart_enabled = true;
static uint32_t buttons_from_pad;
static bool     stylus_from_pad;

/* Battery-backed RAM (phone book, calendar, high scores) as last loaded or saved */
static uint8_t  xram_saved[0x2000];

/* ------------------------------------------------------------------ */
/* Stylus cursor: a small crosshair, inverted so it shows on every shade. (cx, cy) is the cursor on
   an image of w x h pixels at fb with the given pitch; arm is the half-length of each arm. */
static void draw_cursor(uint16_t *fb, int pitch, int w, int h, int cx, int cy, int arm)
{
    if (!stylus_mode) return;
    for (int d = -arm; d <= arm; d++) {
        int x = cx + d, y = cy + d;
        if (d == 0) continue;
        if (x >= 0 && x < w) fb[cy * pitch + x] ^= 0xFFFF;
        if (y >= 0 && y < h) fb[y * pitch + cx] ^= 0xFFFF;
    }
}

/* Nearest-neighbour scaling of gc_frame to dest_w x dest_h, centred on the 320x240 LCD */
static void screen_blit_nn(int dest_w, int dest_h)
{
    static uint8_t xmap[GW_LCD_WIDTH];
    static int xmap_w;
    uint16_t *dest = lcd_get_active_buffer();
    int hpad = (GW_LCD_WIDTH - dest_w) / 2;
    int vpad = (GW_LCD_HEIGHT - dest_h) / 2;

    if (xmap_w != dest_w) {
        for (int x = 0; x < dest_w; x++) xmap[x] = (uint8_t)(x * GC_SCREEN_W / dest_w);
        xmap_w = dest_w;
    }
    for (int y = 0; y < dest_h; y++) {
        const uint16_t *src = &gc_frame[(y * GC_SCREEN_H / dest_h) * GC_SCREEN_W];
        uint16_t *d = &dest[(y + vpad) * GW_LCD_WIDTH + hpad];
        for (int x = 0; x < dest_w; x++) d[x] = src[xmap[x]];
    }
}

static void render_frame(void)
{
    gc_render_rgb565(gc_frame, GC_SCREEN_W, palettes[palette_index]);
    draw_cursor(gc_frame, GC_SCREEN_W, GC_SCREEN_W, GC_SCREEN_H, cursor_x, cursor_y, 4);
}

/* lcd_swap() only switches buffers at the LCD's next vertical blank. Until then the "active"
   buffer is still the one on screen, and drawing into it shows torn pictures and stray lines.
   Busy-wait (no WFI) with a timeout of one LCD frame, as the Laserdisc core does. */
static void lcd_wait_swap_done(void)
{
    uint32_t t0 = DWT->CYCCNT;
    const uint32_t limit = 7000000u;   /* about one 50 Hz frame at 340 MHz */
    while (lcd_is_swap_pending() && DWT->CYCCNT - t0 < limit) { }
}

/* Draw the current Game.com frame on the LCD buffer being prepared */
static void blit_emulator(void)
{
    uint16_t *dest = lcd_get_active_buffer();
    const uint16_t border = palettes[palette_index][4];

    switch (odroid_display_get_scaling_mode()) {
    case ODROID_DISPLAY_SCALING_OFF:
        /* 1:1, centred */
        /* only the border around the picture: clearing the whole buffer and drawing again
           shows white bands if the LCD ever reads the buffer meanwhile */
        render_frame();
        for (int y = 0; y < GW_LCD_HEIGHT; y++)
            for (int x = 0; x < GW_LCD_WIDTH; x++)
                if (y < 40 || y >= 200 || x < 60 || x >= 260) dest[y * GW_LCD_WIDTH + x] = border;
        screen_blit_nn(GC_SCREEN_W, GC_SCREEN_H);
        break;
    case ODROID_DISPLAY_SCALING_FULL:
        /* stretched to the whole screen */
        render_frame();
        screen_blit_nn(GW_LCD_WIDTH, GW_LCD_HEIGHT);
        break;
    case ODROID_DISPLAY_SCALING_FIT:
    case ODROID_DISPLAY_SCALING_CUSTOM:
    default:
        /* 1.5x keeps the aspect ratio and fills the height: 300x240, drawn straight from the
           Game.com's video RAM (gc_video.c) */
        for (int y = 0; y < GW_LCD_HEIGHT; y++)
            for (int x = 0; x < 10; x++) {
                dest[y * GW_LCD_WIDTH + x] = border;
                dest[y * GW_LCD_WIDTH + GW_LCD_WIDTH - 1 - x] = border;
            }
        if (odroid_display_get_filter_mode() != ODROID_DISPLAY_FILTER_OFF)
            gc_video_fit_smooth(dest + 10, GW_LCD_WIDTH, palettes[palette_index]);
        else
            gc_video_fit(dest + 10, GW_LCD_WIDTH, palettes[palette_index]);
        draw_cursor(dest + 10, GW_LCD_WIDTH, 300, 240, cursor_x * 3 / 2, cursor_y * 3 / 2, 6);
        break;
    }
}

static void blit(void)
{
    blit_emulator();
    common_ingame_overlay();
}

/* ------------------------------------------------------------------ */
/* Save states: the whole machine. Stored in the LCD buffer that is not shown, like other cores. */
static bool LoadState(const char *savePathName)
{
    size_t size = gc_state_size();
    uint8_t *data = (uint8_t *)lcd_get_active_buffer();
    if (size > GW_LCD_FRAME_SIZE) return false;

    FILE *file = fopen(savePathName, "rb");
    if (file == NULL) return false;
    size_t read = fread(data, size, 1, file);
    fclose(file);
    if (!read) return false;

    bool ok = gc_state_load(data, size) == 0;
    lcd_clear_active_buffer();
    if (ok) {
        gc_autostart_arm(0);       /* the state already has the game running */
        audio_fill = 0;
    }
    return ok;
}

static bool SaveState(const char *savePathName)
{
    size_t size = gc_state_size();
    lcd_wait_for_vblank();
    uint8_t *data = (uint8_t *)lcd_get_active_buffer();
    if (size > GW_LCD_FRAME_SIZE) return false;

    if (gc_state_save(data, size) != 0) return false;
    FILE *file = fopen(savePathName, "wb");
    if (file == NULL) return false;
    size_t written = fwrite(data, size, 1, file);
    fclose(file);
    return written != 0;
}

static void *Screenshot(void)
{
    lcd_wait_for_vblank();
    lcd_clear_active_buffer();
    blit_emulator();
    return lcd_get_active_buffer();
}

/* Battery-backed extended RAM, saved next to the game's other saves when it changed */
static void gc_sram_load(void)
{
    char *path = odroid_system_get_path(ODROID_PATH_SAVE_SRAM, ACTIVE_FILE->path);
    FILE *f = fopen(path, "rb");
    if (f) {
        if (fread(gc_extended_ram(), 1, gc_extended_ram_size(), f) != gc_extended_ram_size())
            memset(gc_extended_ram(), 0, gc_extended_ram_size());
        fclose(f);
    }
    free(path);
    memcpy(xram_saved, gc_extended_ram(), sizeof(xram_saved));
}

static void gc_sram_save(void)
{
    if (memcmp(xram_saved, gc_extended_ram(), sizeof(xram_saved)) == 0) return;
    char *path = odroid_system_get_path(ODROID_PATH_SAVE_SRAM, ACTIVE_FILE->path);
    FILE *f = fopen(path, "wb");
    if (f) {
        if (fwrite(gc_extended_ram(), 1, gc_extended_ram_size(), f) == gc_extended_ram_size())
            memcpy(xram_saved, gc_extended_ram(), sizeof(xram_saved));
        fclose(f);
    }
    free(path);
}

static void Shutdown(void)
{
    gc_sram_save();
}

/* ------------------------------------------------------------------ */
/* Retro-Go menu entries */
static bool palette_update_cb(odroid_dialog_choice_t *option, odroid_dialog_event_t event, uint32_t repeat)
{
    if (event == ODROID_DIALOG_PREV) palette_index = palette_index > 0 ? palette_index - 1 : PALETTE_COUNT - 1;
    if (event == ODROID_DIALOG_NEXT) palette_index = palette_index < PALETTE_COUNT - 1 ? palette_index + 1 : 0;
    if (event == ODROID_DIALOG_PREV || event == ODROID_DIALOG_NEXT) {
        odroid_settings_Palette_set(palette_index);
    }
    strcpy(option->value, palette_names[palette_index]);
    return event == ODROID_DIALOG_ENTER;
}

static bool ab_update_cb(odroid_dialog_choice_t *option, odroid_dialog_event_t event, uint32_t repeat)
{
    if (event == ODROID_DIALOG_PREV || event == ODROID_DIALOG_NEXT) ab_are_cd = !ab_are_cd;
    strcpy(option->value, ab_are_cd ? "C / D" : "A / B");
    return event == ODROID_DIALOG_ENTER;
}

static bool autostart_update_cb(odroid_dialog_choice_t *option, odroid_dialog_event_t event, uint32_t repeat)
{
    if (event == ODROID_DIALOG_PREV || event == ODROID_DIALOG_NEXT) autostart_enabled = !autostart_enabled;
    strcpy(option->value, autostart_enabled ? "On" : "Off");
    return event == ODROID_DIALOG_ENTER;
}

/* Speed display: share of the Game & Watch CPU spent emulating, Game.com frames per second and
   emulated time per real second, over the last second */
static bool show_speed = true;
static char speed_text[48];
static uint32_t speed_busy_cycles, speed_frames, speed_samples, speed_t0, speed_c0;

static bool speed_update_cb(odroid_dialog_choice_t *option, odroid_dialog_event_t event, uint32_t repeat)
{
    if (event == ODROID_DIALOG_PREV || event == ODROID_DIALOG_NEXT) show_speed = !show_speed;
    strcpy(option->value, show_speed ? "On" : "Off");
    return event == ODROID_DIALOG_ENTER;
}

static bool deferred_blits = true;
static bool deferred_update_cb(odroid_dialog_choice_t *option, odroid_dialog_event_t event, uint32_t repeat)
{
    if (event == ODROID_DIALOG_PREV || event == ODROID_DIALOG_NEXT) {
        deferred_blits = !deferred_blits;
        gc_set_deferred_blits(deferred_blits);
    }
    strcpy(option->value, deferred_blits ? "On" : "Off");
    return event == ODROID_DIALOG_ENTER;
}

static void speed_init(void)
{
    CoreDebug->DEMCR |= CoreDebug_DEMCR_TRCENA_Msk;
    DWT->LAR = 0xC5ACCE55;
    DWT->CTRL |= DWT_CTRL_CYCCNTENA_Msk;
    speed_t0 = HAL_GetTick();
    speed_c0 = DWT->CYCCNT;
}

static void speed_tick(void)
{
    uint32_t now = HAL_GetTick();
    if (now - speed_t0 < 1000) return;
    uint32_t total = DWT->CYCCNT - speed_c0;
    uint32_t ms = now - speed_t0;
    unsigned busy = total ? (unsigned)((uint64_t)speed_busy_cycles * 100 / total) : 0;
    unsigned fps = (unsigned)(speed_frames * 1000u / ms);
    unsigned rt = (unsigned)((uint64_t)speed_samples * 100000u / ((uint64_t)GC_SAMPLE_RATE * ms));
    snprintf(speed_text, sizeof(speed_text), "CPU %u%% %ufps %u%% %luMHz", busy, fps, rt,
             (unsigned long)((uint64_t)total * 1000u / ms / 1000000u));
    speed_busy_cycles = speed_frames = speed_samples = 0;
    speed_t0 = now;
    speed_c0 = DWT->CYCCNT;
}

static bool press_menu_cb(odroid_dialog_choice_t *option, odroid_dialog_event_t event, uint32_t repeat)
{
    if (event == ODROID_DIALOG_ENTER) press_menu_frames = 6;
    return event == ODROID_DIALOG_ENTER;   /* close the menu so the game sees the press */
}

static bool press_sound_cb(odroid_dialog_choice_t *option, odroid_dialog_event_t event, uint32_t repeat)
{
    if (event == ODROID_DIALOG_ENTER) press_sound_frames = 6;
    return event == ODROID_DIALOG_ENTER;
}

/* ------------------------------------------------------------------ */
static void read_input(const odroid_gamepad_state_t *joystick)
{
    const uint8_t *v = joystick->values;
    uint32_t mask = 0;

    /* TIME toggles stylus mode; B also leaves it */
    if (v[ODROID_INPUT_SELECT] && !prev_time) stylus_mode = !stylus_mode;
    if (stylus_mode && v[ODROID_INPUT_B] && !prev_b) stylus_mode = false;
    prev_time = v[ODROID_INPUT_SELECT];
    prev_b = v[ODROID_INPUT_B];

    if (stylus_mode) {
        int dx = v[ODROID_INPUT_RIGHT] - v[ODROID_INPUT_LEFT];
        int dy = v[ODROID_INPUT_DOWN] - v[ODROID_INPUT_UP];
        if (dx || dy) {
            int speed = cursor_held < 8 ? 1 : (cursor_held < 24 ? 2 : 4);
            cursor_held++;
            cursor_x += dx * speed;
            cursor_y += dy * speed;
            if (cursor_x < 0) cursor_x = 0;
            if (cursor_x >= GC_SCREEN_W) cursor_x = GC_SCREEN_W - 1;
            if (cursor_y < 0) cursor_y = 0;
            if (cursor_y >= GC_SCREEN_H) cursor_y = GC_SCREEN_H - 1;
        } else {
            cursor_held = 0;
        }
        stylus_from_pad = v[ODROID_INPUT_A];
    } else {
        stylus_from_pad = false;
        if (v[ODROID_INPUT_UP])    mask |= GC_BTN_UP;
        if (v[ODROID_INPUT_DOWN])  mask |= GC_BTN_DOWN;
        if (v[ODROID_INPUT_LEFT])  mask |= GC_BTN_LEFT;
        if (v[ODROID_INPUT_RIGHT]) mask |= GC_BTN_RIGHT;
        if (v[ODROID_INPUT_A])     mask |= ab_are_cd ? GC_BTN_C : GC_BTN_A;
        if (v[ODROID_INPUT_B])     mask |= ab_are_cd ? GC_BTN_D : GC_BTN_B;
    }
    if (v[ODROID_INPUT_START]) mask |= GC_BTN_PAUSE;      /* GAME button */
    if (v[ODROID_INPUT_X])     mask |= GC_BTN_C;          /* Zelda START */
    if (v[ODROID_INPUT_Y])     mask |= GC_BTN_D;          /* Zelda SELECT */
    if (press_menu_frames > 0)  { mask |= GC_BTN_MENU;  press_menu_frames--; }
    if (press_sound_frames > 0) { mask |= GC_BTN_SOUND; press_sound_frames--; }
    buttons_from_pad = mask;
}

/* Run one Game.com frame with the current input (and the automatic CARTRIDGE tap) */
static void run_emulated_frame(void)
{
    int ax, ay;
    gc_set_buttons(buttons_from_pad);
    if (gc_autostart_active() && gc_autostart_frame(&ax, &ay))
        gc_set_stylus(ax, ay, 1);
    else
        gc_set_stylus(cursor_x, cursor_y, stylus_from_pad);

    gc_run_frame();
    speed_frames++;

    size_t room = sizeof(audio_acc) / sizeof(audio_acc[0]) - (size_t)audio_fill;
    int got = (int)gc_read_audio(&audio_acc[audio_fill], room);
    audio_fill += got;
    speed_samples += (uint32_t)got;
}

static void pcm_submit(void)
{
    int16_t *sound_buffer = audio_get_active_buffer();
    uint16_t len = audio_get_buffer_length();
    if (len > audio_fill) len = (uint16_t)audio_fill;

    if (common_emu_sound_loop_is_muted()) {
        /* audio is already silenced; just consume the samples */
    } else {
        int32_t factor = common_emu_sound_get_volume();
        for (int i = 0; i < len; i++) sound_buffer[i] = (int16_t)((audio_acc[i] * factor) >> 8);
    }
    audio_fill -= len;
    memmove(audio_acc, &audio_acc[len], (size_t)audio_fill * sizeof(audio_acc[0]));
}

/* ------------------------------------------------------------------ */
/* Show an error for a few seconds, then go back to the launcher */
static void fatal(const char *line1, const char *line2)
{
    printf("gamecom: %s %s\n", line1, line2);
    for (int i = 0; i < 2; i++) {
        lcd_clear_active_buffer();
        odroid_overlay_draw_text(8, 100, GW_LCD_WIDTH - 16, line1, 0xFFFF, 0x0000);
        odroid_overlay_draw_text(8, 116, GW_LCD_WIDTH - 16, line2, 0xFFFF, 0x0000);
        lcd_swap();
        lcd_wait_for_vblank();
    }
    for (int i = 0; i < 50; i++) { wdog_refresh(); HAL_Delay(100); }
    odroid_system_switch_app(0);
    while (1) { wdog_refresh(); HAL_Delay(100); }
}

/* After sleep: back to the clock set at start (see app_main_gamecom) */
static void sleep_wake_up(void)
{
    if (odroid_settings_cpu_oc_level_get() == 0) {
        SystemClock_Config(2);
        odroid_audio_init(odroid_audio_sample_rate_get());
        audio_start_playing_full_length(audio_get_buffer_full_length());
    }
}

static bool load_firmware(void)
{
    static uint8_t irom[GC_IROM_SIZE];
    char err[96];

    FILE *f = fopen(GC_BIOS_INTERNAL, "rb");
    if (!f) return false;
    size_t n = fread(irom, 1, sizeof(irom), f);
    int extra = fgetc(f);
    fclose(f);
    if (n != sizeof(irom) || extra != EOF) return false;

    /* The BIOS runs most of the time (the Tiger logo, the menus, the sound and system routines the
       games call): keep it in internal RAM, which is much faster than the flash cache. */
    uint32_t kernel_size = 0;
    const uint8_t *kernel = NULL;
    if (ram_get_free_size() >= GC_KERNEL_SIZE + 32 * 1024) {
        uint8_t *buf = ram_malloc(GC_KERNEL_SIZE);
        FILE *k = buf ? fopen(GC_BIOS_EXTERNAL, "rb") : NULL;
        if (k) {
            size_t got = fread(buf, 1, GC_KERNEL_SIZE, k);
            int more = fgetc(k);
            fclose(k);
            if (got == GC_KERNEL_SIZE && more == EOF) { kernel = buf; kernel_size = GC_KERNEL_SIZE; }
        }
    }
    if (!kernel) kernel = odroid_overlay_cache_file_in_flash(GC_BIOS_EXTERNAL, &kernel_size, false);
    if (!kernel || kernel_size != GC_KERNEL_SIZE) return false;

    if (gc_load_bios_rom(irom, kernel, kernel_size, err, sizeof(err)) != 0) {
        printf("gamecom: %s\n", err);
        return false;
    }
    return true;
}

static bool load_cartridge(void)
{
    char err[96];
    uint32_t size = ACTIVE_FILE->size;
    /* Cartridges are read in place from the flash cache: up to 2 MB, never copied to RAM */
    const uint8_t *rom = odroid_overlay_cache_file_in_flash(ACTIVE_FILE->path, &size, false);
    if (!rom || !size) return false;
    if (gc_load_cart_rom(0, rom, size, err, sizeof(err)) != 0) {
        printf("gamecom: %s\n", err);
        return false;
    }
    return true;
}

int app_main_gamecom(uint8_t load_state, uint8_t start_paused, int8_t save_slot)
{
    char palette_value[16];
    char ab_value[16];
    char autostart_value[16];
    char speed_value[16];
    char deferred_value[16];
    odroid_gamepad_state_t joystick;
    odroid_dialog_choice_t options[] = {
        {100, "Palette", palette_value, 1, &palette_update_cb},
        {101, "A/B buttons", ab_value, 1, &ab_update_cb},
        {102, "Press MENU", "", 1, &press_menu_cb},
        {103, "Press SOUND", "", 1, &press_sound_cb},
        {104, "Auto-start cartridge", autostart_value, 1, &autostart_update_cb},
        {105, "Show speed", speed_value, 1, &speed_update_cb},
        {106, "Deferred blits", deferred_value, 1, &deferred_update_cb},
        ODROID_DIALOG_CHOICE_LAST
    };

    /* The CPU's top stock-safe clock when no overclocking is set (as the other external cores) */
    if (odroid_settings_cpu_oc_level_get() == 0)
        SystemClock_Config(2);

    if (start_paused) {
        common_emu_state.pause_after_frames = 2;
        odroid_audio_mute(true);
    } else {
        common_emu_state.pause_after_frames = 0;
    }
    common_emu_state.frame_time_10us = (uint16_t)(100000 / GC_FPS + 0.5f);
    lcd_set_refresh_rate(GC_FPS);

    odroid_system_init(APPID_CORE, GC_SAMPLE_RATE);
    odroid_system_emu_init(&LoadState, &SaveState, &Screenshot, &Shutdown, &sleep_wake_up, &gc_sram_save, NULL);
    lcd_setup_framebuffers(LCD_MODE_RGB565);

    palette_index = odroid_settings_Palette_get();
    if (palette_index < 0 || palette_index >= PALETTE_COUNT) palette_index = 1;

    gc_init();
    gc_set_sample_rate(GC_SAMPLE_RATE);

    if (!load_firmware())
        fatal("Game.com firmware missing:", "/bios/gamecom/internal.bin + external.bin");
    if (!load_cartridge())
        fatal("This Game.com cartridge", "could not be loaded");

    gc_sram_load();
    gc_reset();
    gc_autostart_arm(autostart_enabled);

    audio_start_playing(GC_AUDIO_LEN);
    audio_fill = 0;

    if (load_state) {
        odroid_system_emu_load_state(save_slot);
    } else {
        lcd_clear_buffers();
    }

    speed_init();
    while (true) {
        wdog_refresh();

        bool drawFrame = common_emu_frame_loop();

        odroid_input_read_gamepad(&joystick);
        common_emu_input_loop(&joystick, options, &blit);
        common_emu_input_loop_handle_turbo(&joystick);
        read_input(&joystick);

        /* Emulate until there is one LCD frame's worth of sound */
        uint32_t c_start = DWT->CYCCNT;
        while (audio_fill < audio_get_buffer_length())
            run_emulated_frame();

        if (drawFrame) {
            /* lcd_swap() only takes effect at the LCD's next vertical blank: until then the buffer
               we are about to draw into is still the one on screen. Drawing into it showed half
               old, half new pictures (parts of moving sprites missing, uneven fades). */
            speed_busy_cycles += DWT->CYCCNT - c_start;
            lcd_wait_swap_done();
            c_start = DWT->CYCCNT;
            blit();
            speed_busy_cycles += DWT->CYCCNT - c_start;
            if (show_speed && speed_text[0])
                odroid_overlay_draw_text(0, 0, GW_LCD_WIDTH, speed_text, 0xFFFF, 0x0000);
            lcd_swap();
        } else {
            speed_busy_cycles += DWT->CYCCNT - c_start;
        }
        speed_tick();

        pcm_submit();
        common_emu_sound_sync(false);
    }
    return 0;
}
