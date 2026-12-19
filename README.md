# Tiger Game.com emulator for the Game & Watch (Retro-Go SD)

A Tiger Game.com emulator for the Nintendo Game & Watch running
[Retro-Go SD](https://github.com/sylverb/game-and-watch-retro-go-sd). It is built on the core of
[nugget-tgc](https://github.com/eastcoastprojects/nugget-tgc) 1.1.0 (BSD-3-Clause), a C port of
MAME's Game.com driver, optimised for the STM32H7B0 of the Game & Watch.

> **Status: untested on hardware.** It has not been built with `arm-none-eabi-gcc` yet and has never
> run on a Game & Watch. The emulation core is verified on a PC (see below).

## Contents

| Path | What |
|---|---|
| `core/` | The optimised emulation core. Its [README](core/README.md) lists the changes and the measurements. |
| `porting/` | The Game & Watch layer: firmware and cartridges read in place from the flash cache, video, audio, buttons, stylus cursor, save states, and the automatic CARTRIDGE tap. |
| `retro-go-sd-gamecom.patch` | Everything above plus the build and launcher changes, for Retro-Go SD commit `69665a1`. |

## Install

```sh
git clone --recursive https://github.com/sylverb/game-and-watch-retro-go-sd
cd game-and-watch-retro-go-sd
git checkout 69665a1
git apply /path/to/retro-go-sd-gamecom.patch
make docker
```

The patch adds `Core/Src/porting/gamecom/` (the `core/` and `porting/` files of this repository) and
changes `Makefile`, `Makefile.common`, both linker scripts (the CPU core runs from ITCM, as for PC
Engine), `rg_emulators.c`, `appid.h`, `gw_linker.h` and `scripts/sd_cores_pack.py`.

## SD card

| What | Where |
|---|---|
| Internal ROM of the SM8521 (4096 bytes, CRC32 `a0cec361`) | `/bios/gamecom/internal.bin` |
| System kernel ROM (262144 bytes, CRC32 `e235a589`) | `/bios/gamecom/external.bin` |
| Cartridges (`.tgc` or `.bin`, 32 KB to 2 MB, or 1.75 MB) | `/roms/gamecom/` |
| Covers | `/covers/gamecom/` |

The BIOS and games are not included.

## Controls

| Game & Watch | Game.com |
|---|---|
| D-pad, A, B | D-pad, A, B (or C, D: *A/B buttons* in the game menu) |
| GAME | PAUSE |
| TIME | Stylus mode on/off: the D-pad moves a cursor, A touches the screen, B or TIME leaves |
| START / SELECT (Zelda unit) | C / D |
| PAUSE/SET | Retro-Go menu: palette, A/B mapping, *Press MENU*, *Press SOUND*, *Auto-start cartridge* |

The Game.com always boots to its main menu. *Auto-start cartridge* (on by default) taps CARTRIDGE
automatically, about 9.5 s after power-on, so the game starts without the stylus.

Display: 1.5x (300x240, the default), 1:1 or full screen; *Grey*, *LCD* and *Inverted* palettes.
Save states and the console's battery-backed memory (phone book, high scores) are supported.
The system has no launcher logo yet.

## Verification

The optimised core gives exactly the same results as upstream nugget-tgc:

- **27 cartridge dumps**: BIOS boot, automatic CARTRIDGE tap, then one minute of scripted play each.
  The whole machine state and the screen are identical after every one of 3000 frames.
- **Differential fuzzing**: random firmware, cartridges and inputs, with idle, timer and blitter
  stress runs. Identical state after every frame; audio within 5/32768 (fixed point instead of
  `double`).

## Expected speed

Cost while playing, in instructions per emulated second, measured on a PC with clang (the ARM build
of the core has about the same instruction count):

| Games | Upstream | This version |
|---|---|---|
| 24 of the 27 dumps | ~590 M (Sonic Jam) | 130-175 M |
| Fighters MegaMix | | ~235 M |
| Monopoly | | ~258 M |

The Game & Watch CPU runs at 280 MHz. If it executes about one instruction per cycle, most games
should use 50 to 75% of it, while Fighters MegaMix and Monopoly would be at the limit. This is an
estimate, not a measurement on the hardware.

## License

BSD-3-Clause, see [LICENSE](LICENSE). The core derives from nugget-tgc and from MAME's Game.com
driver and SM8500 core by Wilbert Pol and Robbbert.
