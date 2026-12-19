# Tiger Game.com core (nugget-tgc 1.1.0, optimised for the Game & Watch)

The emulation core of [nugget-tgc](https://github.com/eastcoastprojects/nugget-tgc) 1.1.0
(BSD-3-Clause, see `LICENSE`), itself a C port of MAME's Game.com driver and SM8500 CPU core by
Wilbert Pol and Robbbert. Only `src/core` is used here; the SDL frontend is not needed.

## Changes from upstream

Emulation is unchanged. Two checks, both against upstream:

- **27 real cartridges** (BIOS boot, automatic CARTRIDGE tap, then one minute of scripted play):
  the full machine state is bit-identical after every one of 3000 frames (and so was the screen
  before "Shown picture" below).
- **Differential fuzzing**: random firmware, cartridges and inputs (260 runs of 300 to 1000 frames,
  99% of the CPU opcode handlers covered, with idle, timer and blitter stress runs): bit-identical
  state after every frame.

The sound is computed to the cycle (upstream: per instruction) and in fixed point, so its samples
differ slightly from upstream's (on average by 5/32768); the sound generators' state is identical.

Cost while playing (frames 500-1500, after the BIOS boot), in host instructions per emulated second,
clang -O2 (close to the instruction count of the ARM build):

| Game | Upstream | This version |
|---|---|---|
| Sonic Jam | ~590 M | ~155 M |
| 24 of the 27 dumps | | 130-175 M |
| Fighters MegaMix (blitter-heavy) | | ~235 M |
| Monopoly (blitter-heavy) | | ~258 M |

Real games never use HALT to wait (the BIOS busy-waits), and blit a lot: Monopoly and Fighters
MegaMix copy or fill 20+ screens of pixels per frame.

What changed:

- **Register bank mirror** (`sm8500.c`): the 16 registers of the current bank were copied to
  0000-000F after every instruction. Now only when the bank (PS0 & 0xF8) changes. SYS, PS0, PS1 and
  SP are no longer reloaded from I/O RAM before every instruction (they are already equal), only
  after a reset or a state load.
- **Direct bus calls** (`tgc_core.c`, `TGC_DIRECT_BUS`): one translation unit, so the CPU calls the
  machine's bus without function pointers, reads its control registers straight from I/O RAM, and
  reads ROM, internal ROM and RAM through a page table.
- **Interrupts**: the 8 sources are only scanned when a request is both latched and enabled.
- **Fixed-point audio**: the mix ran in `double` after every instruction.
- **Lazy peripherals**: timers, sound, UART and the LCD counter are advanced at the next event, or
  just before the CPU touches one of their registers, instead of after every instruction. The sound
  generators, the noise and the output samples are advanced together in time order inside
  `update_sound`, so they are not events. Writes to
  the MMU and blitter registers do not disturb them. A timer whose interrupt request is still
  latched is not an event (a match would set it again); clearing the request or HALT catches up.
  Timers count many increments in one step.
- **Idle skipping**: while the CPU is halted, time jumps to just before the next event.
- **Blitter**: whole bytes (4 pixels) through 256-entry tables, plain pointers when a row does not
  wrap, `memset` for fills (all four shades equal) and `memmove` for identity-palette copies when that
  matches the hardware's byte order.
- **ROMs read in place**: `gc_load_bios_rom` and `gc_load_cart_rom` take pointers (memory-mapped
  flash); nothing is copied or mirrored into RAM. Small cartridges are mirrored by masking.
- **Shown picture**: `gc_screen` and `gc_render_rgb565` give the last finished picture while a game
  is drawing into the page on screen (it is kept when drawing starts again after 3000 cycles without
  any); the page itself otherwise. Fighters MegaMix wipes and redraws its intro several times a
  frame: the end of a frame often fell between the two. The machine state is not affected.
- **Smaller buffers**: `GC_AUDIO_RING`, `GC_SERIAL_RX_RING`, `TGC_NO_FRAMEBUF` (render with
  `gc_render_rgb565`), `TGC_NO_FILEIO` (no stdio/zip loaders).

Game & Watch build: about 37 KB of RAM, 38 KB of code (in ITCM) and 25 KB of constant data.

## Build

Compile `tgc_core.c` only (it includes `gamecom.c` and `sm8500.c`), with
`-DTGC_NO_FILEIO -DTGC_NO_FRAMEBUF -DGC_AUDIO_RING=2048 -DGC_SERIAL_RX_RING=64`.
