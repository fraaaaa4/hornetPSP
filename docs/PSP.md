# Working on the PSP version

What you need to know before changing something: where the PSP's code is, how a field and a picture are made, how the port keeps
its pace, and how to test and measure. The game code itself is Hornet's; comments in `src/game/` explain each function as they did
there.

## The idea

Hornet has turned the game's program into C++, function by function. `src/game/` is that program. It works on the Saturn's memory
as the original did, so addresses such as `0x0605ad10` mean the same as in the original program. `src/sat/` is the machine around it.

The PSP version adds a host (`src/app/main_psp.cpp`), a renderer (`src/gfx/renderer_psp.cpp`) and faster versions of the busiest
functions. The rules, the physics and the times stay the original's: an optimisation has to give the same results.

| Where | What |
|---|---|
| `src/app/main_psp.cpp` | the start, each field's work, the pace, saves, the numbers on Select |
| `src/app/pad_map.h`, `input_psp.cpp` | buttons |
| `src/app/audio_psp.cpp`, `cd_stream.h` | the sound's output; the disc's music, read ahead by a thread |
| `src/app/far_control.h`, `pace.h`, `smooth_time.h` | how far the course is drawn; when 60 and 30 pictures a second are possible |
| `src/game/vfpu.*` | the vector unit |
| `src/game/poly_writers.h`, `code_06029` to `code_06032` | the functions that turn models into polygons on the screen |
| `src/game/smooth.*` | the pictures between two steps of the race |
| `src/gfx/renderer_psp.cpp` | the picture on the PSP's graphics chip |
| `src/gfx/poly_list.h` | the race's polygons on their way to the renderer |
| `src/gfx/fade_tag.h` | how a polygon carries its fading in a command of the Saturn's |
| `tools/psp/code_order.ld` | which functions lie side by side in memory |

`pad_map.h`, `far_control.h`, `pace.h`, `smooth_time.h` and `cd_stream.h` use nothing of the PSP's, so a program on a PC can test them.

## A field

The Saturn shows 60 fields a second. The machine runs the game until a field ends and calls `on_field` in `main_psp.cpp`. In order:

1. wait for the field's time, if the PSP is early;
2. read the buttons, feed the music and the sound;
3. if the game has made a new list of polygons, draw it (`psp_render_frame`);
4. set how far the course will be drawn.

A finished picture is shown by a thread of its own (`show_thread` in `renderer_psp.cpp`), at the first vertical blank after the
graphics chip is done with it. There are three buffers: one on show, one waiting, one to draw in. So a main thread that comes a few
milliseconds late to a field does not show on the screen.

The race steps every third field, 20 times a second. The game writes its scene at `0x0605ad10`: 0x05 is the title, 0x0f to 0x11
the start and the race, 0x13 the pause.

### The pace

The race steps 20 times a second. `game/smooth.cpp` draws more pictures than that: the cars and the camera between their last two
places, a third of the way each at 60. Nothing of the game is stepped more often.

The race must never slow down. When the PSP is late, these give way, in this order:

- **the distance** (`FarControl`): from 320 down to 144 units, at once when the car spins or the view swings;
- **the pictures between two steps** (`Pace`): from 60 a second to a steady 30, at worst to the original's 20 (`SmoothTime`);
- **pictures** (`psp_want_draw`): up to two in a row are left out. If that happens often, every second one is, steadily (`g_half`).

## From a model to the screen

1. **The polygon writers** bring corners to the screen, drop what cannot be seen and write a record of 24 bytes for each polygon to
   `0x0608ac20`, and its depth to `0x0606a4f8`. The four on the original's second processor and the four on its first are the same
   code here: `run_cached` and `run_clipped`. Cars go through `f_06032158` and `f_06031df4`.
2. **The sort** (`f_0602c494`) orders them by depth. There is no depth buffer.
3. **The commands** (`f_06007bcc`) make a list for the Saturn's first graphics chip, 32 bytes a polygon.
4. **`psp_rasterize_vdp1`** reads that list and prepares what the PSP's chip draws: `v1_list` walks it, `v1_texture` finds or
   converts the texture, `v1_quad` makes a strip of triangles.
5. **`psp_render_frame`** draws the background layers and `v1_draw` the polygons between them.

That is the original's way, and the code still has it. On the PSP a race takes a shorter one:

- **`poly::g_direct`** (`gfx/poly_list.h`): the writers put their polygons in a list of the port's own, `f_060078dc` sorts it, and a
  single command (`kMark`), which the Saturn's chip would skip, stands for all of them. `v1_polys` draws them where it meets it. No
  polygon goes through the Saturn's memory. `v1_quad_fast` does the quads that need one slice, most of them.
- **Kept models** (`Models` in `code_0602a.cpp`): the models of the course and the cars never change while a scene lasts. At its first
  use a model is taken apart into pieces of up to 60 corners in the vector unit's own numbers; from then on `dv_mesh` moves, projects
  and tests a piece in one go. `forget_models` empties the store at each change of scene. Build with `SPE_MODEL_CHECK` defined and
  every use is compared with the game's data.
- **Noted calls** (`call_model`, `models_now`): the walk over the course only notes which models it wants; they are drawn together
  afterwards. The walk and the drawing do not fit the instruction cache together.

The Saturn draws a polygon as lines between its left and right edge, so a texture bends in a way that two triangles cannot show.
`v1_quad` cuts it into as many slices as it takes to keep every dot within half a dot of its place.

Textures and palettes are kept from picture to picture. `v1_stale` asks the memory whether the game has written to one since. The
textures lie in the PSP's video memory, behind the three pictures (`kVideoTex`), in the order the chip reads them (`v1_blocks`): from
the main memory, line by line, reading them was most of its work in a race. What finds no room there goes to the main memory.

What a list needs for itself, its corners above all, exists twice (`g_v1_side`): the processor builds the next list while the chip still
draws the last picture.

A layer with a window (the best times that unroll over the demo race) is drawn once in each rectangle the window leaves
(`nbg_windows`). It goes to the slower way, line by line on the processor, only for flipped cells and for more than 16 colours.

### Fading in the distance

The game shows far parts of the course all at once. The PSP version draws further, and fades polygons over the last 31 units. The
writers give each polygon its four corners' opacity. On the original's way they note it in `g_fade`, and `fade_put` hides it in words of the command that the Saturn does not read.

## The vector unit

`vfpu.S` holds four loops: `dv_points` projects corners and says which are outside the screen, `dv_face` says which polygons face the
camera, and `dv_mesh` and `dv_mesh_face` do both for the kept models, the way to the camera included. Before the first use, `trial()` compares them with plain C. If they disagree, `vec::ready()` stays false and the integer code
runs: Select shows `vfpu off`. Keep both ways working.

The game's integer code and the vector unit round differently when a corner lies almost exactly between two dots: about 100 polygons
of 321,000 differ, by one dot. Nothing in the game reads these results back; only the picture depends on them.

It cannot run on a PC, so `tools/psp/vec2c.py` turns the assembled code back into C for the test programs. If you change `vfpu.S`:

- use instructions `vec2c.py` knows, or teach it the new one from the [vfpu documentation](https://pspdev.github.io/vfpu-docs);
- addresses for `lv.q` and `sv.q` must divide by 16;
- put no vector instruction into a branch's delay slot.

## Testing on a PC

`tests/psp/` has five programs that run the real code with made-up data. They need Linux, g++, Python 3
and pspdev, but neither a PSP nor the game.

```sh
cd tests/psp
make check
```

| Program | What it does |
|---|---|
| `race far z cars turn out.ppm` | a course with cars, from the models to a picture |
| `faces` | every polygon writer with random models, as checksums; `faces all` prints every polygon |
| `lists seed out.raw` | the renderer with random lists of commands |
| `buttons` | what the PSP's buttons do, and that Triangle reaches every view |
| `pace` | the choice between 60, 30 and 20 pictures a second, against made-up costs |

`make check` compares the vector unit with the integer code. It should end with "all right".

To see whether your change alters anything, compare with the version before it:

```sh
make                                              # yours, into build/vec
make HORNET=/path/to/the/older/copy O=build/old   # the older one
python3 check.py build/vec build/old
```

An optimisation must show no difference at all. The renderer needs no exact match with a real PSP: `soft_gu.h` only draws well
enough to compare.

These programs do not test the rest of the game. For that you need a PSP and the disc.

## Measuring on a PSP

Select shows averages over 60 fields:

| Line | |
|---|---|
| `speed` | 100 %: the race runs at its true speed |
| `fps`, `far` | pictures a second, the course's distance. `HALF`: every second picture is left out |
| `vfpu` | `on`, `off` (failed its trial), `-` (not used yet) |
| `busy` | the processor's load; `scene` is the word at `0x0605ad10` |
| `logic`, `draw`, `video`, `audio` | milliseconds a field, by part. `gpu wait` is time spent waiting for the graphics chip |

One field has 16.7 ms. Set `HORNET_PSP_PROFILE` to 1 in `main_psp.cpp` to write a more detailed line to `ms0:/hornet_prof.txt`
every 30 seconds.

What cost most, and is worth knowing before you start: memory the cache does not hold costs more than arithmetic; `double` is done in
software (write `1.0f`, not `1.0`); the instruction cache is 16 KB, and functions that work together must not throw each other out
of it (`code_order.ld` puts them side by side; a function it does not name lands elsewhere, which only costs time); each `sceGuDrawArray` is a system call, which is why `ge_draw` writes the chip's commands itself.

## Common changes

- **Buttons:** `PadMap::field`. The game has two buttons for the views, one for each direction; the PSP has only Triangle, so
  `view_round` in `code_0600c.cpp` starts again at the end. `tests/psp/buttons.cpp` checks both.
- **Another choice in the pause:** a flag in `PadMap`, what it does in `on_field`, `save_choice` and `load_choice` for `hornet.cfg`.
- **The distance:** `kFarMin`, `kFarMax20` (at 20 and 30 pictures a second) and `kFarMax60` in `main_psp.cpp`.
- **A function that is not ported yet.** The game has 1078 functions, 773 of them ported. The others are stubs that stop with their
  address. To port one, write it as `void f_0600abcd()` into the `src/game/code_*.cpp` of its address, and the stub goes away by
  itself. `tools/port/sh2dis.py` shows the original's code from your disc; `tools/port/draft.py` explains the rest.

## Things to keep in mind

- **Skipped pictures.** With `poly::g_skip` the writers do nothing. No state of the game may depend on what they write.
- **The cache.** What the graphics chip reads must be written back first, and not changed until it has finished (`psp_sync`).
- **`Side`.** With the vector unit, a model's corners stay outside the Saturn's memory. Code that reads them there has to call
  `side_out` first.
- **Two discs.** The music's thread has its own `ChdDisc`. The game's is used by the main thread alone.
- **Errors.** A fatal error, such as a function that is not ported, throws `sat::FatalError`, and `main` shows its text on the screen.

## Style

As the code around it. `.clang-format` holds the layout; use it for the lines you change (`git clang-format`), so that the files can
still be compared with Hornet's.
