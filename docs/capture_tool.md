# Capture Tool (development only)

`mods/capture_tool/`, id `dev.automata.capture_tool`. **Never released.** It exists so a cloud session
can measure SMAA on real game frames, which need the player's game data and a GPU. It is built only
with `-DDUSK_BUILD_CAPTURE_TOOL=ON` (off by default, on in the CI of the `SMAA-captures` branch), so a
normal build and a merge to `main` cannot ship it.

It is **game-linked**: it calls `aurora_set_timescale` and `VISetFrameBufferScale`, which the Windows
link stub exports. Built against `v2.0.3`, it needs GfxService 1.4 (the scene textures themselves).

## What it saves

For each capture, into `captures/` in the mod's data folder (the full path is logged and shown in the
tool's window). `NNN` is the capture number, three digits.

| File | Contents |
| :-- | :-- |
| `capNNN-color.png` | The scene colour at the chosen size, **aliased**: exactly what SMAA reads |
| `capNNN-depth.png` | Depth, exact float bits stored losslessly (see `-info.json`) |
| `capNNN-normal.png` | Normals, exact RGB10A2 bits stored losslessly |
| `capNNN-truth.png` | The ground truth: the same frame rendered *k* times larger, each *k*×*k* block averaged into one pixel |
| `capNNN-Kx.png` | The large render itself, only with Keep Full Frame on. K is the multiplier actually used |
| `capNNN-depth-view.png`, `capNNN-normal-view.png` | Viewable versions, for looking at |
| `capNNN-info.json` | Sizes, formats, the scale and multiplier used, the freeze check, any error |

"Scene colour" is the snapshot at `GFX_STAGE_SCENE_AFTER_OPAQUE`: before translucents, bloom and the
HUD, at the game's internal resolution, not downscaled. The numbers never overwrite: a new capture takes
the highest `capNNN` already in the folder plus one, and claims it by creating `capNNN-info.json`.

## Using it

1. **Turn SMAA and VBAO off.** Their effects composite at the same stage and, depending on hook order,
   can end up in the capture.
2. Frame the shot, open the tool (Mods window, Capture Tool, Open Capture Tool), pick a resolution,
   press **Capture**, and close the menu during the countdown.
3. The game freezes (it keeps drawing, nothing moves) for a few seconds, then everything is put back.
   Copy the files out of the folder.

## Settings

| Setting | Meaning |
| :-- | :-- |
| Resolution | Auto is the display's own size. 720p, 1080p, 1440p, 4K set the image *height* (720, 1080, 1440, 2160); the width follows the window's shape (an ultrawide window gives a wide image). No cropping, and the window is never touched |
| Countdown | Seconds before the freeze, so the menu can be closed. 0 is immediate |
| Ground Truth | On: also render the frame much larger and average it down. Off: only the normal capture (a good first test) |
| Max Multiplier | The most times larger, per axis, the large render may be. 8 is 64 samples per pixel. The largest whole number up to this that fits is used |
| Max Megapixels | A memory limit for the large render. Lower it if capturing ever stutters or crashes the game |
| Keep Full Frame | Also save the large render before averaging. A very large file; for checking the averaging |
| Restore Scale | The Internal Resolution setting to return to. 0 is Auto, which the tool assumes you use |

## How the multiplier is chosen

Whole numbers only, from Max Multiplier down to 2, taking the first *k* where:

1. the base width and height times *k* each fit the GPU's maximum texture size (read from the device);
2. the enlarged frame stays under Max Megapixels;
3. after setting the scale, the game's frame comes out exactly *k* times the base in both axes (the tool
   adjusts the scale up to three times; if it still does not, it tries a smaller *k*).

If none works the ground truth is skipped, the reason is in `-info.json`, and the normal capture is
still saved. Odd and even multipliers are equally good: on the harness scenes the error falls smoothly
with *k* (`tools/smaa_harness`). A non-whole ratio would blur, which is why it is never used.

## How it works

One state machine, ticked from the scene stage hook so every step sees the frame it waits for:
countdown, freeze (`aurora_set_timescale(0)`: the game runs zero simulation ticks but still draws every
frame, `src/dusk/game_clock.cpp`), probe the size-to-scale relation (`VISetFrameBufferScale(4)`), set the
base size, arm (colour, depth, normals; the normal snapshot latches, so it arrives a frame or two after
the first request), copy, map, save, choose *k*, set the enlarged size, copy colour, average, save, return
to the base size, take a second colour capture as a **freeze check** (its difference from the first is in
`-info.json`), then restore the scale and the time scale.

- The GPU copy is `copyTextureToBuffer` from the 1.4 texture handles, in 64 MiB bands (one read buffer is
  limited to 256 MiB). Buffer mapping uses `AllowSpontaneous` callbacks; the host processes events each
  frame.
- PNG encoding and file writing run on one background thread of the tool's own. `png_writer.cpp` is a
  small encoder with its own deflate (no compression library is available to mods).
- Every step has a timeout; failure, cancel, the scene stopping to draw (a watchdog in `mod_update`) and
  `mod_shutdown` all restore the resolution and the time scale.
- It refuses to start if the time scale is not 1 (turbo or a custom speed) or a capture is running.

## Known limits of the ground truth

- **Texture sharpness.** At a larger size the game samples finer texture levels, so textured surfaces
  carry more detail in the truth than in the base capture. No antialiasing recovers that. Score SMAA's
  change relative to the aliased image, and near edges.
- **Fixed-pixel items.** Anything drawn at a fixed pixel size (some thin lines, particles) does not
  scale with the resolution and will look fainter in the averaged truth.
- **Anything not frozen.** The freeze check in `-info.json` says whether anything moved.

## Tests

`mods/capture_tool/test/` holds `png_test.cpp` + `png_verify.js` (the encoder against Node's decoder,
pixel for pixel) and `logic_test.cpp` (numbering, multiplier choice, the box average). They are not built
by CMake; the build lines are in each file's header. The GPU, freeze and resolution parts run only in the
game.
