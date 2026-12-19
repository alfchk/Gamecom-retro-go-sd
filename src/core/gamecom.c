/* license:BSD-3-Clause
 * copyright-holders:Wilbert Pol, Robbbert (original MAME driver), nugget-tgc contributors (C port)
 *
 * Tiger Game.com machine emulation. Ported from MAME's src/mame/tiger/gamecom*.cpp.
 *
 * Memory map (SM8521 view):
 *   0000-03FF  internal RAM + CPU register file / I/O registers (0010-007F)
 *   1000-1FFF  SM8521 internal ROM ("internal.bin", 4 KB)
 *   2000-9FFF  four 8 KB banks, MMU1-MMU4: kernel ROM (bank < 0x20) or cartridge (bank >= 0x20)
 *   A000-DFFF  VRAM, 16 KB, write-only (two 8 KB 200x160x2bpp pages)
 *   E000-FFFF  extended RAM, 8 KB
 */
#include "gamecom.h"
#include "sm8500.h"
#ifndef TGC_NO_FILEIO
#include "unzip.h"
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stddef.h>
#include <math.h>

/* SM8521 register addresses */
enum {
    R_IE0 = 0x10, R_IE1 = 0x11, R_IR0 = 0x12, R_IR1 = 0x13,
    R_P0 = 0x14, R_P1 = 0x15, R_P2 = 0x16, R_P3 = 0x17,
    R_SYS = 0x19, R_CKC = 0x1A, R_SPH = 0x1C, R_SPL = 0x1D, R_PS0 = 0x1E, R_PS1 = 0x1F,
    R_MMU0 = 0x24, R_MMU1 = 0x25, R_MMU2 = 0x26, R_MMU3 = 0x27, R_MMU4 = 0x28,
    R_LCDC = 0x30, R_LCH = 0x31, R_LCV = 0x32,
    R_DMC = 0x34, R_DMX1 = 0x35, R_DMY1 = 0x36, R_DMDX = 0x37, R_DMDY = 0x38,
    R_DMX2 = 0x39, R_DMY2 = 0x3A, R_DMPL = 0x3B, R_DMBR = 0x3C, R_DMVP = 0x3D,
    R_SGC = 0x40, R_SG0L = 0x42, R_SG1L = 0x44, R_SG0TH = 0x46, R_SG0TL = 0x47,
    R_SG1TH = 0x48, R_SG1TL = 0x49, R_SG2L = 0x4A, R_SG2TH = 0x4C, R_SG2TL = 0x4D,
    R_SGDA = 0x4E,
    R_URTT = 0x2B, R_URTR = 0x2C, R_URTS = 0x2D, R_URTC = 0x2E,
    R_TM0C = 0x50, R_TM0D = 0x51, R_TM1C = 0x52, R_TM1D = 0x53, R_CLKT = 0x54,
    R_WDT = 0x5E, R_WDTC = 0x5F,
    R_SG0W0 = 0x60, R_SG1W0 = 0x70
};

#define KERNEL_SIZE   0x40000
#define IROM_SIZE     0x1000
#define CART_ALLOC    0x200000
#define DEFAULT_REFRESH_HZ 59.732155  /* used until the game programs the LCD timing registers */
#ifndef GC_AUDIO_RING
#define GC_AUDIO_RING 32768        /* output samples buffered; embedded builds can use much less */
#endif
#define AUDIO_RING    GC_AUDIO_RING

static const uint32_t CRC_INTERNAL = 0xa0cec361u;
static const uint32_t CRC_EXTERNAL = 0xe235a589u;

static const int timer_limit[8] = { 2, 1024, 2048, 4096, 8192, 16384, 32768, 65536 };
static uint32_t timer_prescale(int sel);

typedef struct { uint8_t enabled; uint32_t prescale_count, prescale_max; uint8_t upcounter_max; } gc_timer_t;

/* Everything that goes into a save state */
typedef struct {
    uint8_t  ram[0x400];
    uint8_t  vram[0x4000];
    uint8_t  xram[0x2000];
    uint8_t  bank_src[5];        /* 0 = kernel, 1 = cart slot 0, 2 = cart slot 1 */
    uint32_t bank_off[5];
    int8_t   cart_sel;           /* -1 none, 0 or 1 */
    uint8_t  lcdc, lch, lcv;
    uint32_t frame_cycles, frame_pos;
    gc_timer_t timer[2];
    uint8_t  clk_enabled;
    uint32_t clk_count, clk_period;
    /* sound */
    uint8_t  sgc, sg0l, sg1l, sg2l, sgda;
    uint16_t sg0t, sg1t, sg2t;
    uint8_t  sgw[2][16];
    uint8_t  snd_cnt[2];
    uint8_t  dac4[2];
    uint32_t snd_acc[2], snd_period[2];
    uint32_t noise_acc;
    uint16_t lfsr;
    uint8_t  dac8;
    /* UART */
    uint8_t  tx_shift; uint8_t tx_busy; uint32_t tx_count;
    uint8_t  rx_busy;  uint8_t rx_data; uint32_t rx_count;
} gc_machine_t;

/* URTS bits */
#define URTS_RBSY 0x20
#define URTS_OR   0x10
#define URTS_FE   0x08
#define URTS_PE   0x04
#define URTS_TDRE 0x02
#define URTS_RDRF 0x01
/* URTC bits */
#define URTC_TE   0x10
#define URTC_RE   0x08

static gc_machine_t M;

/* Lazy peripheral updates. Timers, sound, the UART and the LCD frame counter are only brought up to
   date at the next event, or just before the CPU reads or writes one of their registers. In between,
   the CPU's cycles accumulate in 'pending'. Up to an event, advancing these blocks in one call gives
   exactly the same state as advancing them after every instruction. */
static uint32_t pending;
static int      events_dirty;     /* peripheral state changed: recompute the next event */
static uint32_t next_event;        /* pending cycles at which the next event happens */
/* What a write to I/O register 20-7F means for the lazily updated peripherals:
   0 nothing (MMU, blitter, watchdog), 1 catch them up first (sound),
   2 catch them up and recompute the next event (UART, LCD timing, timers) */
static uint8_t io_write_class(uint16_t a)
{
    if ((a >= 0x2B && a <= 0x2E) || (a >= 0x30 && a <= 0x32) || (a >= 0x50 && a <= 0x54))
        return 2;
    if ((a >= 0x40 && a <= 0x4F) || (a >= 0x60 && a <= 0x7F)) return 1;   /* sound: the mix only */
    return 0;
}

static void flush_pending(void);

#ifdef TGC_TRACE
#define TRACE(...) fprintf(stderr, __VA_ARGS__)
#else
#define TRACE(...) ((void)0)
#endif


/* ROMs are read in place: they can live in (memory-mapped) flash. Only the file loaders allocate. */
static const uint8_t *kernel;      /* 256 KB */
static uint8_t *kernel_alloc;
static uint8_t  irom[IROM_SIZE];   /* 4 KB */
static const uint8_t *cart[2];     /* cartridge image as dumped, NULL if empty */
static uint32_t cart_size[2];      /* a power of two from 32 KB to 2 MB, or 0x1C0000 */
static uint8_t *cart_alloc[2];
static const uint8_t *bank_ptr[5]; /* resolved 8 KB window for each MMU bank (not saved) */
static const uint8_t *read_page[8]; /* plain-memory 8 KB pages for fast reads (NULL: I/O, internal ROM) */
static const uint8_t zero_block[0x2000];
/* What unmapped ROM reads return */
static const uint8_t ff_block[0x4000] = { [0 ... 0x3FFF] = 0xFF };
static int      bios_loaded;

#ifndef TGC_NO_FRAMEBUF
static uint8_t  framebuf[GC_SCREEN_W * GC_SCREEN_H];
#endif

/* input (not saved) */
static uint32_t buttons;
static int      stylus_x, stylus_y, stylus_down;

/* audio output (not saved) */
static int16_t  aring[AUDIO_RING];
static size_t   aring_w, aring_r;
/* Audio is mixed in fixed point (Q15: 32768 = full scale of the original floating-point mix),
   because the mix runs after every CPU instruction and embedded targets have no fast double FPU. */
static uint32_t sample_rate = 48000;
static uint32_t sample_acc;
static uint32_t sample_need;      /* cycles to the next output sample: ceil((cpu_clock - sample_acc) / sample_rate) */
static int64_t  mix_sum;
static uint32_t mix_cycles;
static int32_t  dc_x, dc_y;        /* DC blocker state; dc_y is Q15 << 8 */
static int16_t  lut_dac4[16][32];  /* wavetable channel output for (4-bit sample, 5-bit level) */
static int16_t  lut_noise[32];     /* noise channel amplitude for a 5-bit level */
static int      lut_ready;
static int      noise_enabled = 1;
static gc_stats_t ST;
static gc_serial_tx_fn serial_tx_cb;
static void *serial_tx_user;
#ifndef GC_SERIAL_RX_RING
#define GC_SERIAL_RX_RING 65536
#endif
#define SERIAL_RX_RING GC_SERIAL_RX_RING
static uint8_t  serial_rx[SERIAL_RX_RING];
static size_t   serial_rx_r, serial_rx_w;
static int vram_dirty;
static uint32_t cpu_clock = GC_DEFAULT_CPU_CLOCK;

static double refresh_override = 0;
static int timer_mode = 0;

/* Timer prescaler period in CPU cycles.
   Setting 0 (fCK/2) = 1 CPU cycle: confirmed by speech playback rate and by the real-hardware
   power-on-to-menu time (8.3 s measured; 7.8 s emulated).
   Settings 1-7 (/1024 .. /65536): the full divisor in CPU cycles. MAME halves these too, which makes
   game countdowns run 2x fast (MAME's own known issue); Quiz Wiz's 15 s question timer then lasts
   7.4 s. With the full divisor it lasts 14.7 s. */
static uint32_t timer_prescale(int sel)
{
    if (timer_mode == 1) return (uint32_t)(timer_limit[sel] >> 1);
    if (timer_mode == 2) return (uint32_t)timer_limit[sel];
    return sel == 0 ? 1u : (uint32_t)timer_limit[sel];
}   /* Hz; 0 = derive from LCD registers */

/* ------------------------------------------------------------------ */
uint32_t gc_crc32(const uint8_t *data, size_t len)
{
    static uint32_t table[256];
    static int init;
    if (!init) {
        for (uint32_t i = 0; i < 256; i++) {
            uint32_t c = i;
            for (int k = 0; k < 8; k++) c = (c & 1) ? 0xEDB88320u ^ (c >> 1) : c >> 1;
            table[i] = c;
        }
        init = 1;
    }
    uint32_t crc = 0xFFFFFFFFu;
    for (size_t i = 0; i < len; i++) crc = table[(crc ^ data[i]) & 0xFF] ^ (crc >> 8);
    return crc ^ 0xFFFFFFFFu;
}

/* Pointer to the window (8 or 16 KB, aligned) at offset 'off' of the cartridge's 2 MB address space.
   Smaller cartridges are mirrored through it, as in MAME; a 1.75 MB cartridge sits at 256 KB with
   nothing below it. */
static const uint8_t *cart_window(int slot, uint32_t off)
{
    const uint8_t *rom = cart[slot];
    if (!rom) return NULL;
    off &= 0x1FFFFFu;
    if (cart_size[slot] == 0x1c0000) return off < 0x40000 ? ff_block : rom + (off - 0x40000);
    return rom + (off & (cart_size[slot] - 1));
}

static void update_bank(int b)
{
    const uint8_t *p;
    if (M.bank_src[b] == 0) p = kernel ? kernel + (M.bank_off[b] & (KERNEL_SIZE - 1)) : NULL;
    else p = cart_window(M.bank_src[b] - 1, M.bank_off[b]);
    bank_ptr[b] = p ? p : ff_block;
    read_page[b] = bank_ptr[b];
}

static void update_banks(void)
{
    for (int b = 1; b <= 4; b++) update_bank(b);
    read_page[0] = NULL;                  /* registers, I/O RAM, internal ROM */
    read_page[5] = read_page[6] = zero_block;   /* VRAM reads return 0 */
    read_page[7] = M.xram;
}

/* ------------------------------------------------------------------ */
/* LCD timing (MAME: "preliminary, proper formula not yet understood") */
static void recompute_lcd_params(void)
{
    int h_timing = ((M.lch & 0x1f) + 1) * 200 / 4;
    int v_timing = (M.lcv & 0x1f);
    uint32_t cycles = (uint32_t)((h_timing + 200) * (v_timing + 160));
    if (refresh_override > 0) cycles = (uint32_t)(cpu_clock / refresh_override + 0.5);
    if (cycles < 20000) cycles = 20000;
    M.frame_cycles = cycles;
    if (M.frame_pos >= M.frame_cycles) M.frame_pos = M.frame_cycles - 1;
}

static void set_mmu(int mmu, uint8_t data)
{
    if (data >= 0x20) TRACE("PC=%04X MMU%d=%02X cart_sel=%d\n", sm8500_pc(), mmu, data, M.cart_sel);
    if (data < 0x20) {
        M.bank_src[mmu] = 0;
        M.bank_off[mmu] = (uint32_t)data << 13;
    } else if (M.cart_sel >= 0 && cart[M.cart_sel]) {
        M.bank_src[mmu] = (uint8_t)(1 + M.cart_sel);
        M.bank_off[mmu] = (uint32_t)data << 13;
    }
    update_bank(mmu);
}

/* ------------------------------------------------------------------ */
/* Input multiplexing */
static void handle_stylus_press(int column)
{
    uint16_t data = 0;
    if (stylus_down && stylus_x / 16 == column) {
        int row = stylus_y / 16;
        if (row >= 0 && row < 10) data = (uint16_t)(1 << row);
    }
    if (data) {
        uint16_t stylus_y_bits = data ^ 0x3ff;
        M.ram[R_P0] = (uint8_t)stylus_y_bits;
        M.ram[R_P1] = (uint8_t)((M.ram[R_P1] & 0xFC) | (stylus_y_bits >> 8));
    } else {
        M.ram[R_P0] = 0xFF;
        M.ram[R_P1] |= 3;
    }
}

static void handle_input_press(uint16_t mux)
{
    switch (mux) {
    case 0xFFFB: handle_stylus_press(0); break;
    case 0xFFF7: handle_stylus_press(1); break;
    case 0xFFEF: handle_stylus_press(2); break;
    case 0xFFDF: handle_stylus_press(3); break;
    case 0xFFBF: handle_stylus_press(4); break;
    case 0xFF7F: handle_stylus_press(5); break;
    case 0xFEFF: handle_stylus_press(6); break;
    case 0xFDFF: handle_stylus_press(7); break;
    case 0xFBFF: handle_stylus_press(8); break;
    case 0xF7FF: handle_stylus_press(9); break;
    case 0xEFFF: handle_stylus_press(10); break;
    case 0xDFFF: handle_stylus_press(11); break;
    case 0xBFFF: handle_stylus_press(12); break;
    case 0x7FFF: {  /* keys #1, active low */
        uint8_t in0 = (uint8_t)~(buttons & 0xFF);
        uint8_t in1 = (uint8_t)~(((buttons & GC_BTN_B) ? 1 : 0) | ((buttons & GC_BTN_C) ? 2 : 0));
        M.ram[R_P0] = in0;
        M.ram[R_P1] = (uint8_t)((M.ram[R_P1] & 0xFC) | (in1 & 3));
        break;
    }
    case 0xFFFF: {  /* keys #2: power, button D, stylus press */
        uint8_t in2 = (uint8_t)~(((buttons & GC_BTN_POWER) ? 1 : 0) | ((buttons & GC_BTN_D) ? 2 : 0) |
                                 (stylus_down ? 4 : 0));
        M.ram[R_P0] = (uint8_t)((M.ram[R_P0] & 0xFC) | (in2 & 3));
        M.ram[R_P1] = 0xFF;
        break;
    }
    }
}

static void pio_w(uint16_t offset, uint8_t data)
{
    if (offset == R_P3 && ((data ^ M.ram[R_P3]) & 0xc0)) TRACE("PC=%04X P3=%02X\n", sm8500_pc(), data);
    M.ram[offset] = data;
    switch (offset) {
    case R_P1:
    case R_P2:
        handle_input_press((uint16_t)(M.ram[R_P1] | (M.ram[R_P2] << 8)));
        break;
    case R_P3:
        /* bit 6 selects cartridge slot 0, bit 7 slot 1 */
        switch (data & 0xc0) {
        case 0x40: M.cart_sel = cart[0] ? 0 : -1; break;
        case 0x80: M.cart_sel = cart[1] ? 1 : -1; break;
        default:   M.cart_sel = -1; break;
        }
        break;
    }
}

/* ------------------------------------------------------------------ */
static void internal_w(uint16_t offset, uint8_t data)
{
    switch (offset) {
    case R_MMU0: break;  /* never used on the Game.com */
    case R_MMU1: set_mmu(1, data); break;
    case R_MMU2: set_mmu(2, data); break;
    case R_MMU3: set_mmu(3, data); break;
    case R_MMU4: set_mmu(4, data); break;

    case R_DMBR: data &= 0x7f; break;
    case R_TM0D: TRACE("PC=%04X TM0D=%02X\n", sm8500_pc(), data); M.timer[0].upcounter_max = data; data = 0; break;
    case R_TM0C:
        TRACE("PC=%04X TM0C=%02X\n", sm8500_pc(), data);
        M.timer[0].enabled = (data >> 7) & 1;
        M.timer[0].prescale_max = timer_prescale(data & 7);
        M.timer[0].prescale_count = 0;
        M.ram[R_TM0D] = 0;
        break;
    case R_TM1D: TRACE("PC=%04X TM1D=%02X\n", sm8500_pc(), data); M.timer[1].upcounter_max = data; data = 0; break;
    case R_TM1C:
        TRACE("PC=%04X TM1C=%02X\n", sm8500_pc(), data);
        M.timer[1].enabled = (data >> 7) & 1;
        M.timer[1].prescale_max = timer_prescale(data & 7);
        M.timer[1].prescale_count = 0;
        M.ram[R_TM1D] = 0;
        break;
    case R_CLKT:
        if (data & 0x80) {
            M.clk_enabled = 1;
            M.clk_count = 0;
            M.clk_period = (data & 0x40) ? cpu_clock * 60u : cpu_clock;
        } else {
            M.clk_enabled = 0;
            data &= 0xC0;
        }
        break;

    case R_LCDC:
        if ((data & 0x0F) != (M.ram[R_LCDC] & 0x0F)) TRACE("PC=%04X LCDC=%02X\n", sm8500_pc(), data);
        if ((data ^ M.ram[R_LCDC]) & 0x40) ST.page_flips++;
        M.lcdc = data; recompute_lcd_params(); break;
    case R_LCH:  TRACE("PC=%04X LCH=%02X\n", sm8500_pc(), data); M.lch = data;  recompute_lcd_params(); break;
    case R_LCV:  TRACE("PC=%04X LCV=%02X\n", sm8500_pc(), data); M.lcv = data;  recompute_lcd_params(); break;

    case R_URTT:
        M.ram[R_URTT] = data;
        if (M.ram[R_URTC] & URTC_TE) {
            M.tx_shift = data;
            M.tx_busy = 1;
            M.tx_count = 0;
            M.ram[R_URTS] &= (uint8_t)~URTS_TDRE;
        }
        return;
    case R_URTR: return;                      /* read-only */
    case R_URTS: return;                      /* read-only */
    case R_URTC:
        if (!(data & URTC_TE)) { M.tx_busy = 0; M.ram[R_URTS] |= URTS_TDRE; }
        if (!(data & URTC_RE)) { M.rx_busy = 0; M.ram[R_URTS] &= (uint8_t)~(URTS_RBSY | URTS_RDRF); }
        break;
    case R_SGC:   M.sgc = data; break;
    case R_SG0L:  M.sg0l = data; break;
    case R_SG1L:  M.sg1l = data; break;
    case R_SG2L:  M.sg2l = data; break;
    case R_SG0TH: M.sg0t = (uint16_t)((M.sg0t & 0x00FF) | (data << 8)); break;
    case R_SG0TL: M.sg0t = (uint16_t)((M.sg0t & 0xFF00) | data); break;
    case R_SG1TH: M.sg1t = (uint16_t)((M.sg1t & 0x00FF) | (data << 8)); break;
    case R_SG1TL: M.sg1t = (uint16_t)((M.sg1t & 0xFF00) | data); break;
    case R_SG2TH: M.sg2t = (uint16_t)((M.sg2t & 0x00FF) | (data << 8)); break;
    case R_SG2TL: M.sg2t = (uint16_t)((M.sg2t & 0xFF00) | data); break;
    case R_SGDA:
        M.sgda = data;
        if ((M.sgc & 0x8f) == 0x88) { M.dac8 = data; ST.dac_writes++; TRACE("DAC %02X\n", data); }
        break;
    default:
        if (offset >= R_SG0W0 && offset < R_SG0W0 + 16) M.sgw[0][offset - R_SG0W0] = data;
        else if (offset >= R_SG1W0 && offset < R_SG1W0 + 16) M.sgw[1][offset - R_SG1W0] = data;
        break;
    }
    M.ram[offset] = data;
}

/* ------------------------------------------------------------------ */
/* Bus */
/* The blitter registers when a blit starts */
typedef struct {
    uint8_t dmc, dmdx, dmdy, dmx1, dmy1, dmx2, dmy2, dmpl, lch, dmvp, dmbr;
    int8_t cart_sel;
} dma_regs_t;

#define BLIT_CHAIN_MAX 16
#define BLIT_OUTSIDE_MAX 256
typedef struct { dma_regs_t op[BLIT_CHAIN_MAX]; int n; uint32_t rect; } blit_chain_t;
/* A chain that was run: the page past the rectangle before it ran, and the page it gave */
typedef struct {
    blit_chain_t chain;
    uint8_t outside[BLIT_OUTSIDE_MAX];
    uint8_t result[0x2000];
} blit_result_t;
#define BLIT_RESULTS 2
static blit_chain_t  blit_pending[2];                /* recorded, not run yet (n = 0: none) */
static blit_result_t blit_results[2][BLIT_RESULTS];  /* per page; chain.n = 0: free */
static int8_t        blit_current[2] = { -1, -1 };    /* the result the page holds now (-1: unknown) */
static uint8_t       blit_victim[2];
static int deferred_blits = 1;
static void vram_page_touch(int p);
static void vram_page_need(int p);
static void vram_need_all(void);
static void vram_lazy_reset(void);

/* Picture shown by the LCD. Some games draw straight into the page on screen, as fast as they can:
   Fighters MegaMix's intro wipes four bands of 19 lines (0, 116, 135, 141) and draws the fighter
   again about 8 times per LCD frame. The page at the end of a frame is then often caught between
   the wipe and the drawing: bands of the picture missing (the fighters' legs), white lines in 1:1.
   The real LCD's slow response never shows those instants. So when drawing into the page on screen
   starts again after a pause (DRAW_GAP cycles), the finished picture is kept, and it is the one
   shown while the game is in the middle of drawing; once the game has stopped drawing for
   DRAW_GAP cycles the page itself is shown. */
#define DRAW_GAP 3000u
static uint8_t        shown_buf[0x2000];
static const uint8_t *shown_pic;        /* NULL: none */
static int            shown_page_of_pic = -1;
static uint32_t       shown_frame;      /* ST.frames when kept */
static uint64_t       last_draw[2];     /* ST.cycles of the last write to each page */
static void draw_event(int p);

static uint8_t bus_read(uint16_t a)
{
    if (a < 0x0400) {
        /* registers that the timers and the UART change: bring them up to date first */
        if (pending && (a == R_TM0D || a == R_TM1D || a == R_CLKT || a == R_URTR || a == R_URTS)) flush_pending();
        if (a == R_URTR) { TRACE("RD URTR=%02X PC=%04X f=%u\n", M.ram[R_URTR], sm8500_pc(), ST.frames); M.ram[R_URTS] &= (uint8_t)~URTS_RDRF; return M.ram[R_URTR]; }
        if (a == R_URTS) { TRACE("RD URTS PC=%04X\n", sm8500_pc()); uint8_t v = M.ram[R_URTS]; M.ram[R_URTS] &= (uint8_t)~(URTS_OR | URTS_FE | URTS_PE); return v; }
#ifdef TGC_TRACE
        if (a >= 0x10 && a < 0x80 && getenv("TGC_TRACE_IO") && ST.frames >= (uint32_t)atoi(getenv("TGC_TRACE_IO")))
            fprintf(stderr, "IO %02X=%02X PC=%04X\n", a, M.ram[a], sm8500_pc());
#endif
        return M.ram[a];
    }
    if (a < 0x1000) return 0;
    if (a < 0x2000) return irom[a - 0x1000];
    if (a < 0xA000) {
        int b = a >> 13;  /* 1..4 */
        return bank_ptr[b][a & 0x1FFF];
    }
    if (a < 0xE000) return 0;  /* VRAM is write-only; Lost World relies on reads returning 0 */
    return M.xram[a - 0xE000];
}

#ifdef TGC_DIRECT_BUS
__attribute__((always_inline)) static inline
#else
static
#endif
void bus_write(uint16_t a, uint8_t d)
{
    if (a >= 0x80 && a < 0x0400) { M.ram[a] = d; return; }   /* internal RAM: no side effects */
    if (a < 0x0400) {
        /* peripheral registers (MMU, UART, LCD, DMA, sound, timers): catch the peripherals up first */
        if (a >= 0x20 && a < 0x80) {
            uint8_t k = io_write_class(a);
            if (k) { if (pending) flush_pending(); if (k == 2) events_dirty = 1; }
        } else if (a == R_IR0 || a == R_IR1) {
            /* clearing a latched request: timer matches up to now still find it set */
            if (pending) flush_pending();
            events_dirty = 1;
        }
        if (a >= R_P0 && a <= R_P3) pio_w(a, d);
        else if (a >= 0x20 && a < 0x80) internal_w(a, d);
        else M.ram[a] = d;
        return;
    }
    if (a >= 0xA000 && a < 0xE000) {
        int p = (a >= 0xC000);
        draw_event(p);
        if (blit_pending[p].n | (blit_current[p] >= 0)) vram_page_touch(p);
        M.vram[a - 0xA000] = d; vram_dirty = 1; return;
    }
    if (a >= 0xE000) { M.xram[a - 0xE000] = d; return; }
}

/* ------------------------------------------------------------------ */
/* Blitter DMA. Runs while the CPU is halted. */
/* 16 pixels (4 bytes) at once: the palette applied to every 2-bit pixel, and the mask of the
   non-zero (opaque) ones. c[k] is palette entry k repeated over the word. */
static inline uint32_t swar_blend(uint32_t w, uint32_t d, uint32_t c1, uint32_t c2, uint32_t c3)
{
    /* transparent: pixel 0 keeps the destination, pixels 1-3 get their palette entry */
    const uint32_t L = 0x55555555u;
    uint32_t lo = w & L, hi = (w >> 1) & L;
    uint32_t p1 = lo & ~hi, p2 = hi & ~lo, p3 = lo & hi;
    uint32_t m = (lo | hi) * 3u;
    uint32_t r = ((p1 * 3u) & c1) | ((p2 * 3u) & c2) | ((p3 * 3u) & c3);
    return (d & ~m) | r;
}

static void blit_run(const dma_regs_t *r)
{
    uint8_t dmc = r->dmc;

    int overwrite = dmc & 1;
    int mode = dmc & 0x06;
    int adjust_x = (dmc & 0x08) ? -1 : 1;
    int decrement_y = (dmc & 0x10) ? 1 : 0;

    uint8_t block_w = r->dmdx, block_h = r->dmdy;
    uint8_t sx = r->dmx1, sy = r->dmy1;
    uint8_t dx = r->dmx2, dy = r->dmy2;
    uint8_t pal = r->dmpl;
    uint16_t src_w = (r->lch & 0x20) ? 50 : 40;
    uint16_t dst_w = src_w;
    uint16_t src_mask = 0x1FFF, dst_mask = 0x1FFF;
    const uint8_t *src = &M.vram[(r->dmvp & 1) ? 0x2000 : 0];
    uint8_t *dst = &M.vram[(r->dmvp & 2) ? 0x2000 : 0];

    switch (mode) {
    case 0x00: break;  /* VRAM -> VRAM */
    case 0x02:         /* ROM -> VRAM */
        src_w = 64;
        src_mask = 0x3FFF;
        if (r->dmbr < 16) src = kernel + ((uint32_t)r->dmbr << 14);
        else if (r->cart_sel >= 0 && cart[r->cart_sel]) src = cart_window(r->cart_sel, (uint32_t)r->dmbr << 14);
        break;
    case 0x04:         /* extended RAM -> VRAM */
        src_w = 64;
        src = M.xram;
        break;
    case 0x06:         /* VRAM -> extended RAM */
        dst_w = 64;
        dst = M.xram;
        break;
    }

    /* Pixel by pixel, in the same order as the hardware (source and destination can overlap).
       Offsets are kept in 32 bits and masked on access, which gives the same addresses as the
       16-bit wrap-around arithmetic of the original loop, since both masks are 2^n - 1.

       Fast path: without mirroring, whole destination bytes (4 pixels) are written at once. That is
       exactly what the pixel loop does when each destination byte takes its 4 pixels from one source
       byte (source and destination aligned alike), even if they overlap: the 4 pixels of a byte never
       read a pixel written earlier in the same byte, and bytes are still done in order. When the
       alignments differ, a destination byte takes pixels from two source bytes, so that is only done
       when source and destination cannot overlap (different buffers or different VRAM pages). */
    const uint8_t pv[4] = { (uint8_t)(pal & 3), (uint8_t)((pal >> 2) & 3),
                            (uint8_t)((pal >> 4) & 3), (uint8_t)((pal >> 6) & 3) };
    uint8_t remap[16];                         /* palette applied to 2 pixels (a nibble) */
    for (int n = 0; n < 16; n++) remap[n] = (uint8_t)((pv[n >> 2] << 2) | pv[n & 3]);
    static const uint8_t nz[16] = {            /* 11 for every non-zero (opaque) pixel of a nibble */
        0x0, 0x3, 0x3, 0x3, 0xC, 0xF, 0xF, 0xF, 0xC, 0xF, 0xF, 0xF, 0xC, 0xF, 0xF, 0xF };
    const int same_buffer = (mode == 0x00) && ((r->dmvp & 1) == ((r->dmvp >> 1) & 1));
    const int aligned = (sx & 3) == (dx & 3);
    const int fast = adjust_x == 1 && (aligned || !same_buffer);
    /* For big blits, palette and opaque mask for a whole byte (4 pixels) at once */
    static uint8_t nz8[256];
    static int nz8_ready;
    /* palette tables of the last 4 palettes used (games often alternate between two) */
    static uint8_t remap8_cache[4][256], remap8_pal[4], remap8_valid[4], remap8_next;
    const uint8_t *remap8 = remap8_cache[0];
    const int full_lut = fast && (block_w + 1) * (block_h + 1) >= 512;
    const int fill = pv[0] == pv[1] && pv[1] == pv[2] && pv[2] == pv[3];
    const uint8_t fill_byte = (uint8_t)(pv[0] * 0x55);
    if (full_lut) {
        if (!nz8_ready) {
            for (int v = 0; v < 256; v++) nz8[v] = (uint8_t)((nz[v >> 4] << 4) | nz[v & 15]);
            nz8_ready = 1;
        }
        int k = 0;
        while (k < 4 && !(remap8_valid[k] && remap8_pal[k] == pal)) k++;
        if (k == 4) {
            k = remap8_next; remap8_next = (uint8_t)((remap8_next + 1) & 3);
            uint8_t *t = remap8_cache[k];
            for (int v = 0; v < 256; v++) t[v] = (uint8_t)((remap[v >> 4] << 4) | remap[v & 15]);
            remap8_pal[k] = pal; remap8_valid[k] = 1;
        }
        remap8 = remap8_cache[k];
    }

    uint32_t src_line = (uint32_t)(src_w * sy + (sx >> 2));
    uint32_t dst_line = (uint32_t)(dst_w * dy + (dx >> 2));
    const int bw = block_w;
    for (int y = 0; y <= block_h; y++) {
        uint32_t sc = src_line, dc = dst_line;
        int sxc = sx & 3, dxc = dx & 3;
        int x = 0;
#define DMA_PIXEL() do { \
            unsigned px_ = (src[sc & src_mask] >> ((3 - sxc) << 1)) & 3; \
            if (overwrite || px_) { \
                uint8_t *d_ = &dst[dc & dst_mask]; \
                unsigned sh_ = (unsigned)(3 - dxc) << 1; \
                *d_ = (uint8_t)((*d_ & ~(3u << sh_)) | ((unsigned)pv[px_] << sh_)); \
            } \
            sxc += adjust_x; \
            if (sxc & 4) { sc += (uint32_t)adjust_x; sxc &= 3; } \
            if (++dxc == 4) { dc++; dxc = 0; } \
        } while (0)
        if (fast) {
            /* leading pixels up to a destination byte boundary */
            while (x <= bw && dxc != 0) { DMA_PIXEL(); x++; }
            int nbytes = (bw - x + 1) >> 2;
            if (nbytes > 0 && full_lut) {
                /* whole-byte tables: palette per byte, and opaque mask per byte */
                const unsigned o = (unsigned)sxc;
                const uint32_t s0 = sc & src_mask, d0 = dc & dst_mask;
                if (s0 + (uint32_t)nbytes + (o ? 1u : 0u) <= src_mask + 1u && d0 + (uint32_t)nbytes <= dst_mask + 1u) {
                    /* the row does not wrap around either buffer: plain pointers, same order */
                    const uint8_t *sp = src + s0;
                    uint8_t *dp = dst + d0;
                    if (overwrite && fill) {
                        /* every pixel gets the same shade, whatever the source: a fill */
                        memset(dp, fill_byte, (size_t)nbytes);
                    } else if (o == 0) {
                        if (overwrite && pal == 0xE4 &&
                            !(sp < dp && sp + nbytes > dp))
                            /* identity palette: a plain copy. Byte by byte forward, as the
                               hardware does, equals memmove unless the destination starts
                               inside the source (then the loop below repeats bytes, as it should) */
                            memmove(dp, sp, (size_t)nbytes);
                        else {
                            int i = 0;
                            if (!overwrite && (sp + nbytes <= dp || dp + nbytes <= sp)) {
                                /* transparent, no overlap: 4 bytes (16 pixels) at a time */
                                const uint32_t c1 = pv[1] * 0x55555555u, c2 = pv[2] * 0x55555555u,
                                               c3 = pv[3] * 0x55555555u;
                                const int nw = nbytes & ~3;
                                for (; i < nw; i += 4) {
                                    uint32_t w, d;
                                    memcpy(&w, sp + i, 4);
                                    if (!w) continue;   /* all transparent */
                                    memcpy(&d, dp + i, 4);
                                    d = swar_blend(w, d, c1, c2, c3);
                                    memcpy(dp + i, &d, 4);
                                }
                            }
                            if (overwrite) for (; i < nbytes; i++) dp[i] = remap8[sp[i]];
                            else for (; i < nbytes; i++) {
                                unsigned sb = sp[i];
                                if (sb) { uint8_t m = nz8[sb]; dp[i] = (uint8_t)((dp[i] & ~m) | (remap8[sb] & m)); }
                            }
                        }
                    } else {
                        /* different buffers (see 'fast') */
                        const unsigned sh = 8 - 2 * o;
                        unsigned prev = sp[0];
                        for (int i = 0; i < nbytes; i++) {
                            unsigned next = sp[i + 1];
                            unsigned sb = ((prev << 8) | next) >> sh & 0xFF;
                            prev = next;
                            if (overwrite) dp[i] = remap8[sb];
                            else if (sb) { uint8_t m = nz8[sb]; dp[i] = (uint8_t)((dp[i] & ~m) | (remap8[sb] & m)); }
                        }
                    }
                    sc += (uint32_t)nbytes; dc += (uint32_t)nbytes;
                } else if (o == 0 && overwrite) {
                    for (int i = 0; i < nbytes; i++) { dst[dc & dst_mask] = remap8[src[sc & src_mask]]; sc++; dc++; }
                } else if (o == 0) {
                    for (int i = 0; i < nbytes; i++) {
                        unsigned sb = src[sc & src_mask];
                        uint8_t *d = &dst[dc & dst_mask];
                        uint8_t m = nz8[sb];
                        *d = (uint8_t)((*d & ~m) | (remap8[sb] & m));
                        sc++; dc++;
                    }
                } else {
                    const unsigned sh = 8 - 2 * o;
                    unsigned prev = src[sc & src_mask];
                    for (int i = 0; i < nbytes; i++) {
                        unsigned next = src[(sc + 1) & src_mask];
                        unsigned sb = ((prev << 8) | next) >> sh & 0xFF;
                        prev = next;
                        uint8_t *d = &dst[dc & dst_mask];
                        if (overwrite) *d = remap8[sb];
                        else { uint8_t m = nz8[sb]; *d = (uint8_t)((*d & ~m) | (remap8[sb] & m)); }
                        sc++; dc++;
                    }
                }
                x += nbytes * 4;
            } else if (nbytes > 0) {
                /* here dxc == 0; sxc is the source pixel offset */
                const unsigned o = (unsigned)sxc;
                for (int i = 0; i < nbytes; i++) {
                    unsigned sb;
                    if (o == 0) sb = src[sc & src_mask];
                    else sb = (unsigned)(((src[sc & src_mask] << 8) | src[(sc + 1) & src_mask]) >> (8 - 2 * o)) & 0xFF;
                    uint8_t out = (uint8_t)((remap[sb >> 4] << 4) | remap[sb & 15]);
                    uint8_t *d = &dst[dc & dst_mask];
                    if (overwrite) *d = out;
                    else {
                        uint8_t m = (uint8_t)((nz[sb >> 4] << 4) | nz[sb & 15]);
                        *d = (uint8_t)((*d & ~m) | (out & m));
                    }
                    sc++; dc++;
                }
                x += nbytes * 4;
            }
        }
        for (; x <= bw; x++) DMA_PIXEL();
#undef DMA_PIXEL
        if (decrement_y) src_line -= src_w;
        else             src_line += src_w;
        dst_line += dst_w;
    }
}

/* ------------------------------------------------------------------ */
/* Deferred blits. VRAM is write-only for the CPU: what is drawn there only matters when it is
   shown, saved, read by another blit or written by the CPU. Some games redraw the same screen
   many times per frame (Fighters MegaMix fills both pages and draws the same full-screen text 40
   times a frame). So a blit that overwrites a whole screen rectangle from the top of the page
   with one shade or from ROM, and the blits from ROM or from the same page that follow it, are
   only recorded. When the page is needed, the recorded chain is run (or its result reused, see
   vram_page_need). ROM never changes, so the same chain always gives the same result. */

static int blit_chain_equal(const blit_chain_t *a, const blit_chain_t *b)
{
    return a->n == b->n && a->rect == b->rect && !memcmp(a->op, b->op, (size_t)a->n * sizeof(a->op[0]));
}

/* The chain starts by filling the rectangle, so what it gives only depends on the rest of the page
   (and on ROM, which never changes). A chain already run from the same rest of the page gives the
   same page: it is copied (or kept, when the page holds it already) instead of being run again. */
static void vram_page_need(int p)
{
    blit_chain_t *c = &blit_pending[p];
    if (!c->n) return;
    uint8_t *page = &M.vram[p ? 0x2000 : 0];
    const uint32_t out = 0x2000 - c->rect;
    int hit = -1;
    for (int k = 0; k < BLIT_RESULTS; k++) {
        blit_result_t *e = &blit_results[p][k];
        if (blit_chain_equal(c, &e->chain) && !memcmp(page + c->rect, e->outside, out)) { hit = k; break; }
    }
    if (hit >= 0) {
        if (blit_current[p] != hit) memcpy(page, blit_results[p][hit].result, 0x2000);
    } else {
        hit = blit_victim[p];
        blit_victim[p] = (uint8_t)((hit + 1) % BLIT_RESULTS);
        blit_result_t *e = &blit_results[p][hit];
        memcpy(e->outside, page + c->rect, out);
        for (int i = 0; i < c->n; i++) blit_run(&c->op[i]);
        e->chain = *c;
        memcpy(e->result, page, 0x2000);
    }
    blit_current[p] = (int8_t)hit;
    c->n = 0;
}

/* the page is about to be changed by something other than a recorded chain */
static void vram_page_touch(int p)
{
    vram_page_need(p);
    blit_current[p] = -1;
}

static void vram_need_all(void) { vram_page_need(0); vram_page_need(1); }

static void draw_event(int p)
{
    if (p != ((M.ram[R_LCDC] & 0x40) ? 1 : 0)) return;   /* page not on screen */
    uint64_t now = ST.cycles;
    if (now - last_draw[p] >= DRAW_GAP) {
        /* the game starts drawing again: what the page holds is its finished picture */
        vram_page_need(p);
        memcpy(shown_buf, &M.vram[p ? 0x2000 : 0], 0x2000);
        shown_pic = shown_buf;
        shown_page_of_pic = p;
        shown_frame = ST.frames;
    }
    last_draw[p] = now;
}

/* the page to show (see DRAW_GAP) */
static const uint8_t *display_page(void)
{
    int p = (M.ram[R_LCDC] & 0x40) ? 1 : 0;
    if (shown_pic && shown_page_of_pic == p && ST.frames - shown_frame <= 2 &&
        ST.cycles - last_draw[p] < DRAW_GAP)
        return shown_pic;
    vram_page_need(p);
    return &M.vram[p ? 0x2000 : 0];
}

static void vram_lazy_reset(void)
{
    shown_pic = NULL; shown_page_of_pic = -1;
    last_draw[0] = last_draw[1] = 0;
    for (int p = 0; p < 2; p++) {
        blit_pending[p].n = 0;
        blit_current[p] = -1;
        for (int k = 0; k < BLIT_RESULTS; k++) blit_results[p][k].chain.n = 0;
    }
}

static void handle_dma(void)
{
    if (!(M.ram[R_DMC] & 0x80)) return;
    dma_regs_t r;
    memset(&r, 0, sizeof(r));
    r.dmc = M.ram[R_DMC]; r.dmdx = M.ram[R_DMDX]; r.dmdy = M.ram[R_DMDY];
    r.dmx1 = M.ram[R_DMX1]; r.dmy1 = M.ram[R_DMY1]; r.dmx2 = M.ram[R_DMX2]; r.dmy2 = M.ram[R_DMY2];
    r.dmpl = M.ram[R_DMPL]; r.lch = M.ram[R_LCH]; r.dmvp = M.ram[R_DMVP]; r.dmbr = M.ram[R_DMBR];
    r.cart_sel = M.cart_sel;

    const int mode = r.dmc & 0x06;
    const int dp = (r.dmvp & 2) ? 1 : 0;   /* destination VRAM page (modes 0, 2, 4) */
    const uint32_t w = (r.lch & 0x20) ? 50 : 40;
    const uint8_t pal = r.dmpl;
    const int overwrite = r.dmc & 1;
    const int fill = ((pal ^ (pal >> 2)) & 0x3F) == 0 && ((pal ^ (pal >> 4)) & 0x0F) == 0;
    int recorded = 0;
    if (mode != 0x06) draw_event(dp);
    if (deferred_blits && mode != 0x06) {
        /* a whole rectangle from the top of the page, one shade whatever the source */
        const uint32_t rect = (uint32_t)(r.dmdy + 1) * w;
        /* ROM source: the kernel, or a cartridge that is there (else the blitter reads VRAM) */
        const int from_rom = mode == 0x02 && (r.dmbr < 16 || (r.cart_sel >= 0 && cart[r.cart_sel]));
        if (overwrite && (fill || from_rom) && r.dmx2 == 0 && r.dmy2 == 0 && (uint32_t)r.dmdx + 1 == 4 * w &&
            rect <= 0x2000 && rect >= 0x2000 - BLIT_OUTSIDE_MAX) {
            /* the chain recorded so far first (it may have written past the rectangle); when it
               is the chain that made the page, that is only a comparison */
            vram_page_need(dp);
            blit_chain_t *c = &blit_pending[dp];
            c->n = 1; c->rect = rect; c->op[0] = r;
            recorded = 1;
        } else if (blit_pending[dp].n && blit_pending[dp].n < BLIT_CHAIN_MAX &&
                   (from_rom || (mode == 0x00 && (r.dmvp & 1) == dp))) {
            /* from ROM, or from the same page: depends only on the page and ROM */
            blit_chain_t *c = &blit_pending[dp];
            c->op[c->n++] = r;
            recorded = 1;
        }
    }
    if (!recorded) {
        if (mode == 0x00) vram_page_need((r.dmvp & 1) ? 1 : 0);   /* VRAM source */
        if (mode == 0x06) vram_page_need((r.dmvp & 1) ? 1 : 0);   /* VRAM -> extended RAM */
        else vram_page_touch(dp);
        blit_run(&r);
    }

    M.ram[R_DMC] &= 0x7f;
    ST.dma_ops++;
    vram_dirty = 1;
    sm8500_set_irq(SM8500_DMA_INT, 1);
}

/* ------------------------------------------------------------------ */
/* CPU cycles per serial character (start + 8 data + optional parity + stop bits).
   Baud clock = timer 0 / 32 (SM8521 datasheet), where the timer period is (TM0D + 1) prescaler ticks.
   Check: the Internet cartridge's "9600 baud" setting programs TM0C=80h (prescaler = 1 CPU cycle) and
   TM0D=0Fh, giving 16 x 32 = 512 cycles per bit = exactly 9600 baud at 4.9152 MHz.
   Falls back to 9600 baud when timer 0 is stopped. */
static uint32_t uart_char_cycles(void)
{
    uint8_t c = M.ram[R_URTC];
    int bits = 1 + 8 + ((c & 0x04) ? 0 : 1) + ((c & 0x01) ? 2 : 1);
    uint32_t bit_cycles;
    if (M.timer[0].enabled && M.timer[0].prescale_max)
        bit_cycles = M.timer[0].prescale_max * ((uint32_t)M.timer[0].upcounter_max + 1u) * 32u;
    else
        bit_cycles = cpu_clock / 9600;
    if (bit_cycles < 8) bit_cycles = 8;
    return bit_cycles * (uint32_t)bits;
}

static void update_uart(int cycles)
{
    if (M.tx_busy) {
        M.tx_count += (uint32_t)cycles;
        if (M.tx_count >= uart_char_cycles()) {
            M.tx_busy = 0;
            M.ram[R_URTS] |= URTS_TDRE;
            if (serial_tx_cb) serial_tx_cb(M.tx_shift, serial_tx_user);
            sm8500_set_irq(SM8500_UART_INT, 1);
        }
    }
    if (M.ram[R_URTC] & URTC_RE) {
        if (!M.rx_busy && serial_rx_r != serial_rx_w) {
            M.rx_data = serial_rx[serial_rx_r];
            serial_rx_r = (serial_rx_r + 1) % SERIAL_RX_RING;
            M.rx_busy = 1;
            M.rx_count = 0;
            M.ram[R_URTS] |= URTS_RBSY;
        }
        if (M.rx_busy) {
            M.rx_count += (uint32_t)cycles;
            if (M.rx_count >= uart_char_cycles()) {
                M.rx_busy = 0;
                M.ram[R_URTS] &= (uint8_t)~URTS_RBSY;
                if (M.ram[R_URTS] & URTS_RDRF) M.ram[R_URTS] |= URTS_OR;
                M.ram[R_URTR] = M.rx_data;
                TRACE("UART deliver %02X%s f=%u\n", M.rx_data, (M.ram[R_URTS] & URTS_OR) ? " OVERRUN" : "", ST.frames);
                M.ram[R_URTS] |= URTS_RDRF;
                sm8500_set_irq(SM8500_UART_INT, 1);
            }
        }
    }
}

static void update_timers(int cycles)
{
    for (int t = 0; t < 2; t++) {
        gc_timer_t *tm = &M.timer[t];
        if (!tm->enabled || tm->prescale_max == 0) continue;
        uint8_t reg = t ? R_TM1D : R_TM0D;
        tm->prescale_count += (uint32_t)cycles;
        if (tm->prescale_count < tm->prescale_max) continue;
        /* Many increments at once (fast prescaler, or a long stretch of cycles): count them in one go.
           Same result as the loop below: the counter runs 0..max-1 and every wrap requests the
           interrupt again, which leaves the same state as requesting it once. */
        uint32_t incs = tm->prescale_count / tm->prescale_max;
        uint8_t v = M.ram[reg], max = tm->upcounter_max;
        if (incs > 4 && max > 0 && v < max) {
            tm->prescale_count -= incs * tm->prescale_max;
            uint32_t to_wrap = (uint32_t)(max - v);
            if (incs < to_wrap) { M.ram[reg] = (uint8_t)(v + incs); continue; }
            uint32_t after = incs - to_wrap;
            uint32_t wraps = 1 + after / max;
            M.ram[reg] = (uint8_t)(after % max);
            if (t == 1) ST.tim1_matches += wraps;
            if (t == 0) { sm8500_set_irq(SM8500_TIM0_INT, 1); ST.tim0_irqs += wraps; }
            else        { sm8500_set_irq(SM8500_TIM1_INT, 1); ST.tim1_irqs += wraps; }
            continue;
        }
        while (tm->prescale_count >= tm->prescale_max) {
            tm->prescale_count -= tm->prescale_max;
            M.ram[reg]++;
            if (M.ram[reg] >= tm->upcounter_max) {
                M.ram[reg] = 0;
                if (t == 1) { ST.tim1_matches++; }
                /* the request latches in IR0/IR1; the CPU accepts it when it can */
                if (t == 0) { sm8500_set_irq(SM8500_TIM0_INT, 1); ST.tim0_irqs++; }
                else        { sm8500_set_irq(SM8500_TIM1_INT, 1); ST.tim1_irqs++; }
            }
        }
    }

    if (M.clk_enabled) {
        M.clk_count += (uint32_t)cycles;
        if (M.clk_count >= M.clk_period) {
            M.clk_count -= M.clk_period;
            uint8_t v = (uint8_t)(M.ram[R_CLKT] + 1);
            M.ram[R_CLKT] = (uint8_t)((M.ram[R_CLKT] & 0xC0) | (v & 0x3f));
            sm8500_set_irq(SM8500_CK_INT, 1);
            ST.clk_irqs++;
        }
    }
}

/* ------------------------------------------------------------------ */
/* Sound: two 4-bit wavetable channels, a noise channel and an 8-bit DAC */
static void sound_tick_channel(int ch)
{
#ifdef TGC_WHIST
    { extern unsigned tickc[4]; tickc[ch + ((M.snd_cnt[ch] > 0x1f && (M.sgc & (ch ? 0x82 : 0x81)) != (ch ? 0x82 : 0x81)) ? 2 : 0)]++; }
#endif
    uint16_t period_reg = ch ? M.sg1t : M.sg0t;
    uint8_t enable_mask = ch ? 0x82 : 0x81;
    if (M.snd_cnt[ch] > 0x1f) {
        if (period_reg > 0) {
            M.snd_period[ch] = (uint32_t)period_reg * 2u;  /* sound generator ticks at CPU clock / 2 */
            if ((M.sgc & enable_mask) == enable_mask) M.snd_cnt[ch] = 0;
        }
    }
    if (M.snd_cnt[ch] < 0x20) {
        uint8_t c = M.snd_cnt[ch];
        M.dac4[ch] = (uint8_t)((M.sgw[ch][c >> 1] >> ((c & 1) * 4)) & 0xF);
        M.snd_cnt[ch]++;
    }
}

static void sound_init_luts(void)
{
    /* Same formulas as the original floating-point mix, scaled to Q15 and rounded */
    for (int d = 0; d < 16; d++)
        for (int l = 0; l < 32; l++) {
            double v = ((double)d - 7.5) / 7.5 * (l / 31.0) * 0.25 * 32768.0;
            lut_dac4[d][l] = (int16_t)(v < 0 ? v - 0.5 : v + 0.5);
        }
    for (int l = 0; l < 32; l++) lut_noise[l] = (int16_t)((l / 31.0) * 0.15 * 32768.0 + 0.5);
    lut_ready = 1;
}

static inline int32_t sound_mix(void)
{
    int32_t out = ((int32_t)M.dac8 - 128) * 128;          /* (dac8 - 128) / 128 * 0.5 */
    out += lut_dac4[M.dac4[0] & 15][M.sg0l & 0x1f];
    out += lut_dac4[M.dac4[1] & 15][M.sg1l & 0x1f];
    if (noise_enabled && (M.sgc & 0x84) == 0x84 && M.sg2t > 0)
        out += (M.lfsr & 1) ? lut_noise[M.sg2l & 0x1f] : -lut_noise[M.sg2l & 0x1f];
    return out;
}

/* A generator that has finished its waveform and is not enabled: its ticks only reload the period,
   so they leave the output unchanged (and stay that way until SGC is written, which catches up first) */
static inline int sound_channel_idle(int ch)
{
    uint8_t mask = ch ? 0x82 : 0x81;
    return M.snd_cnt[ch] > 0x1f && (M.sgc & mask) != mask;
}

static void update_sound(int cycles)
{
    /* The generators, the noise and the output samples are advanced together in time order: the
       mix changes exactly at each generator or noise tick, and each output sample averages the
       mix over its own cycles. So any number of cycles can be done in one call (the peripherals
       are updated lazily), and ticks need not be events. The generator and noise state comes out
       the same as when advancing instruction by instruction. Ticks that cannot change the output
       (an idle generator, the noise when it is not mixed) do not split the averaging, and are
       caught up in bulk. */
    uint32_t n = (uint32_t)cycles;
    /* the registers do not change during this call (writes to them catch up first) */
    const uint32_t noise_period = M.sg2t > 0 ? (uint32_t)M.sg2t * 2u : 0;
    const int noise_heard = noise_period && noise_enabled && (M.sgc & 0x84) == 0x84;
    for (;;) {
        /* ticks that are due */
        for (int ch = 0; ch < 2; ch++)
            if (M.snd_period[ch] && M.snd_acc[ch] >= M.snd_period[ch]) {
                do {
                    M.snd_acc[ch] -= M.snd_period[ch];
                    sound_tick_channel(ch);
                    /* idle: every further tick only sets the same period again */
                    if (sound_channel_idle(ch) && M.snd_period[ch]) { M.snd_acc[ch] %= M.snd_period[ch]; break; }
                } while (M.snd_period[ch] && M.snd_acc[ch] >= M.snd_period[ch]);
            }
        /* SG2 noise: undocumented, MAME leaves it silent. Simple 15-bit LFSR guess. */
        if (noise_period) {
            while (M.noise_acc >= noise_period) {
                M.noise_acc -= noise_period;
                uint16_t bit = (uint16_t)((M.lfsr ^ (M.lfsr >> 1)) & 1);
                M.lfsr = (uint16_t)((M.lfsr >> 1) | (bit << 14));
            }
        }
        if (!n) break;

        /* cycles until the next tick that changes the output, or the next output sample */
        uint32_t seg = n;
        if (sample_need < seg) seg = sample_need;
        for (int ch = 0; ch < 2; ch++)
            if (M.snd_period[ch] && !sound_channel_idle(ch) && M.snd_period[ch] - M.snd_acc[ch] < seg)
                seg = M.snd_period[ch] - M.snd_acc[ch];
        if (noise_heard && noise_period - M.noise_acc < seg) seg = noise_period - M.noise_acc;

        const int32_t m = sound_mix();
        mix_sum += (int64_t)m * seg;
        mix_cycles += seg;
        sample_acc += seg * sample_rate;
        sample_need -= seg;
        M.snd_acc[0] += seg;
        M.snd_acc[1] += seg;
        if (noise_period) M.noise_acc += seg;
        n -= seg;

        if (!sample_need) {
            sample_acc -= cpu_clock;
            sample_need = (cpu_clock - sample_acc + sample_rate - 1) / sample_rate;
            int32_t v = 0;
            if (mix_cycles) {
                /* 32-bit division when it fits (a 64-bit one is a library call on the Game & Watch) */
                if (mix_sum >= INT32_MIN && mix_sum <= INT32_MAX) v = (int32_t)mix_sum / (int32_t)mix_cycles;
                else v = (int32_t)(mix_sum / (int32_t)mix_cycles);
            }
            mix_sum = 0; mix_cycles = 0;
            /* DC blocker: y = x - x[-1] + 0.995 * y[-1], with y kept at 8 extra bits of precision */
            dc_y = ((v - dc_x) << 8) + (int32_t)(((int64_t)dc_y * 32604) >> 15);
            dc_x = v;
            int32_t smp = (int32_t)(((int64_t)dc_y * 26000) >> 23);   /* y * 26000, y in Q15 << 8 */
            if (smp > 32767) smp = 32767;
            if (smp < -32768) smp = -32768;
            size_t next = (aring_w + 1) % AUDIO_RING;
            if (next != aring_r) { aring[aring_w] = (int16_t)smp; aring_w = next; }
        }
    }
}

/* ------------------------------------------------------------------ */
/* Idle skipping. While the CPU is halted, the core used to advance 4 cycles at a time, which costs
   more than running code. Instead, once a halted step has run and the CPU is still halted, it
   advances straight to just before the next event that could change anything: a timer or clock
   interrupt, the end of the frame, a UART event or a blitter request. Up to that point each halted
   step only adds to counters, so one big step gives exactly the same state as many small ones. */
static uint32_t timer_event_cycles(const gc_timer_t *tm, uint8_t value)
{
    /* increments until the up-counter reaches its compare value (see update_timers) */
    uint32_t n;
    uint8_t max = tm->upcounter_max;
    if (value < max) n = (uint32_t)(max - value);
    else if (value < 255) n = 1;
    else n = (uint32_t)max + 1;           /* wraps to 0 first */
    return (tm->prescale_max - tm->prescale_count) + (n - 1) * tm->prescale_max;
}

static uint32_t cycles_to_next_event(void)
{
    uint32_t d = M.frame_cycles > M.frame_pos ? M.frame_cycles - M.frame_pos : 0;
#define EV(x) do { uint32_t _e = (x); if (_e < d) d = _e; } while (0)
    for (int t = 0; t < 2; t++) {
        const gc_timer_t *tm = &M.timer[t];
        if (!tm->enabled || !tm->prescale_max) continue;
        /* While its request is still latched and the CPU is running, a timer match changes nothing
           (the request is set again; HALT is not involved): not an event. Clearing the request
           (acknowledge, or a write to IR0/IR1) or a HALT catches up and recomputes. */
#ifdef TGC_DIRECT_BUS   /* needs the CPU's HALT/acknowledge hooks */
        if (!sm8500_is_halted() && sm8500_irq_latched(t ? SM8500_TIM1_INT : SM8500_TIM0_INT)) continue;
#endif
        EV(timer_event_cycles(tm, M.ram[t ? R_TM1D : R_TM0D]));
    }
    if (M.clk_enabled) EV(M.clk_period > M.clk_count ? M.clk_period - M.clk_count : 0);
    /* Sound generator and noise ticks are not events: update_sound handles them in time order. */
    if (M.tx_busy) { uint32_t cc = uart_char_cycles(); EV(cc > M.tx_count ? cc - M.tx_count : 0); }
    if (M.ram[R_URTC] & URTC_RE) {
        if (!M.rx_busy && serial_rx_r != serial_rx_w) EV(0);
        if (M.rx_busy) { uint32_t cc = uart_char_cycles(); EV(cc > M.rx_count ? cc - M.rx_count : 0); }
    }
#undef EV
    return d;
}

/* Call only when the CPU is halted, a halted step has just run, and no blitter request is pending. */
static void skip_halted(void)
{
    uint32_t d = cycles_to_next_event();
    if (d <= 8) return;
    uint32_t n = ((d - 1) / 4) * 4;    /* whole 4-cycle halted steps that all end before the event */
    ST.cycles += n;
    ST.halted_cycles += n;
    update_timers((int)n);
    update_sound((int)n);
    update_uart((int)n);
    M.frame_pos += n;
}


/* ------------------------------------------------------------------ */
static void render_frame(void)
{
#ifndef TGC_NO_FRAMEBUF
    if (!(M.ram[R_LCDC] & 0x80)) {        /* LCD off: blank (lightest) */
        memset(framebuf, 4, sizeof(framebuf));
        return;
    }
    static const uint8_t pals[4][4] = {
        { 4, 3, 2, 0 }, { 4, 3, 1, 0 }, { 4, 3, 1, 0 }, { 4, 2, 1, 0 }
    };
    const uint8_t *pal = pals[(M.ram[R_LCDC] >> 4) & 3];
    const uint8_t *page = display_page();
    /* VRAM is column-major: each of the 200 columns is 40 bytes = 160 pixels, MSB first */
    for (int x = 0; x < GC_SCREEN_W; x++) {
        const uint8_t *col = page + 40 * x;
        for (int i = 0; i < 40; i++) {
            uint8_t p = col[i];
            int y = i * 4;
            framebuf[(y + 0) * GC_SCREEN_W + x] = pal[(p >> 6) & 3];
            framebuf[(y + 1) * GC_SCREEN_W + x] = pal[(p >> 4) & 3];
            framebuf[(y + 2) * GC_SCREEN_W + x] = pal[(p >> 2) & 3];
            framebuf[(y + 3) * GC_SCREEN_W + x] = pal[p & 3];
        }
    }
#endif
}

/* Shade (pen) per 2-bit pixel for the current LCDC setting; NULL when the LCD is off */
static const uint8_t *lcd_pens(void)
{
    static const uint8_t pals[4][4] = {
        { 4, 3, 2, 0 }, { 4, 3, 1, 0 }, { 4, 3, 1, 0 }, { 4, 2, 1, 0 }
    };
    if (!(M.ram[R_LCDC] & 0x80)) return NULL;
    return pals[(M.ram[R_LCDC] >> 4) & 3];
}

const uint8_t *gc_screen(uint8_t pens[4])
{
    const uint8_t *pen = lcd_pens();
    if (!pen) return NULL;
    for (int i = 0; i < 4; i++) pens[i] = pen[i];
    return display_page();
}

uint8_t gc_pixel_pen(int x, int y)
{
    const uint8_t *pen = lcd_pens();
    if (!pen) return 4;
    if (x < 0 || x >= GC_SCREEN_W || y < 0 || y >= GC_SCREEN_H) return 4;
    vram_need_all();
    const uint8_t *page = &M.vram[(M.ram[R_LCDC] & 0x40) ? 0x2000 : 0];
    uint8_t p = page[40 * x + (y >> 2)];
    return pen[(p >> ((3 - (y & 3)) << 1)) & 3];
}

void gc_render_rgb565(uint16_t *dst, int pitch, const uint16_t colors[5])
{
    vram_need_all();
    const uint8_t *pen = lcd_pens();
    if (!pen) {
        for (int y = 0; y < GC_SCREEN_H; y++)
            for (int x = 0; x < GC_SCREEN_W; x++) dst[y * pitch + x] = colors[4];
        return;
    }
    const uint16_t c[4] = { colors[pen[0]], colors[pen[1]], colors[pen[2]], colors[pen[3]] };
    const uint8_t *page = display_page();
    /* VRAM is column-major: 40 bytes per column, 4 pixels per byte, MSB first */
    for (int x = 0; x < GC_SCREEN_W; x++) {
        const uint8_t *col = page + 40 * x;
        uint16_t *d = dst + x;
        for (int i = 0; i < 40; i++) {
            uint8_t p = col[i];
            d[0] = c[(p >> 6) & 3]; d += pitch;
            d[0] = c[(p >> 4) & 3]; d += pitch;
            d[0] = c[(p >> 2) & 3]; d += pitch;
            d[0] = c[p & 3];        d += pitch;
        }
    }
}

static void advance(uint32_t n)
{
    update_timers((int)n);
    update_sound((int)n);
    update_uart((int)n);
    M.frame_pos += n;
}

static void flush_pending(void)
{
    uint32_t n = pending;
    pending = 0;
    next_event = next_event > n ? next_event - n : 0;   /* still the same event, n cycles closer */
    advance(n);
}

#ifdef TGC_DIRECT_BUS
/* single translation unit: the CPU step (defined later, in sm8500.c) is inlined into this loop */
__attribute__((always_inline)) static inline int sm8500_step_inl(void);
#define CPU_STEP() sm8500_step_inl()
#else
#define CPU_STEP() sm8500_step()
#endif

void gc_run_frame(void)
{
    if (!bios_loaded) {
#ifndef TGC_NO_FRAMEBUF
        memset(framebuf, 4, sizeof(framebuf));
#endif
        return;
    }
    next_event = cycles_to_next_event();
    for (;;) {
        int was_halted = sm8500_is_halted();
#ifdef TGC_TRACE
        static int trace_on = -1;
        if (trace_on < 0) trace_on = getenv("TGC_TRACE_FRAME") ? atoi(getenv("TGC_TRACE_FRAME")) : 0;
        uint16_t tpc = sm8500_pc();
        uint8_t top = bus_read(tpc), t1 = bus_read(tpc + 1), t2 = bus_read(tpc + 2), t3 = bus_read(tpc + 3);
#endif
        int c = CPU_STEP();
        if (events_dirty) { events_dirty = 0; next_event = 0; }   /* recompute below */
#ifdef TGC_TRACE
        { extern uint32_t sm8500_stop_count; static uint32_t last; if (sm8500_stop_count != last) { last = sm8500_stop_count;
          fprintf(stderr, "STOP #%u at cycle %llu PC=%04X CKC=%02X\n", last, (unsigned long long)ST.cycles, sm8500_pc(), M.ram[0x1A]); } }
        static int trace_end = -1; if (trace_end < 0) trace_end = getenv("TGC_TRACE_END") ? atoi(getenv("TGC_TRACE_END")) : trace_on;
        if (trace_on && (int)ST.frames + 1 >= trace_on && (int)ST.frames + 1 <= trace_end)
            fprintf(stderr, "T %04X %02X %02X %02X %02X %d %04X\n", tpc, top, t1, t2, t3, c, sm8500_pc());
#endif
        if (c <= 0) c = 2;
        ST.cycles += (uint64_t)c;
        if (was_halted) ST.halted_cycles += (uint64_t)c;
        pending += (uint32_t)c;
        if (pending >= next_event) {
            /* An event happens during this instruction: bring the peripherals up to date (the
               event itself, e.g. a timer interrupt, is raised at the end of this instruction, as
               when every instruction was followed by an update) */
            uint32_t total = pending;
            pending = 0;
            advance(total);
            if (M.frame_pos >= M.frame_cycles) {
                M.frame_pos -= M.frame_cycles;
                render_frame();
                ST.frames++;
                if (vram_dirty) { ST.vram_writes_frames++; vram_dirty = 0; }
                sm8500_set_irq(SM8500_LCDC_INT, 1);
                return;
            }
            next_event = cycles_to_next_event();
        }
#ifndef TGC_NO_IDLE_SKIP
        if (was_halted && sm8500_is_halted() && !(M.ram[R_DMC] & 0x80)) {
            if (pending) flush_pending();
            skip_halted();
            next_event = cycles_to_next_event();
        }
#endif
    }
}

/* ------------------------------------------------------------------ */
#ifndef TGC_NO_FILEIO
static int read_file(const char *path, uint8_t **out, size_t *size, char *err, size_t errlen)
{
    FILE *f = fopen(path, "rb");
    if (!f) { snprintf(err, errlen, "Cannot open %s", path); return -1; }
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (n <= 0) { fclose(f); snprintf(err, errlen, "%s is empty", path); return -1; }
    uint8_t *buf = (uint8_t *)malloc((size_t)n);
    if (!buf) { fclose(f); snprintf(err, errlen, "Out of memory"); return -1; }
    if (fread(buf, 1, (size_t)n, f) != (size_t)n) {
        fclose(f); free(buf); snprintf(err, errlen, "Read error on %s", path); return -1;
    }
    fclose(f);
    *out = buf;
    *size = (size_t)n;
    return 0;
}

int gc_load_bios(const char *internal_path, const char *external_path, char *err, size_t errlen)
{
    uint8_t *a = NULL, *b = NULL;
    size_t na = 0, nb = 0;
    if (read_file(internal_path, &a, &na, err, errlen)) return -1;
    if (read_file(external_path, &b, &nb, err, errlen)) { free(a); return -1; }
    if (na != IROM_SIZE) {
        snprintf(err, errlen, "%s should be 4096 bytes (got %zu)", internal_path, na);
        free(a); free(b); return -1;
    }
    if (nb > KERNEL_SIZE) nb = KERNEL_SIZE;
    if (!kernel_alloc) kernel_alloc = (uint8_t *)malloc(KERNEL_SIZE);
    if (!kernel_alloc) { free(a); free(b); snprintf(err, errlen, "Out of memory"); return -1; }
    memset(kernel_alloc, 0xFF, KERNEL_SIZE);
    memcpy(kernel_alloc, b, nb);
    kernel = kernel_alloc;
    memcpy(irom, a, IROM_SIZE);
    free(a); free(b);
    bios_loaded = 1;
    update_banks();
    return 0;
}

int gc_load_bios_zip(const char *zip_path, char *err, size_t errlen)
{
    uint8_t *z; size_t zn;
    if (read_file(zip_path, &z, &zn, err, errlen)) return -1;
    if (!tgc_is_zip(z, zn)) { free(z); snprintf(err, errlen, "%s is not a zip archive", zip_path); return -1; }
    uint8_t *a = NULL, *b = NULL; size_t na = 0, nb = 0;
    if (tgc_zip_extract(z, zn, "internal.bin", NULL, &a, &na, NULL, 0, err, errlen) ||
        tgc_zip_extract(z, zn, "external.bin", NULL, &b, &nb, NULL, 0, err, errlen)) {
        free(z); free(a); return -1;
    }
    free(z);
    int r = 0;
    if (na != IROM_SIZE) { snprintf(err, errlen, "internal.bin in %s should be 4096 bytes", zip_path); r = -1; }
    else {
        if (nb > KERNEL_SIZE) nb = KERNEL_SIZE;
        if (!kernel_alloc) kernel_alloc = (uint8_t *)malloc(KERNEL_SIZE);
        if (!kernel_alloc) { snprintf(err, errlen, "Out of memory"); r = -1; }
        else {
            memset(kernel_alloc, 0xFF, KERNEL_SIZE);
            memcpy(kernel_alloc, b, nb);
            kernel = kernel_alloc;
            memcpy(irom, a, IROM_SIZE);
            bios_loaded = 1;
            update_banks();
        }
    }
    free(a); free(b);
    return r;
}

#endif /* TGC_NO_FILEIO */

int gc_load_bios_rom(const uint8_t *internal, const uint8_t *external, size_t external_size,
                     char *err, size_t errlen)
{
    if (!internal || !external || external_size != KERNEL_SIZE) {
        snprintf(err, errlen, "Firmware must be internal.bin (4096 bytes) and external.bin (262144 bytes)");
        return -1;
    }
    memcpy(irom, internal, IROM_SIZE);     /* 4 KB, kept in RAM: it holds the vectors and hot code */
    kernel = external;                     /* read in place */
    bios_loaded = 1;
    update_banks();
    return 0;
}

int gc_bios_crc_ok(uint32_t *ci, uint32_t *ce)
{
    uint32_t a = gc_crc32(irom, IROM_SIZE);
    uint32_t b = kernel ? gc_crc32(kernel, KERNEL_SIZE) : 0;
    if (ci) *ci = a;
    if (ce) *ce = b;
    return a == CRC_INTERNAL && b == CRC_EXTERNAL;
}

static int cart_size_standard(size_t size)
{
    return size == 0x8000 || size == 0x10000 || size == 0x20000 || size == 0x40000 || size == 0x80000 ||
           size == 0x100000 || size == 0x1c0000 || size == 0x200000;
}

static void set_cart(int slot, const uint8_t *rom, uint32_t size, uint8_t *alloc)
{
    vram_need_all();   /* recorded blits may read the old cartridge */
    free(cart_alloc[slot]);
    cart_alloc[slot] = alloc;
    cart[slot] = rom;
    cart_size[slot] = rom ? size : 0;
    update_banks();
}

int gc_load_cart_rom(int slot, const uint8_t *data, size_t size, char *err, size_t errlen)
{
    if (slot < 0 || slot > 1) { snprintf(err, errlen, "Bad slot"); return -1; }
    if (!cart_size_standard(size)) {
        snprintf(err, errlen, "Unsupported cartridge size (%zu bytes)", size);
        return -1;
    }
    set_cart(slot, data, (uint32_t)size, NULL);
    return 0;
}

int gc_load_cart_mem(int slot, const uint8_t *data, size_t size, char *err, size_t errlen)
{
    if (slot < 0 || slot > 1) { snprintf(err, errlen, "Bad slot"); return -1; }
    if (size == 0 || size > CART_ALLOC) {
        snprintf(err, errlen, "Unsupported cartridge size (%zu bytes; max 2 MB)", size);
        return -1;
    }
    if (cart_size_standard(size)) {
        uint8_t *crt = (uint8_t *)malloc(size);
        if (!crt) { snprintf(err, errlen, "Out of memory"); return -1; }
        memcpy(crt, data, size);
        set_cart(slot, crt, (uint32_t)size, crt);
        return 0;
    }
    /* Non-standard dump (overdump/trimmed): repeat it through the 2 MB address space */
    uint8_t *crt = (uint8_t *)malloc(CART_ALLOC);
    if (!crt) { snprintf(err, errlen, "Out of memory"); return -1; }
    for (size_t i = 0; i < CART_ALLOC; i++) crt[i] = data[i % size];
    set_cart(slot, crt, CART_ALLOC, crt);
    return 0;
}

#ifndef TGC_NO_FILEIO
int gc_load_cart_file(int slot, const char *path, char *err, size_t errlen)
{
    uint8_t *buf; size_t n;
    if (read_file(path, &buf, &n, err, errlen)) return -1;
    if (tgc_is_zip(buf, n)) {   /* MAME-style zip: use the .bin/.tgc inside (largest one) */
        uint8_t *rom; size_t rn;
        char inner[256];
        int r = tgc_zip_extract(buf, n, NULL, ".bin,.tgc", &rom, &rn, inner, sizeof inner, err, errlen);
        free(buf);
        if (r) return -1;
        buf = rom; n = rn;
    }
    int r = gc_load_cart_mem(slot, buf, n, err, errlen);
    free(buf);
    return r;
}

#endif /* TGC_NO_FILEIO */

void gc_cart_name(int slot, char *out, size_t len)
{
    /* cartridge header (in bank 0x20, where the BIOS looks): "TigerDMGC" at +5, 9-char name at +0x11,
       2-byte game ID at +0x1A (the same ID the high-score records carry) */
    if (!len) return;
    out[0] = 0;
    if (slot < 0 || slot > 1 || !cart[slot]) return;
    const uint8_t *h = cart_window(slot, 0x40000);
    if (memcmp(h + 5, "TigerDMGC", 9) != 0) return;
    size_t n = 0;
    for (; n < len - 1 && n < 9 && h[0x11 + n] >= 32 && h[0x11 + n] < 127; n++) out[n] = (char)h[0x11 + n];
    while (n && out[n - 1] == ' ') n--;
    out[n] = 0;
}

void gc_unload_cart(int slot)
{
    if (slot < 0 || slot > 1) return;
    set_cart(slot, NULL, 0, NULL);
}

/* ------------------------------------------------------------------ */
#ifdef TGC_DIRECT_BUS
#ifndef TGC_BUS_DECL
#define TGC_BUS_DECL
#endif
TGC_BUS_DECL uint8_t gc_bus_read(uint16_t a)
{
    const uint8_t *p = read_page[a >> 13];
    if (p) return p[a & 0x1FFF];
    if (a >= 0x1000 && a < 0x2000) return irom[a - 0x1000];   /* internal ROM */
    if (a >= 0x80 && a < 0x0400) return M.ram[a];             /* internal RAM */
    return bus_read(a);
}
TGC_BUS_DECL void    gc_bus_write(uint16_t a, uint8_t d) { bus_write(a, d); }
TGC_BUS_DECL void    gc_bus_halted(void) { handle_dma(); }
/* Before HALT or an interrupt acknowledge: catch the peripherals up while the CPU is still running
   and the request still latched, then recompute the next event */
TGC_BUS_DECL void    gc_bus_before_irq_change(void) { if (pending) flush_pending(); events_dirty = 1; }
#endif

void gc_init(void)
{
    memset(&M, 0, sizeof(M));
    sm8500_init(bus_read, bus_write, handle_dma);
}

void gc_reset(void)
{
    /* Clear everything except the battery-backed extended RAM */
    memset(&M, 0, offsetof(gc_machine_t, xram));
    memset((uint8_t *)&M + offsetof(gc_machine_t, xram) + sizeof(M.xram), 0,
           sizeof(M) - offsetof(gc_machine_t, xram) - sizeof(M.xram));

    vram_lazy_reset();
    M.cart_sel = -1;
    M.frame_cycles = (uint32_t)(cpu_clock / (refresh_override > 0 ? refresh_override : DEFAULT_REFRESH_HZ) + 0.5);
    M.lfsr = 0x7FFF;
    M.dac8 = 0x80;
    M.dac4[0] = M.dac4[1] = 8;
    M.snd_cnt[0] = M.snd_cnt[1] = 0x40;
    M.snd_period[0] = M.snd_period[1] = cpu_clock;  /* MAME starts the sound timers at 1 s */

    /* CPU reset first (it writes the I/O registers), then the board, as in MAME */
    sm8500_reset();
    for (int i = 1; i <= 4; i++) { M.bank_src[i] = 0; M.bank_off[i] = 0; }
    update_banks();
    M.cart_sel = -1;
    M.lch = 0x07;
    M.lcv = 0x27;
    M.lcdc = 0xb0;

    pending = 0;
    aring_r = aring_w = 0;
    serial_rx_r = serial_rx_w = 0;
    sample_acc = 0; mix_sum = 0; mix_cycles = 0; dc_x = dc_y = 0;
    sample_need = (cpu_clock + sample_rate - 1) / sample_rate;
    if (!lut_ready) sound_init_luts();
#ifndef TGC_NO_FRAMEBUF
    memset(framebuf, 4, sizeof(framebuf));
#endif
}

void gc_shutdown(void)
{
    gc_unload_cart(0);
    gc_unload_cart(1);
    free(kernel_alloc);
    kernel_alloc = NULL;
    kernel = NULL;
    bios_loaded = 0;
}

#ifndef TGC_NO_FRAMEBUF
const uint8_t *gc_framebuffer(void) { return framebuf; }
#else
const uint8_t *gc_framebuffer(void) { return NULL; }
#endif

double gc_refresh_rate(void) { return (double)cpu_clock / (double)M.frame_cycles; }

void gc_set_cpu_clock(uint32_t hz)
{
    if (hz < 1000000u) hz = 1000000u;
    if (hz > 20000000u) hz = 20000000u;
    cpu_clock = hz;
    if (sample_acc >= cpu_clock) sample_acc = 0;
    sample_need = (cpu_clock - sample_acc + sample_rate - 1) / sample_rate;
}

uint32_t gc_cpu_clock(void) { return cpu_clock; }
void gc_set_refresh_override(double hz) { refresh_override = hz > 0 ? hz : 0; }
void gc_set_timer_mode(int mode) { timer_mode = mode; }

void gc_set_serial_tx(gc_serial_tx_fn fn, void *user) { serial_tx_cb = fn; serial_tx_user = user; }

size_t gc_serial_rx_space(void)
{
    return (serial_rx_r + SERIAL_RX_RING - serial_rx_w - 1) % SERIAL_RX_RING;
}

size_t gc_serial_rx_push(const uint8_t *data, size_t len)
{
    size_t n = 0;
    while (n < len && gc_serial_rx_space() > 0) {
        serial_rx[serial_rx_w] = data[n++];
        serial_rx_w = (serial_rx_w + 1) % SERIAL_RX_RING;
    }
    return n;
}

int gc_serial_baud(void)
{
    uint32_t bits_cycles = uart_char_cycles();
    uint8_t c = M.ram[R_URTC];
    int bits = 1 + 8 + ((c & 0x04) ? 0 : 1) + ((c & 0x01) ? 2 : 1);
    return bits_cycles ? (int)((uint64_t)cpu_clock * (uint64_t)bits / bits_cycles) : 0;
}

uint8_t gc_serial_control(void) { return M.ram[R_URTC]; }

void gc_get_stats(gc_stats_t *out) { *out = ST; }
void gc_reset_stats(void) { memset(&ST, 0, sizeof(ST)); }

void gc_set_buttons(uint32_t mask) { buttons = mask; }

void gc_set_stylus(int x, int y, int pressed)
{
    stylus_x = x < 0 ? 0 : (x >= GC_SCREEN_W ? GC_SCREEN_W - 1 : x);
    stylus_y = y < 0 ? 0 : (y >= GC_SCREEN_H ? GC_SCREEN_H - 1 : y);
    stylus_down = pressed ? 1 : 0;
}

void gc_set_sample_rate(double rate)
{
    if (rate <= 1000.0) return;
    sample_rate = (uint32_t)(rate + 0.5);
    if (sample_acc >= cpu_clock) sample_acc = 0;
    sample_need = (cpu_clock - sample_acc + sample_rate - 1) / sample_rate;
}
void gc_set_noise_enabled(int e) { noise_enabled = e; }
void gc_set_deferred_blits(int e) { deferred_blits = e ? 1 : 0; }

size_t gc_read_audio(int16_t *dst, size_t max)
{
    size_t n = 0;
    while (n < max && aring_r != aring_w) {
        dst[n++] = aring[aring_r];
        aring_r = (aring_r + 1) % AUDIO_RING;
    }
    return n;
}

uint8_t *gc_extended_ram(void) { return M.xram; }
const uint8_t *gc_internal_ram(void) { return M.ram; }
size_t   gc_extended_ram_size(void) { return sizeof(M.xram); }

/* ------------------------------------------------------------------ */
#define STATE_MAGIC 0x31434754u  /* "TGC1" */

size_t gc_state_size(void)
{
    return 8 + sizeof(M) + (size_t)sm8500_state_size();
}

int gc_state_save(uint8_t *dst, size_t len)
{
    if (len < gc_state_size()) return -1;
    vram_need_all();
    uint32_t magic = STATE_MAGIC, sz = (uint32_t)sizeof(M);
    memcpy(dst, &magic, 4);
    memcpy(dst + 4, &sz, 4);
    memcpy(dst + 8, &M, sizeof(M));
    sm8500_state_save(dst + 8 + sizeof(M));
    return 0;
}

int gc_state_load(const uint8_t *src, size_t len)
{
    if (len < gc_state_size()) return -1;
    uint32_t magic, sz;
    memcpy(&magic, src, 4);
    memcpy(&sz, src + 4, 4);
    if (magic != STATE_MAGIC || sz != sizeof(M)) return -1;
    gc_machine_t tmp;
    memcpy(&tmp, src + 8, sizeof(M));
    if (tmp.cart_sel >= 0 && !cart[tmp.cart_sel]) return -1;
    for (int i = 1; i <= 4; i++) if (tmp.bank_src[i] && !cart[tmp.bank_src[i] - 1]) return -1;
    M = tmp;
    vram_lazy_reset();
    sm8500_state_load(src + 8 + sizeof(M));
    update_banks();
    return 0;
}
