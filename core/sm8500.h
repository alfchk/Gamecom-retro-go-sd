/* license:BSD-3-Clause
 * copyright-holders:Wilbert Pol (original MAME sm8500 core), nugget-tgc contributors (C port)
 *
 * Sharp SM8500 CPU core (the CPU inside the SM8521 microcontroller used by the Tiger Game.com).
 * Single-instance C port of MAME's src/devices/cpu/sm8500.
 */
#ifndef TGC_SM8500_H
#define TGC_SM8500_H

#include <stdint.h>

/* Interrupt lines */
enum {
    SM8500_ILL_INT  = 0,
    SM8500_DMA_INT  = 1,
    SM8500_TIM0_INT = 2,
    SM8500_EXT_INT  = 3,
    SM8500_UART_INT = 4,
    SM8500_LCDC_INT = 5,
    SM8500_TIM1_INT = 6,
    SM8500_CK_INT   = 7,
    SM8500_PIO_INT  = 8,
    SM8500_WDT_INT  = 9,
    SM8500_NMI_INT  = 10
};

typedef uint8_t (*sm8500_read_fn)(uint16_t addr);
typedef void    (*sm8500_write_fn)(uint16_t addr, uint8_t data);
typedef void    (*sm8500_halted_fn)(void);

/* Bus hooks. 'halted' is called on every step while the CPU is halted
   (the Game.com performs its blitter DMA there). */
void sm8500_init(sm8500_read_fn rd, sm8500_write_fn wr, sm8500_halted_fn halted);
void sm8500_reset(void);

/* Execute one instruction (or one idle slot when halted). Returns cycles used. */
int  sm8500_step(void);

void sm8500_set_irq(int line, int asserted);

uint16_t sm8500_pc(void);
int sm8500_is_halted(void);
int sm8500_irq_latched(int line);  /* request latched in IR0/IR1 */

/* Save-state support: raw blob of the CPU state */
int  sm8500_state_size(void);
void sm8500_state_save(uint8_t *dst);
void sm8500_state_load(const uint8_t *src);

#endif
