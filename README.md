# Tiger Game.com for the Game & Watch (Retro-Go SD)

A Tiger Game.com core for Retro-Go SD, based on
[nugget-tgc](https://github.com/eastcoastprojects/nugget-tgc) 1.1.0, a C port of MAME's
Game.com driver. It is a standalone core: the firmware loads `gamecom.bin` from the SD card,
nothing in the firmware has to change.

> **Status: early.** It runs on the Game & Watch at full speed: games start and play. Some screens
> are slow on the real Game.com too (see [The screen](#the-screen)).

## Usage

- **The core:** `gamecom.bin` in `/cores/`. Needs a Retro-Go SD firmware that loads external cores
  (firmware ABI 2, see `SDK_VERSION`).
- **The firmware of the console** (not included):
  - `/bios/gamecom/internal.bin`: internal ROM of the SM8521, 4096 bytes, CRC32 `a0cec361`;
  - `/bios/gamecom/external.bin`: system kernel ROM, 262144 bytes, CRC32 `e235a589`.
- **The games:** `.tgc` or `.bin` files in `/roms/gamecom/` (32 KB to 2 MB, or 1.75 MB).
  Covers go in `/covers/gamecom/`.
- **Starting a game:** the Game.com always boots to its main menu. *Auto-start cartridge* (on by
  default) taps CARTRIDGE automatically, about 9.5 s after power-on.
- **The buttons:**
  - the D-pad, A and B are the Game.com's D-pad, A and B (or C and D: *A/B buttons* in the menu);
  - GAME is PAUSE;
  - TIME turns the stylus mode on and off: the D-pad moves a cursor, A touches the screen,
    B or TIME leaves it;
  - on the Zelda console, START and SELECT are C and D.
- **The screen:** 1.5x (300x240, the default), 1:1 or full screen; *Grey*, *LCD* and *Inverted*
  palettes.
- **Saves:** Retro-Go states (Save & Continue, Reload…), and the console's battery-backed memory
  (phone book, high scores) next to the game's other saves.
- **The menu:** *Palette*, *A/B buttons*, *Press MENU*, *Press SOUND*, *Auto-start cartridge*,
  *Show speed* (top left: share of the Game & Watch CPU used, Game.com frames per second, speed
  compared to the real console, CPU clock), *Deferred blits* (on by default, see Speed).
- **Speed:** with no overclocking set, the core runs the CPU at its top stock-safe clock, as the
  other external cores do.

## Speed

The core is nugget-tgc's, made faster for the console's Cortex-M7 without changing what it computes:

- the emulated SM8500 CPU, its bus, the blitter and the sound run from ITCM;
- the CPU calls the bus directly and reads its control registers straight from I/O RAM, and the
  register bank is only copied when it changes; the CPU step is inlined into the frame loop;
- whether an interrupt can be taken is only worked out again when IE0/IE1/IR0/IR1, the I flag or
  the interrupt level change;
- timers, sound and the LCD counter are brought up to date only at their next event, or when the
  game touches their registers; while the CPU is halted, time jumps to the next event;
- the sound generators and the output samples are computed together in time order, to the cycle,
  so they never interrupt the CPU emulation;
- the blitter writes 4 pixels at a time (16 for transparent blits), uses `memset` for fills and
  `memmove` for plain copies;
- full-screen redraws are deferred: a blit that overwrites the whole screen with one shade or from
  ROM, and the blits from ROM or from the same page that follow it, are recorded, and only run when the page is shown,
  saved or used. A chain already run from the same starting page is not run again: its result is
  copied (Fighters MegaMix and Monopoly redraw the same screen up to 40 times a frame on their
  title screens);
- the 256 KB firmware (which runs the Tiger logo, the menus and the system routines the games call)
  is copied to internal RAM; the cartridge is read in place from flash;
- the sound is mixed in fixed point;
- the 1.5x picture is drawn straight from the Game.com's video RAM to the LCD, in one pass.

Cost while playing, in instructions per emulated second, measured on a PC with clang (the ARM build
has about the same instruction count):

| Games | nugget-tgc | This core |
|---|---|---|
| 24 of 27 dumps | ~590 M (Sonic Jam) | 130-175 M |
| Fighters MegaMix | | ~235 M |
| Monopoly | | ~258 M |

Measured on the console (*Show speed*, CPU at 340 MHz): the intro of Fighters MegaMix, one of the
heaviest scenes, uses about 67% of the CPU at full speed (49 Game.com frames per second); its title
screen about 43%.

## The screen

Some games draw straight into the page on screen, as fast as they can. The intro of Fighters
MegaMix wipes four bands of 19 lines and draws the fighter again about 8 times per frame: the page
at the end of a frame was often caught between the wipe and the drawing, so parts of the fighters'
legs went missing, and white lines showed in 1:1. The real LCD is far too slow to ever show those
instants. The core now keeps the last finished picture: when a game starts drawing again into the
page on screen after a pause, what the page held is the picture shown while the drawing goes on;
once the game stops drawing, the page itself is shown. The emulation itself is unchanged.

The SEGA screen of Fighters MegaMix changes only every 10 to 20 frames: the game decompresses each
picture with the CPU into the hidden page (about 10,000 cycles per column of pixels), then shows
it. That is the game's own pace at the Game.com's 4.9152 MHz clock, not a slowdown of the core.

## Verification

Against the original nugget-tgc core, on a PC:

- **27 cartridge dumps:** BIOS boot, automatic CARTRIDGE tap, then one minute of scripted play each.
  The whole machine state is identical after every one of 3000 frames, and so is the screen (except
  where the last finished picture is now shown, see [The screen](#the-screen)).
- **Differential fuzzing:** random firmware, cartridges and inputs, with idle, timer and blitter
  stress runs. Identical state after every frame.
- **Sound:** computed to the cycle instead of per instruction, and in fixed point, so the samples
  differ slightly from nugget-tgc's (on average by 5/32768).

## Building

    make            # gamecom.bin (arm-none-eabi-gcc in the PATH, python3 with Pillow)

## Where the code comes from

- `src/core/`: nugget-tgc 1.1.0 (BSD-3-Clause, see `LICENSE`), itself from MAME's Game.com driver
  and SM8500 core by Wilbert Pol and Robbbert. [src/core/README.md](src/core/README.md) lists the
  changes.
- `src/main_gamecom.c`: the console side. `src/gc_autostart.c`: the automatic CARTRIDGE tap, from
  nugget-tgc's frontend.
- `gamecom.ld`: the SDK's link script plus the ITCM segment.
- `sdk/`: the Retro-Go SD external core SDK (see `SDK_VERSION`).

---

## Credits and licences

- Author: **alfchk**.
- Thanks to **sylverb** for [Game & Watch Retro-Go SD](https://github.com/sylverb/game-and-watch-retro-go-sd), the firmware
  and the core/homebrew template (MIT) this core is built on.
- Thanks to **julenvitoria** for [ScummVM for Game & Watch (Retro-Go SD)](https://github.com/julenvitoria/scummvm-retro-go-sd).
- Thanks to the **nugget-tgc** project ([github.com/eastcoastprojects/nugget-tgc](https://github.com/eastcoastprojects/nugget-tgc)),
  the emulator this core is made from (BSD-3-Clause), and to **Wilbert Pol** and **Robbbert** for MAME's Game.com
  driver and SM8500 core it comes from.
- The Game.com firmware and games belong to their respective owners and are not distributed here.
