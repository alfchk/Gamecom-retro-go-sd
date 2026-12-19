/* license:BSD-3-Clause
 * copyright-holders:Wilbert Pol (original MAME sm8500 core), nugget-tgc contributors (C port)
 *
 * Implementation for the Sharp SM8500 CPU. Almost no documentation exists for the CPU core
 * itself; the opcode table (sm85ops.h, taken unchanged from MAME) was reverse engineered by
 * Wilbert Pol, with educated guesses for cycle counts.
 *
 * There is internal RAM for the CPU registers, offset by (PS0 & 0xF8). The current bank of
 * 16 registers is mirrored into main RAM at 0x0000-0x000F.
 */
#include "sm8500.h"
#include <string.h>
#include <stdio.h>

#define FLAG_C 0x80
#define FLAG_Z 0x40
#define FLAG_S 0x20
#define FLAG_V 0x10
#define FLAG_D 0x08
#define FLAG_H 0x04
#define FLAG_B 0x02
#define FLAG_I 0x01

typedef struct {
    uint16_t PC;
    uint8_t  IE0, IE1, IR0, IR1, SYS, CKC, clock_changed;
    uint16_t SP;
    uint8_t  PS0, PS1;
    uint16_t IFLAGS;
    uint8_t  CheckInterrupts;
    int32_t  halted;
    uint16_t oldpc;
    uint8_t  register_ram[0x108];
} sm8500_state_t;

static sm8500_state_t S;
uint32_t sm8500_irq_taken[11], sm8500_irq_dropped[11];
#ifdef TGC_DIRECT_BUS
/* Direct calls to the machine's bus (no function pointers), so the compiler can inline them.
   Build gamecom.c and sm8500.c as one translation unit (see tgc_core.c) to get the full benefit. */
#ifndef TGC_BUS_DECL
#define TGC_BUS_DECL
#endif
TGC_BUS_DECL uint8_t gc_bus_read(uint16_t addr);
TGC_BUS_DECL void    gc_bus_write(uint16_t addr, uint8_t data);
TGC_BUS_DECL void    gc_bus_halted(void);
#define bus_read  gc_bus_read
#define bus_write gc_bus_write
#define halted_cb gc_bus_halted
#define CALL_HALTED() halted_cb()
TGC_BUS_DECL void gc_bus_before_irq_change(void);
#define BEFORE_HALT()    gc_bus_before_irq_change()
#define BEFORE_IRQ_ACK() gc_bus_before_irq_change()
#else
#define BEFORE_HALT()    do { } while (0)
#define BEFORE_IRQ_ACK() do { } while (0)
#define CALL_HALTED() do { if (halted_cb) halted_cb(); } while (0)
static sm8500_read_fn   bus_read;
static sm8500_write_fn  bus_write;
static sm8500_halted_fn halted_cb;
#endif
/* Plain CPU control registers (IE0/IE1/IR0/IR1 10-13, SYS 19, SPH/SPL 1C/1D, PS0/PS1 1E/1F) have no
   side effects on the bus: they are stored in the machine's I/O RAM. The unity build (tgc_core.c)
   accesses that RAM directly through TGC_IO_RAM; otherwise they go through the bus callbacks. */
#ifdef TGC_IO_RAM
#define reg_rd(a)    (TGC_IO_RAM[(a)])
#define reg_wr(a, d) (TGC_IO_RAM[(a)] = (uint8_t)(d))
#else
#define reg_rd(a)    bus_read(a)
#define reg_wr(a, d) bus_write((a), (uint8_t)(d))
#endif

/* Register bank currently mirrored at 0000-000F (-1 = unknown, refresh on next PS0 write).
   Not part of the save state: the mirror itself is in the machine RAM, which is saved. */
static int mirror_bank = -1;
static int regs_from_ram = 1;   /* reload SYS/PS0/PS1/SP from I/O RAM before the next instruction */
uint32_t sm8500_stop_count;

/* Names used by sm85ops.h */
#define m_PC            S.PC
#define m_IE0           S.IE0
#define m_IE1           S.IE1
#define m_IR0           S.IR0
#define m_IR1           S.IR1
#define m_SYS           S.SYS
#define m_CKC           S.CKC
#define m_clock_changed S.clock_changed
#define m_SP            S.SP
#define m_PS0           S.PS0
#define m_PS1           S.PS1
#define m_IFLAGS        S.IFLAGS
#define m_CheckInterrupts S.CheckInterrupts
#define m_halted        S.halted
#define m_oldpc         S.oldpc
#define m_register_ram  S.register_ram

#ifdef TGC_CPU_LOG
#define logerror(...) fprintf(stderr, __VA_ARGS__)
#else
#define logerror(...) ((void)0)
#endif

static const uint8_t sm8500_b2w[8] = { 0, 8, 2, 10, 4, 12, 6, 14 };

static void get_sp(void)
{
    m_SP = reg_rd(0x1d);
    if (m_SYS & 0x40) m_SP |= (uint16_t)(reg_rd(0x1c) << 8);
}


#ifdef TGC_IO_RAM
/* Memory accesses: the common cases (register file, internal RAM) first; I/O registers and the
   rest go through mem_writebyte_io. (Forcing these inline grows the code past the 64 KB ITCM for
   about 3% less work, so the compiler decides.) */
#define MEM_INLINE static
#else
#define MEM_INLINE static
#endif

MEM_INLINE uint8_t mem_readbyte(uint32_t offset)
{
    offset &= 0xffff;
    if (offset < 0x10)
        return m_register_ram[offset + (m_PS0 & 0xF8)];
    return bus_read((uint16_t)offset);
}

static void mem_writebyte_io(uint32_t offset, uint8_t data);

MEM_INLINE void mem_writebyte(uint32_t offset, uint8_t data)
{
    offset &= 0xffff;
#ifdef TGC_IO_RAM
    if (offset >= 0x80 && offset < 0x400) { TGC_IO_RAM[offset] = data; return; }   /* internal RAM */
    if (offset < 0x10) {   /* register file + its mirror in I/O RAM; no bus side effects */
        m_register_ram[offset + (m_PS0 & 0xF8)] = data;
        TGC_IO_RAM[offset] = data;
        return;
    }
#endif
    mem_writebyte_io(offset, data);
}

/* The rest: I/O registers (with their side effects), VRAM, extended RAM */
static __attribute__((noinline)) void mem_writebyte_io(uint32_t offset, uint8_t data)
{
#ifdef TGC_WHIST
    { extern unsigned whist[0x10000]; whist[offset]++; }
#endif
#ifndef TGC_IO_RAM
    if (offset < 0x10)
        m_register_ram[offset + (m_PS0 & 0xF8)] = data;
#endif

    bus_write((uint16_t)offset, data);

    switch (offset) {
    case 0x10: m_IE0 = data; break;
    case 0x11: m_IE1 = data; break;
    case 0x12: m_IR0 = data; break;
    case 0x13: m_IR1 = data; break;
    case 0x19: m_SYS = data; break;
    case 0x1a: m_CKC = data; break;
    case 0x1c:
    case 0x1d: get_sp(); break;
    case 0x1e:
        m_PS0 = data;
        /* Refresh the register mirror only when the register bank changes. While the bank stays the
           same the mirror is already up to date: every write to 0000-000F goes to both copies. The
           CPU core writes PS0 back after every instruction, so this saves 16 reads and 16 writes per
           instruction. */
        if ((int)(data & 0xF8) != mirror_bank) {
            mirror_bank = data & 0xF8;
#ifdef TGC_IO_RAM
            memcpy(&TGC_IO_RAM[0], &m_register_ram[mirror_bank], 16);
#else
            for (int i = 0; i < 16; i++)
                bus_write((uint16_t)i, mem_readbyte((uint32_t)i));
#endif
        }
        break;
    case 0x1f: m_PS1 = data; break;
    }
}

static inline uint16_t mem_readword(uint32_t address)
{
    return (uint16_t)((mem_readbyte(address) << 8) | mem_readbyte(address + 1));
}

static inline void mem_writeword(uint32_t address, uint16_t value)
{
    mem_writebyte(address, (uint8_t)(value >> 8));
    mem_writebyte(address + 1, (uint8_t)value);
}

void sm8500_init(sm8500_read_fn rd, sm8500_write_fn wr, sm8500_halted_fn halted)
{
#ifdef TGC_DIRECT_BUS
    (void)rd; (void)wr; (void)halted;
#else
    bus_read = rd;
    bus_write = wr;
    halted_cb = halted;
#endif
    mirror_bank = -1;
    memset(&S, 0, sizeof(S));
}

void sm8500_reset(void)
{
    mirror_bank = -1;
    regs_from_ram = 1;
    memset(m_register_ram, 0, sizeof(m_register_ram));
    m_PC = 0x1020;
    m_clock_changed = 0;
    m_CheckInterrupts = 0;
    m_halted = 0;
    m_IFLAGS = 0;
    m_PS0 = 0;
    mem_writeword(0x10, 0);         /* IE0, IE1 */
    mem_writeword(0x12, 0);         /* IR0, IR1 */
    mem_writeword(0x14, 0xffff);    /* P0, P1 */
    mem_writeword(0x16, 0xff00);    /* P2, P3 */
    mem_writebyte(0x19, 0);         /* SYS */
    mem_writebyte(0x1a, 0);         /* CKC */
    mem_writebyte(0x1f, 0);         /* PS1 */
    mem_writebyte(0x2b, 0xff);      /* URTT */
    mem_writebyte(0x2d, 0x42);      /* URTS */
    mem_writebyte(0x5f, 0x38);      /* WDTC */
}

#define PUSH_BYTE(X) m_SP--; \
    if ((m_SYS & 0x40) == 0) m_SP &= 0xFF; \
    mem_writebyte(m_SP, X);

static void take_interrupt(uint16_t vector)
{
    get_sp();
    m_SYS = reg_rd(0x19);
    m_PS1 = reg_rd(0x1f);
    PUSH_BYTE(m_PC & 0xFF);
    PUSH_BYTE(m_PC >> 8);
    PUSH_BYTE(m_PS1);
    m_PS1 &= (uint8_t)~0x01;
    reg_wr(0x1f, m_PS1);
    reg_wr(0x1d, m_SP & 0xFF);
    if (m_SYS & 0x40) reg_wr(0x1c, m_SP >> 8);
    m_PC = mem_readword(vector);
}

#define BIT(x, n) (((x) >> (n)) & 1)

/* Interrupt sources: request flag in IR0/IR1, enable flag in IE0/IE1 (same bit), vector and the
   PS0 priority level below which the source is accepted (from MAME's original checks).
   Unlike MAME, requests stay latched in IR0/IR1 until accepted or cleared by software, as on the
   real SM8521. MAME discarded any request that arrived while interrupts were disabled. */
static const struct { uint8_t reg, bit; uint16_t vector; uint8_t level; uint8_t line; } irq_src[8] = {
    { 0x12, 7, 0x1000, 8, SM8500_DMA_INT  },
    { 0x12, 6, 0x1002, 8, SM8500_TIM0_INT },
    { 0x12, 4, 0x1006, 7, SM8500_EXT_INT  },
    { 0x12, 3, 0x1008, 6, SM8500_UART_INT },
    { 0x12, 0, 0x100E, 5, SM8500_LCDC_INT },
    { 0x13, 6, 0x1012, 4, SM8500_TIM1_INT },
    { 0x13, 4, 0x1016, 3, SM8500_CK_INT   },
    { 0x13, 2, 0x101A, 2, SM8500_PIO_INT  },
};

/* The last request state for which nothing could be taken. A masked request can stay latched for a
   long time (e.g. while a lower-priority handler runs), and the answer only depends on IE0, IE1,
   IR0, IR1, the I flag and the current level, so it is not worked out again until one changes. */
static uint32_t irq_none_key = 0xFFFFFFFFu;
static uint8_t  irq_none_key2 = 0xFF;

static void process_interrupts_slow(uint32_t key, uint8_t key2);

__attribute__((always_inline)) static inline void process_interrupts(void)
{
#ifdef TGC_IO_RAM
    uint32_t key;
    memcpy(&key, &TGC_IO_RAM[0x10], 4);   /* IE0 IE1 IR0 IR1 */
    if (!(key >> 16) && !m_IFLAGS) return;
    if (m_IFLAGS) { process_interrupts_slow(0xFFFFFFFFu, 0xFF); return; }
    uint16_t ps;
    memcpy(&ps, &TGC_IO_RAM[0x1e], 2);   /* PS0 PS1 */
    uint8_t key2 = (uint8_t)(((ps >> 5) & 8) | (ps & 7));   /* I flag (PS1 bit 0) and the level */
#else
    if (m_IFLAGS) { process_interrupts_slow(0xFFFFFFFFu, 0xFF); return; }
    uint8_t ir0 = reg_rd(0x12), ir1 = reg_rd(0x13);
    if (!(ir0 | ir1)) return;
    uint32_t key = (uint32_t)reg_rd(0x10) | ((uint32_t)reg_rd(0x11) << 8) | ((uint32_t)ir0 << 16) | ((uint32_t)ir1 << 24);
    uint8_t key2 = (uint8_t)(((reg_rd(0x1f) & FLAG_I) ? 8 : 0) | (reg_rd(0x1e) & 7));
#endif
    if (key == irq_none_key && key2 == irq_none_key2) return;
    process_interrupts_slow(key, key2);
}

static int take_pending_interrupt(void)
{
    /* Non-maskable sources */
    if (m_IFLAGS) {
        m_halted = 0;
        if (m_IFLAGS & (1 << SM8500_ILL_INT)) { m_IFLAGS &= (uint16_t)~(1 << SM8500_ILL_INT); take_interrupt(0x101E); sm8500_irq_taken[SM8500_ILL_INT]++; return 1; }
        if (m_IFLAGS & (1 << SM8500_NMI_INT)) { m_IFLAGS &= (uint16_t)~(1 << SM8500_NMI_INT); take_interrupt(0x101E); sm8500_irq_taken[SM8500_NMI_INT]++; return 1; }
        if (m_IFLAGS & (1 << SM8500_WDT_INT)) { m_IFLAGS &= (uint16_t)~(1 << SM8500_WDT_INT); take_interrupt(0x101C); sm8500_irq_taken[SM8500_WDT_INT]++; return 1; }
    }
    uint8_t ir0 = reg_rd(0x12), ir1 = reg_rd(0x13);
    if (!(ir0 | ir1)) return 0;
    uint8_t ps1 = reg_rd(0x1f);
    if (!(ps1 & FLAG_I)) return 0;
    uint8_t ie0 = reg_rd(0x10), ie1 = reg_rd(0x11), lvl = reg_rd(0x1e) & 7;
    /* nothing both requested and enabled (a masked request can stay latched for a long time) */
    if (!((ir0 & ie0) | (ir1 & ie1))) return 0;
    for (int i = 0; i < 8; i++) {
        uint8_t ir = irq_src[i].reg == 0x12 ? ir0 : ir1;
        uint8_t ie = irq_src[i].reg == 0x12 ? ie0 : ie1;
        uint8_t m = (uint8_t)(1 << irq_src[i].bit);
        if ((ir & m) && (ie & m) && lvl < irq_src[i].level) {
            BEFORE_IRQ_ACK();
            reg_wr(irq_src[i].reg, (uint8_t)(ir & ~m));   /* acknowledge */
            if (irq_src[i].reg == 0x12) m_IR0 = (uint8_t)(ir & ~m); else m_IR1 = (uint8_t)(ir & ~m);
            m_halted = 0;
            take_interrupt(irq_src[i].vector);
            sm8500_irq_taken[irq_src[i].line]++;
            return 1;   /* one interrupt per instruction boundary */
        }
    }
    return 0;
}

static __attribute__((noinline)) void process_interrupts_slow(uint32_t key, uint8_t key2)
{
    if (!take_pending_interrupt()) { irq_none_key = key; irq_none_key2 = key2; }
}

#ifdef TGC_DIRECT_BUS
__attribute__((always_inline)) static inline int sm8500_step_inl(void);
int sm8500_step(void) { return sm8500_step_inl(); }
__attribute__((always_inline)) static inline int sm8500_step_inl(void)
#else
int sm8500_step(void)
#endif
{
    int mycycles = 0;
    uint8_t  r1, r2;
    uint16_t s1, s2;
    uint32_t d1, d2;
    uint32_t res;
    (void)s1; (void)d2;

    process_interrupts();
    if (!m_halted) {
        m_oldpc = m_PC;
        uint8_t op = mem_readbyte(m_PC++);
        if (regs_from_ram) {
            /* after a reset or a state load: SYS, PS0, PS1 and SP come from I/O RAM */
            m_SYS = reg_rd(0x19);
            m_PS0 = reg_rd(0x1e);
            m_PS1 = reg_rd(0x1f);
            get_sp();
            regs_from_ram = 0;
        } else if (!(m_SYS & 0x40)) {
            /* MAME reloaded these from I/O RAM before every instruction. They are already equal:
               the end of each instruction writes them there, and every write to them through
               memory updates the CPU too. Only the 8-bit stack pointer needs the reload's masking. */
            m_SP &= 0xFF;
        }
        switch (op) {
#include "sm85ops.h"
        }
        if (m_SYS & 0x40) reg_wr(0x1c, m_SP >> 8);
        reg_wr(0x1d, m_SP & 0xFF);
#ifdef TGC_IO_RAM
        /* same as mem_writebyte(0x1e, m_PS0), without the generic path */
        reg_wr(0x1e, m_PS0);
        if ((int)(m_PS0 & 0xF8) != mirror_bank) {
            mirror_bank = m_PS0 & 0xF8;
            /* 0000-000F has no bus side effects: copy the new bank straight into the mirror */
            memcpy(&TGC_IO_RAM[0], &m_register_ram[mirror_bank], 16);
        }
#else
        mem_writebyte(0x1e, m_PS0);
#endif
        reg_wr(0x1f, m_PS1);
    } else {
        mycycles = 4;
        CALL_HALTED();
    }
    return mycycles;
}

void sm8500_set_irq(int line, int asserted)
{
    if (line == SM8500_ILL_INT || line == SM8500_NMI_INT || line == SM8500_WDT_INT) {
        if (asserted) m_IFLAGS |= (uint16_t)(1 << line); else m_IFLAGS &= (uint16_t)~(1 << line);
        return;
    }
    for (int i = 0; i < 8; i++) {
        if (irq_src[i].line != line) continue;
        uint8_t v = reg_rd(irq_src[i].reg);
        uint8_t m = (uint8_t)(1 << irq_src[i].bit);
        v = asserted ? (uint8_t)(v | m) : (uint8_t)(v & ~m);
        reg_wr(irq_src[i].reg, v);
        if (irq_src[i].reg == 0x12) m_IR0 = v; else m_IR1 = v;
        if (asserted) m_halted = 0;   /* any request releases HALT (the BIOS relies on this for DMA) */
        return;
    }
}

/* 1 if the request of this (maskable) interrupt line is latched in IR0/IR1 */
int sm8500_irq_latched(int line)
{
    for (int i = 0; i < 8; i++)
        if (irq_src[i].line == line)
            return (reg_rd(irq_src[i].reg) >> irq_src[i].bit) & 1;
    return 0;
}

uint16_t sm8500_pc(void) { return m_PC; }
int sm8500_is_halted(void) { return m_halted; }

int  sm8500_state_size(void) { return (int)sizeof(S); }
void sm8500_state_save(uint8_t *dst) { memcpy(dst, &S, sizeof(S)); }
void sm8500_state_load(const uint8_t *src) { memcpy(&S, src, sizeof(S)); mirror_bank = -1; regs_from_ram = 1; }
