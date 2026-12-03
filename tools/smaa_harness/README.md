# SMAA test harness

Runs the SMAA mod's real shaders (`mods/smaa/res/*.wgsl`) on synthetic test scenes in headless
Chromium (WebGPU on the software renderer), and scores the result against an antialiasing ground
truth. Lets a cloud session measure SMAA without the game, which needs the player's own game data
and a GPU.

It cannot say how SMAA looks in Dusklight. It says how the shaders behave on known inputs.

## State (what exists, what does not)

| Piece | File | Status |
| :-- | :-- | :-- |
| The two test scenes | `scenes.js` | **Done and approved.** Ray-traced from 3D shapes |
| Ground truth | `scenes.js` `renderReference`, `reference.js` | **Done.** 16x16 samples per pixel |
| Rendered data | `testdata/` | Committed (see below) |
| Running SMAA on the scenes and scoring it | `page.html`, `run.js` | **Done.** Runs the mod's real shaders, scores per zone, writes collages |
| Synthetic edge patterns with an exact truth | `synth.js` (`run.js synth=1`) | Done. Diagnosis tool: step edges, 1px and 2px lines at 8 angles and 4 sub-pixel phases |
| Publishing a results folder as a private page | `page_from_results.js` | Done. Results stay out of the repo |

`run.js` options: `flags` are set per variant in `page.html` (bit 0 geometric edges, bit 1 thin-line handling,
bit 2 diagonals); `dump=1` writes raw RGBA, edge and blend-weight buffers; `synth=1` uses `synth.js`.

## The scenes

`scenes.js` builds two 512x384 scenes from real 3D shapes, so colour, normal and depth always
describe the same surface (they come from the same ray hit).

- **A, the chart.** A tilted wall in four zones (light, mid-grey, black, isoluminant green), carrying:
  1px and 3px rod fans at 10 angles, rods of several lengths at about 6 and 45 degrees, rings, a sine
  wire, spheres from large to 3px, a dome half-buried in the wall, a rotated cube, and a low-contrast
  ring (luma step about 0.14, under the default threshold). Red on green is isoluminant: only depth
  and normals can find those edges.
- **B, the scene.** Sky, a checkered receding ground with a path, a gabled house (diagonal rooflines,
  painted windows and door), a tree, a receding fence, a pole with two sagging 1px wires, rocks,
  grass blades, far hills.

Inputs match what Dusklight gives SMAA (`docs/normal_buffer_portability.md`):

| Input | Format |
| :-- | :-- |
| colour | RGBA8, gamma-encoded, one sample per pixel, **no antialiasing** |
| normal | RGB10A2, view space, `n*0.5+0.5`, alpha 3 (=1.0) valid, 0 for sky |
| depth | Float32, raw reversed-Z, `NEAR / view-z` with `NEAR = 10`, sky = 0 |

View space is +X right, +Y up, camera looking down -Z (a camera-facing surface is `(0,0,1)`). SMAA
only takes dot products of two normals, so the handedness cannot change its result.

**Invented, not taken from the game:** the depth mapping (`NEAR / z`) and the lighting. SMAA's depth
threshold is a *relative* step in raw depth, so the mapping matters, most of all along receding
ground (scene B). Check Dusklight's real projection before trusting depth-threshold conclusions.

`render()` also counts hits whose normal faces away from the camera (`backfacing`); it must be 0.
It was not, once: the sine wire's distance field overestimated near its crests and the ray marcher
stepped through the surface.

## Ground truth

Each pixel is the plain average of a 16x16 regular grid of samples inside it: a box filter over the
pixel's area, in gamma space (the space the game and SMAA blend in). A box filter is the standard AA
target and what hardware MSAA computes; wider filters (Lanczos, Mitchell) blur on purpose and would
unfairly penalise SMAA's sharper output.

Measured distance of cheaper references from the 16x16 one (mean error in 0-255 levels, scene A /
scene B): no AA 1.80 / 0.83, 2x2 about 0.6 / 0.36, 4x4 0.19 / 0.15, 8x8 0.09 / 0.06. 2x2 is too
coarse; 4x4 leaves error on 1px lines; 16x16 costs about 30-60 s per scene once.

## Files

```
scenes.js        scene definitions, ray tracer, reference renderer, PNG writer
reference.js     renders the ground truth at several sample counts and prints convergence
page.html        WebGPU page that runs the SMAA shaders          (OLD scene: to be rewired)
run.js           serves the repo, drives the page with Playwright (OLD scene: to be rewired)
testdata/preview/        what the user approved, 2x nearest-neighbour: A/B colour, normals, depth,
                         and the ground truth
testdata/ground-truth/   A-16x.png, B-16x.png: the ground truth at 512x384, lossless RGBA8
```

Everything in `testdata/` regenerates from the code: `node tools/smaa_harness/scenes.js <dir>`
(0.4 s) writes the 2x previews, and `node tools/smaa_harness/reference.js <dir> 16` writes the
ground truth (about 90 s). `renderReference(scene, ss, [x0,y0,x1,y1], into)` patches one region of
an earlier result, which is identical to the same region of a full render.

## Running

Needs Node with Playwright (Chromium and Playwright are preinstalled in the cloud container).
`run.js` serves the repo root itself on a throwaway local port, because the page needs a secure
context and fetches the real shaders. Do not start a background server.

```
NODE_PATH=$(npm root -g) node tools/smaa_harness/run.js <out-dir> [key=value ...]
```

WebGPU in headless Chromium needs these flags (already in `run.js`): `--enable-unsafe-webgpu
--enable-features=Vulkan,WebGPU --use-angle=swiftshader --use-webgpu-adapter=swiftshader
--ignore-gpu-blocklist --enable-unsafe-swiftshader`.

## Next step

The thin-line and diagonal changes are in the mod (options `thinLineHandling`, `diagonalEdges`). Still open: a
parameter sweep (thresholds, local contrast, blend strength, search steps) on the new shaders; why geometric
edges score worse than luma alone; an in-game screenshot comparison with real textures, which these scenes cannot
measure.

## Real captures (next)

`mods/capture_tool` (see `docs/capture_tool.md`) exports real game frames: aliased colour, depth and
normals at the game's own resolution, and a ground truth made by averaging a much larger render of the
same frozen frame. A loader that scores SMAA on them is not written yet; it waits for the first captures
so it can follow the real file contents. Score SMAA's *change* relative to the aliased image and near
edges: the truth carries finer texture detail than the base capture, which no antialiasing recovers.
