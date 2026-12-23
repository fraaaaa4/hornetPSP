# Daytona USA for PSP (Hornet PSP)

An unofficial PSP port of **Daytona USA**, the Sega Saturn version. It is built on
[Hornet](https://github.com/danisandoval/Hornet), the native PC port by danisandoval and later worked more to be optimised for the PSP.

**No game data is included. You need your own copy of the game.**

## New stuff on this version

- The game is in 30FPS, using the Saturn version patch, or you can toggle the 20FPS mode in the pause menu
  - On real hardware it can't always maintain 30FPS, so it drops down to 20 or intermediates when there are heavier scenes
- A longer view of the course, which adapts to the time the PSP has left
- Brake and accelerate can be either as in the original, or on the L/R shoulder buttons
- Records and options are saved
- A way back to the menu from the pause

## Installing

You need a PSP that runs homebrew.

1. Make a folder in `PSP/GAME` on the memory stick, for example `PSP/GAME/Daytona`. Any name works.
2. Put `EBOOT.PBP` from the release in it.
3. Put your disc image in the same folder, named **`daytona.chd`**.

The disc is **Daytona USA (USA)** for the Saturn, in CHD format. To make one from a `.cue` and `.bin`, use MAME's `chdman`:

```sh
chdman createcd -i "Daytona USA (USA).cue" -o daytona.chd
```

## Controls

| In a race | Layout 1 | Layout 2 |
|---|---|---|
| Accelerate | X | R |
| Brake | Square | L |
| Gear up / down | R / L | Circle / Square |
| V.R. view | Triangle | Triangle |
| Steer | D-pad or analog nub | D-pad or analog nub |
| Pause | Start | Start |

D-pad down and up also shift up and down, as in the original's default setting.

| In the pause | |
|---|---|
| Start | go on |
| Square | restart the race, or skip the replay |
| Triangle | exit to the menu |
| Circle | 20 or 30FPS mode |
| X | switches button layouts |

By pressing Select it shows a debug view, which may be useful for future developers.

## Files it writes

In the game's folder: `hornet.sav` (records and options of the game) and `hornet.cfg` (your choices in the pause).

## Known issues

- The heaviest moments, such as spins or many cars close together, can still drop frames
- Some Saturn effects (mesh, gouraud shading, half-transparency) are simplified or left out.
- Not every PSP model has been tested, as I only have a PSP 2000.
- *I've tested it only on PPSSPP and PSP 2000 and nothing more*

## Building

You need the [pspdev](https://github.com/pspdev/pspdev) toolchain with `PSPDEV` set, CMake 3.25 or newer, Ninja and Python 3.
No game data is needed to build.

```sh
cmake -G Ninja -B build-psp -DCMAKE_BUILD_TYPE=Release \
      -DCMAKE_TOOLCHAIN_FILE="$PSPDEV/psp/share/pspdev.cmake"
cmake --build build-psp
```

The result is `build-psp/src/app/EBOOT.PBP`. The first run downloads libchdr.

`xmb/ICON0.PNG` and `xmb/PIC1.PNG` are the pictures of the PSP's menu. They show SEGA's artwork, are not under this project's licence, and are optional: without them the build simply has none.

To change the port, start with [docs/PSP.md](docs/PSP.md): how it works, how to test it on a PC and how to measure it.

`README-HORNET.md` and `BUILDING.md` are Hornet's own and describe the Windows version. Only the PSP build is looked after here.

## What was changed from Hornet

This is a modified version of Hornet 1.0.0 (commit `e6c5f75`), changed in December 2026. The main parts:

| | |
|---|---|
| `src/gfx/renderer_psp.cpp` | the picture on the PSP's graphics chip |
| `src/game/vfpu.S`, `src/game/vfpu.cpp` | projection, clipping tests and back faces on the vector unit |
| `src/app/main_psp.cpp` | the start, the pace, saves, and the numbers on Select |
| `src/app/audio_psp.cpp`, `src/app/cd_stream.h` | sound and the disc's music |
| `src/app/input_psp.cpp`, `src/app/pad_map.h` | buttons |
| `tests/psp/` | test programs for a PC that need no game data |
| `src/game/`, `src/sat/`, `src/snd/`, `src/cd/` | faster versions of the parts that cost most on the PSP |

The first time it is needed, the vector unit is tried against plain C. If the two disagree, the port uses the integer code: Select shows
`vfpu off`.

## Licence and credits

GPL-3.0, as Hornet: see `LICENSE`. Third-party code is listed in `third_party/PROVENANCE.md`.

- [Hornet](https://github.com/danisandoval/Hornet) by danisandoval: the port of the game itself.
- Daytona USA is by SEGA.
- [libchdr](https://github.com/rtissera/libchdr) reads the disc image.
- The [pspdev](https://github.com/pspdev) toolchain and its VFPU documentation.
- Made with the help of Claude, Anthropic's AI model, as Hornet was.

This is a fan project, not affiliated with or endorsed by SEGA. Daytona USA is a trademark of SEGA.

## AI usage

This port was made by Claude with heavy guidance from me, including testing on the emulator and suggesting it changes and improvements. All the improvements made over Hornet were all from me.
