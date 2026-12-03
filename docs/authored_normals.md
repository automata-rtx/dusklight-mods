# Authored normals (scene normal buffer) — consuming them, and how to A/B them

> **Reading guide.** This is mostly a record of how the authored-normal work was done and what it
> taught. For the current API and runtime behaviour, `docs/normal_buffer_portability.md` is shorter
> and authoritative. Still current and relevant to the released mods here: §2a (never flip a normal
> toward the camera), §5 (scene-pass layout), §7 (API surface), and §8.1–8.3, 8.5, 8.11 and 8.11a
> (debugging lessons, and why VBAO's AO hemisphere comes from geometry). Historical: §1, §3, §4,
> §4a, the commit table in §0, §8.4 and 8.6–8.10 and 8.12 (mostly Realtime Sun Shadows, which is
> unreleased), and §9 (whether a mod could build the buffer itself; settled when upstream shipped
> its own). Anything mentioning Graphics Hub, the Depth to Normal provider, a "Use Authored
> Normals" toggle, a reconstruction fallback, a Video setting, or `scene_pass_layout` as the call to
> use describes an earlier state of the tree.

**Status:** landed in the mods and **verified in-game** — the back-lit-character artefacts that
drove most of §8 are confirmed resolved (see §0). **The platform side is now UPSTREAM**: Dusklight
2.0 (GameService 2.0 / GfxService 1.3) ships the normal snapshot itself, with the attachment in
upstream aurora, and our fork is retired. Upstream's API is **not** the one our fork had — see §0
and §7 before assuming anything written here about "how a mod asks" still applies verbatim.

> **Cold-start readers:** read §0 first. It is the state of play — what is done, what is confirmed
> in-game, what is still open, and which debug views answer which question. §8 is the list of
> findings that each cost hours; read it before forming any theory about normals or shadows, since
> most of the obvious theories were tried and were wrong for reasons that are now written down.
> §9 answers "could a mod build this buffer instead, without the aurora change?" — including the
> one route that genuinely would work, why it is still the wrong build, and the upstream-drift
> notes (an `GfxDeviceInfo` ABI collision) that matter on the next re-platform.

The game's forward renderer can write its own **authored, interpolated vertex normals** into a
second RGB10A2 color attachment on the scene (EFB) pass, and the mod API exposes a per-frame
snapshot of it, which **every consumer reads directly** through GfxService 1.3's resolve pair —
set `GfxResolveDesc::normal`, read `GfxResolvedTargets::normal` (§7).

> **NAMING NOTE — parts of this document predate the current shape and still say "Graphics Hub".**
> When it was written, a provider mod (Graphics Hub's *Depth to Normal* half) took the snapshot,
> reconstructed a normal from depth where the snapshot had none, and republished the result as the
> `dev.automata.depth_to_normal` service, which every other mod imported. **That mod, that service
> and that A/B switch are all retired.** GfxService 1.3 hands the authored normals to any mod that
> asks, so VBAO and SMAA resolve the normals themselves and there is no provider, no
> per-mod "Use Authored Normals" toggle, and no Authored/Reconstructed/Difference debug view.
> Graphics Hub's other half lives on as `mods/deferred_fog`. The *reasoning* below — encoding,
> validity, the two-normals doctrine, the ABI history — is all still current; only the plumbing and
> the UI instructions are historical. Read anything naming Graphics Hub as "how it worked then".
>
> **A second thing is historical: the Video setting.** The fork gated the attachment on a
> user-facing **Video → Rendering → Scene Normal Buffer** switch, applied on the next launch.
> **Upstream has no such setting.** The buffer is created *on demand* the first time any mod asks
> for it, and is never turned off again for the life of the device. Anywhere below that tells you to
> flip that setting, or calls the buffer "off by default", is describing the fork.

**Nothing switches it on but a mod asking for it — and asking has a one-frame delay.** The first
`resolve_pass` that sets `GfxResolveDesc::normal` records the request; aurora creates the attachment
at the start of the *next* frame and that resolve returns `NULL`. From then on it stays on until the
device is torn down (`enable_normal_buffer()` sets `g_graphicsConfig.normalBuffer`, and
`resize_swapchain` re-creates the texture at the new size). So a null view means "not yet" at least
as often as it means "never", and a consumer must not treat the first one as a hard failure.

**Two things make it "never":**

| Blocker | Where | Can the user fix it? |
|---|---|---|
| **MSAA is on** (`msaaSamples != 1`) | `aurora/lib/webgpu/gpu.cpp` `enable_normal_buffer()`, and `lib/gfx/recording.cpp` `resolve_pass`, which does not even *record* the request | Not applicable today: the `v2.0.0` game build has no MSAA setting and always runs at sample count 1 |
| Adapter lacks WebGPU `CoreFeaturesAndLimits` (`g_hasCoreFeatures`) — the D3D11 / OpenGL ES compatibility renderers | same two sites | No |

MSAA matters more than it looks: today Dusklight never assigns `AuroraConfig::msaa` and aurora
normalises `0 → 1` (`lib/aurora.cpp:123`), so it is 1 in practice — but that is a default, not a
guarantee, and if the game ever exposes the setting, turning it on silently kills every normal
consumer. VBAO and SMAA therefore **name MSAA in their log line** when the sample count is >1
rather than blaming the renderer; see `kNormalLatchGraceFrames` in either mod.

Why it matters: a depth-gradient normal is a cross product of screen-space position deltas, i.e.
the flat face normal of each rasterized triangle — faceting is inherent to the method. Authored
normals are smooth by construction, which removes the faceting *at the source* rather than blurring
it away afterwards. The renderer-side design write-up, `docs/thin-gbuffer-normals.md`, exists only in
the retired fork repository `automata-rtx/dusklight-ao`; it is not in upstream.

---

## 0. State of play (read first)

**Platform: UPSTREAM.** `DUSKLIGHT_VERSION = v2.0.3` (`40457c6a`) in
`TwilitRealm/dusklight` — **GameService 2.0 / GfxService 1.4** (1.3 introduced the normal snapshot; 1.4 only appends the
texture handles), over upstream aurora `3227d76`, which carries the normal
attachment itself. No `DUSKLIGHT_SDK_STUB_URL` override: upstream's stub release is
version-independent and the SDK defaults to it. Game build and `.dusk` files are still always a
matched pair, in both directions (see §6). **There is nothing to switch on** — the buffer appears
the frame after a mod first asks for it (see the header).

**The fork is retired, and upstream's normal API is a DIFFERENT SHAPE than the one this document
was originally written against.** Same service version, three differences that matter:

| | fork (retired) | upstream (now) |
|---|---|---|
| how a mod asks | `svc_gfx->get_scene_normals(ctx, &GfxSceneNormals)` — its own vtable call | `GfxResolveDesc::normal` → `GfxResolvedTargets::normal`, through `resolve_pass` |
| when it snapshots | host-side every frame, whether or not anyone asked | on demand, and it **latches**: first ask enables it for the *next* frame |
| `sizeof(GfxResolveDesc)` | **unchanged** — a `bool` in the struct's tail padding | **8 → 12** — a `uint32_t` appended, *"not a bool to avoid using the previous padding"* |

**`get_scene_normals` does not exist upstream** — the vtable ends at `get_scene_target_layout`. And
the size growth means the incompatibility is **silent**: the host reads
`desc->struct_size >= sizeof(GfxResolveDesc) ? desc->normal : 0`, so a fork-built mod simply gets no
normals and disables itself. Rebuild every normal consumer against the current pin.

The rest of §0's history below predates this move; the *reasoning* in §2–§8 is unaffected, because
none of it depends on how the snapshot is requested.

### What landed, in order

| Commit | What |
|---|---|
| `9cd2ca9` | Second color target on every mod pipeline recorded into the scene pass (§5). Six sites. |
| `731dd44` | Platform pinned to `platform-gbuffer-test`. |
| `83e39f1` | Provider consumes authored normals + the A/B toggle, comparison debug views, basis diagnostic (§1). |
| `c27ab29` | Shadow mod consults the provider at **every** Normal Smoothing setting (§4a). |
| `44d4e18` | VBAO's "Normals" debug view shows what the AO actually consumes (§8.3). |
| `773e034` | Shadow mod's normal gate mirrors the shader's own condition (§4a, second round). |
| `915f92a` | **Boot-scene crash fix**: null stage info before `dKy_Indoor_check` (§8.4). |
| `311aa47` | Crash-symbolization runbook in `docs/mod-api-notes.md`. |
| `db1dff2` | Authored normals no longer flipped at silhouettes (§2a). |
| `5300789` | Bias uses the geometric face normal; terminator uses the shading normal (§8.6). |
| `9af4701` | `sin`-scaled normal offset (Holbert) + **Shadow Terms** debug view (§8.7). |
| `317111b` | Map comparison faded across the terminator band (§8.7). |
| `aa2c723` | **Receiver-plane fractional-sampling bias capped** (§8.8). |
| `38386e4` | Normal Smoothing pass deleted outright (§8.9). |
| `e50a1a9` | Re-platformed onto upstream `0fc05028`, which has no normal buffer — authored normals off across the board, provider reconstructing every pixel. **`main` independently landed the same retreat as `8695508`**, which is why the two branches conflicted on every platform paragraph. |
| `dcdaa23` | Re-platformed onto `platform-normals-test`, restoring authored normals; all six scene-pass pipelines moved to the scene-layout query, and the `GfxDrawContext::normal_format` guard deleted (§5). |
| `ca6b73a` | **Every camera-facing flip on an authored normal deleted** — provider (was 0.5) and VBAO/SSILVB (were −0.15). Re-pinned to the rebased platform, which also drops aurora's enlarged streaming buffers — harmless, upstream had already raised its own (§2a). |
| `3cbab91`–`8cc46b9` | AO occlusion hemisphere built from geometry, not the shading normal; the rejection plane made a 4-tap ±1 in both mods (§8.11, §8.11a). |
| `b426c4d` | Shadow map and `n·L` terms combined by multiplying visibilities instead of `max` — fixes the terminator glint (§8.12). |
| `(earlier)` | Re-pinned to the fork's **GfxService 1.3**. Our scene-layout fork deleted in favour of upstream's; `normal_format` accessor removed; `has_normal_attachment` is the new "does this build have authored normals" (§5, §7). |
| *(this change)* | **Re-platformed onto UPSTREAM Dusklight 2.0** (`c83ce89`), which ships its own GfxService 1.3 normal snapshot — a *different shape* from the fork's, and binary-incompatible with it (§0, §7). The fork is retired and both fork knobs are gone from `CMakeLists.txt`. VBAO and SMAA ported to the resolve pair, given lazy `layout.key`-keyed pipelines for the latch, and taught to name MSAA if it is ever the blocker. Build scoped to those two mods; the other five await porting or hook re-verification. |
| *(this change)* | Pin moved from the bare SHA `c83ce89` to the **`v2.0.0` release tag** (`e9b12054`) — five commits, **no `sdk/` diff at all**, so no ABI or header movement and no mod source change. Aurora moved `34dadd3c` → `7d4484a`, two RmlUi commits, nothing near the normal attachment. Deferred Fog's ten hook targets and the ten allowlisted source citations were each re-checked in the new tree and were unchanged. |
| *(this change)* | Pin moved from `v2.0.0` to **`v2.0.3`** (`40457c6a`). The sdk diff is `gfx.h` 1.3 → 1.4 (colour, depth and normal `WGPUTexture` handles appended to `GfxResolvedTargets`; the normal path is unchanged and resolve still accepts 1.3-sized structs), a new interpolation service, and `actor.h` using `MOD_DECLARE_SERVICE`. Deferred Fog's eleven hook targets were re-checked (none of their files changed) and the nine hand-verified `d_kankyo.cpp` citations were re-read in the new tree. Every mod now asks for GfxService 1.4. |

### Confirmed in-game by the user

- Authored normals reach **SSILVB** and visibly change its output.
- Authored normals reach the **shadow mod** (Receiver Normal view shows them) after `773e034`.
- **Coverage is green across the whole screen** — every visible pixel has an authored normal. Any
  theory that depends on missing coverage is dead.
- The normal buffer itself is **smooth** — confirmed against a faceted Shadow Factor in the same
  frame, which is what proved the faceting was downstream of the normal (§8.6).
- The startup crash is gone (later builds run).
- The **normal debug view is correct** after the camera-facing flips came out (`ca6b73a`, §2a).
- **The terminator glint is fixed** (`b426c4d`, §8.12) — reported from Debug View 15 as a
  specular-looking stripe where the red map term handed over to the green `n·L` term, and confirmed
  gone. That one was found *from the debug view alone*, which is the workflow §8.12 documents.
- **The wrongly-lit patches on back-lit Link are gone.** This was the long-running open question —
  patches on the boots, torso and lower tunic when back-lit. It closed across the run of changes
  from `5300789` onward: the two-normal split (§8.6), the `sin`-scaled normal offset (§8.7), the
  **fractional-bias cap** (`aa2c723`, §8.8 — the strongest single candidate, and the one that was
  arithmetic rather than inference: the term was contributing several hundred world units of flat
  bias against a ~150-unit-tall character), and the additive term combine (§8.12).

  No single one of those is attributable as *the* fix, because they were verified together. If the
  symptom ever returns, §8.8 is the first place to look.

### Open items

1. **Bias default retune.** `Normal Offset`'s units changed with `sin` scaling (`9af4701`) — it is
   now the grazing-incidence maximum, not a flat amount — and it is now the *only* normal-derived
   acne control since Normal Smoothing is gone. Needs a screenshot-driven pass, not guessed values.
2. If flat sunlit ground shows acne, `rpdb_max` (currently `0.02`) is the knob; the fractional cap
   `kMaxFractionalBias` (`0.001`) is deliberately tight.
3. ~~MSAA handling if MSAA is ever enabled~~ — **closed, and not by us.** Upstream makes MSAA and
   the normal buffer mutually exclusive: with `msaaSamples != 1` the buffer is never created, so
   there is no resolve to handle. All that remained was to stop *blaming the renderer* when MSAA is
   the reason a consumer sees no normals, which VBAO and SMAA now do. See §8.5. *(Normal-target precision is done — the buffer is
   `RGB10A2Unorm`, ten bits per axis, so the RGBA8 banding this item was raised against cannot
   occur.)*
4. **Everything in §0 "Confirmed in-game" was confirmed on a retired fork platform** — first
   `platform-gbuffer-test` (RGBA8), then `platform-normals-test` (RGB10A2). The findings should
   carry, since the encoding, coverage rule and basis are unchanged in upstream's version, but the
   first run on **upstream** is a re-confirmation, not a regression check. What is genuinely new
   upstream is the **latch** and the consequent pipeline rebuild (§7), so watch for a composite that
   never appears rather than one that appears wrong.
5. ~~**SMAA's `Normal Threshold` default (10%) was tuned against faceted normals**~~ — **done.**
   The default is now **5%** (~18°) precisely because authored normals have no interior facet steps
   to mask. The control is still live, so further exploration needs no rebuild.

### Debug views — which question each answers

**The first two rows are HISTORICAL** — they belonged to the retired provider mod and no longer
exist in any build (see the naming note at the top). The shadow-mod rows are current.

| View | Where | Answers |
|---|---|---|
| **Coverage** *(retired)* | Graphics Hub → Normal Controls | Does this pixel have an authored normal at all? (green/red) |
| **Authored / Reconstructed / Difference** *(retired)* | Graphics Hub | What do the two sources look like, and where do they disagree? |
| **Receiver Normal** (13) | Shadow mod | The normal the shadow bias *actually* uses this frame, as bound. |
| **Shadow Terms** (15) | Shadow mod | **Which term is shadowing each pixel.** Red = shadow map, green = attached `n·L`, yellow = both, **black = neither, i.e. reported fully lit**. This is the view that separates "the map missed an occluder" from "`n·L` misread the surface" — two bugs with identical symptoms. |
| **Shadow Factor** (2) | Shadow mod | The combined result only. **Cannot** distinguish the two failure modes; do not diagnose from it alone (§8.7). |


## 1. The A/B, in one switch — HISTORICAL

> **This whole section describes the retired provider mod's UI and does not exist in any current
> build.** There is no "Use Authored Normals" toggle and no reconstruction path to switch to: each
> mod asks for the normals in its own `resolve_pass` and, where the platform has no normal buffer,
> disables its normal-driven half instead. Kept because the *questions* it lists are still the right ones to ask
> when A/B-ing a normals change, and because it records what the A/B showed.

Everything below was live at runtime — no rebuild, no restart, no game-build swap.

**Mods panel → Graphics Hub → Depth to Normal:**

| Control | What it does |
|---|---|
| **Use Authored Normals** (default **on**) | The whole A/B. On = authored normals with per-pixel reconstruction fallback; off = the old depth reconstruction for every pixel, bit-for-bit the path that shipped before. Greyed out on a game build without the normal buffer. |
| **Normal Source** (read-only) | What actually fed the buffer on the last drawn frame. |
| **Show Normals** | The fullscreen diagnostic overlay, drawn at `FRAME_BEFORE_HUD` so nothing composites over it. |
| **Open Normal Controls** | Window with the debug-view and basis selectors (both are SELECT controls, which the host only renders in a window tab). |

Because the switch lives in the provider, flipping it changes what *every* consumer sees at once —
that is the intended lever. There is deliberately no per-mod normal source: a second source per
consumer would be four copies of the same fallback logic, and A/B-ing one effect at a time is done
by toggling that effect, not its normal input.

**Open Normal Controls → Debug View** (needs Show Normals on):

| Mode | Shows |
|---|---|
| **Service Output** | Exactly what consumers get this frame. The old behaviour of this overlay. |
| **Authored** | The thin g-buffer normal. Black where the pixel has none. |
| **Reconstructed** | The 5-tap depth-gradient normal. Always available. |
| **Difference** | Angle between the two, 0–45° as black → blue → green → yellow → red. |
| **Coverage** | Green where an authored normal exists, red where it falls back. |

Modes 1–4 render **both** normals in the same frame, so they compare the two sources without
touching the Use Authored Normals switch. That costs a second full-size `rgba32float` target and a
second normal computation per pixel; it is allocated only while such a mode is selected and
released as soon as it is not. Mode 0 costs nothing extra, and with authored normals off *and* no
comparison view up, the provider does not even request the normal snapshot — so the A/B is an
honest frame-time comparison too.

## 2. Reading the Difference view (the one real risk)

The authored normal arrives rotated by GX's concatenated **model-view** matrix (`nrm_mtx`), while
the reconstruction derives its view-space normal from the camera service's `view_from_proj`. Both
are then rotated to world space by `world_from_view`. These *should* be the same view basis, but
that has never been checked on a GPU.

- **Dark with bright creases along triangle edges** — correct. That is exactly the faceting the
  authored normal removes: the two agree on flat spans and disagree at facet boundaries.
- **Broad yellow/red across whole surfaces** — a basis mismatch, not a smoothness difference. Fix
  it with **Authored Basis** (As-is / Flip Y / Flip Z / Flip Y and Z) and report which one landed;
  the winning flip then gets folded into the shader as the default.

Note that no camera-facing guard is applied to the authored normal (see §2a), so a *global* sign
error would show up plainly rather than being masked on front-facing surfaces.

## 2a. Never flip an authored normal toward the camera — at any threshold

**This is the single most expensive lesson in this document. It was got wrong three times, each
time by weakening the test rather than deleting it.**

The reconstruction ends with `if dot(n, pos) > 0 { n = -n }`, forcing the normal toward the camera.
That is *required* there and nowhere else: a cross product of screen-space deltas has an *arbitrary
sign*. Nothing in the depth buffer says which way the surface faces, so the sign has to be invented,
and "toward the camera" is the only sane choice.

An authored normal is not in that position. It **already has a sign** — the one the artist gave it,
transformed by the model-view matrix — and the renderer writes it per draw, so a reverse pass over
two-sided geometry supplies the normals for the side it actually draws. There is no ambiguity left
for a guard to resolve, so a guard can only ever destroy information.

### Why any threshold seams

`dot(n, view_ray)` is **not a property of the surface**. The ray direction sweeps across the screen
under perspective, so on a large surface seen at a grazing angle the product crosses any fixed
threshold *along a line*, and every pixel past that line is negated. The result is a **hard seam
across geometrically flat ground**, worst where ground planes run to the horizon.

Moving the threshold moves the seam. It does not remove it.

### The three attempts

| Threshold | Reasoning at the time | What it actually did |
|---|---|---|
| `dot > 0` | "Copy the reconstruction's guard." | Negated the whole silhouette band. A smooth normal field crosses `dot = 0` *at the visual silhouette by construction*, and on low-poly geometry travels well past perpendicular first — an 8-sided cylinder reaches ~22°, `dot ≈ 0.37`. Showed as a wrong-coloured band hugging every silhouette that *widened and narrowed with camera angle*, and as the shadow mod's `n·L` inverting on curved back-lit features (nose tip, boot and tunic edges). |
| `dot > 0.5` | "Spare the silhouette band; flip only what is *clearly* inverted." | Same bug, seam relocated. Smaller region negated, still bounded by a hard view-dependent line. |
| *(none)* | An authored normal has no sign ambiguity. | Correct. |

The consumers repeated the mistake independently: **VBAO and SSILVB each re-applied their own guard
at `dot(n, view_vec) < -0.15`**, nominally for double-sided foliage. That fires *earlier* than the
provider's own 0.5, so it planted the seam nearer the horizon — precisely where ground planes are
widest on screen. It also never fired on the reconstruction path (already camera-facing), so despite
the general-sounding comment it only ever acted on authored normals.

All of them are now deleted. At the time, the four surviving flips in the tree were all on
cross-product reconstructions, which is the one case that needs them (Graphics Hub's and VBAO's
`reconstruct_normal` have since been removed with the provider):
`graphics_hub/reconstruct.wgsl` `reconstruct_normal`, `vbao/vbao.wgsl` and `vbao/composite.wgsl`
`reconstruct_normal`, and `realtime_sun_shadows/shadow.wgsl` `geometric_normal_at`.

### What about genuinely back-facing geometry?

The case the guards were written for largely does not arise: TP draws two-sided geometry as a
reverse pass, and that pass writes the normals for the side it draws, so a visible back face already
has a normal facing the viewer. Where single-pass two-sided geometry does leave a normal pointing
away, AO integrates over a hemisphere facing away from the screen on those pixels. That is the
accepted trade — it is local and rare, where the seam was global and on the most visible surface in
the game. SSILVB's *emitter* term shows the right way to handle it without a sign change: it
`clamp`s `dot(n, -l)` to `[0,1]`, so a back-facing emitter simply contributes nothing.

**Rule for the service:** it returns the surface direction with the game's own sign. Consumers take
it as given. A consumer that "corrects" it against the view re-creates this bug.

## 3. Coverage and the fallback

> **Historical in part.** Nothing reconstructs any more: pixels with alpha 0 get full visibility in
> VBAO, and SMAA skips the normal test there. There is no Coverage view. The coverage rule itself
> (normals are written exactly where depth is written) is current.

The renderer gates the normal write on **depth-writing draws** (`depthCompare && depthUpdate`), not
on opaque-only. That deliberately matches the depth buffer: the same set of pixels the depth
reconstruction already covered, depth-writing water included. Additive/blended effects that do not
write depth have no authored normal — and they were garbage in the reconstruction too.

`a < 0.5` in the snapshot's alpha means "no authored normal", and those pixels reconstruct
individually. The Coverage view is the direct readout: expect green over world geometry and
characters, red on sky (which is invalid anyway and drawn black) and on effects. The fallback
should be seamless, not a visible seam.

## 4. Verification order

> **Steps 1–3 describe the fork's Video-setting A/B and are HISTORICAL.** Upstream has no such
> setting: the buffer turns itself on the frame after a mod asks, and there is no way to take it
> away short of changing platform. The upstream equivalent of step 1–2 is below.

1. **Prereq.** Install the pinned upstream game build **and** fresh `.dusk` files as a matched pair.
   Deferred Fog failing to load outright is the symptom of getting this wrong: the GameService 2.0
   major bump refuses game-linked mods built against an older SDK.
2. **First frames.** Load a scene and watch the log. Nothing should warn about missing normals: the
   first resolve legitimately returns null and both mods wait out `kNormalLatchGraceFrames` before
   saying anything. A log line here (a warning from VBAO, an INFO line from SMAA) means the renderer has no
   core features; MSAA cannot be on in the `v2.0.0` build.
   **Then check the composites are still drawing.** This is the step that catches a pipeline built
   against the one-attachment pass and not rebuilt when the normal attachment latched on (§5, §7);
   the failure is silent in-game and looks like the mod doing nothing.
3. **Basis.** *(Historical — needs the retired provider's Difference view.)* Expect dark with bright
   creases; see §2 for how to read it if an equivalent view is ever rebuilt.
4. **Coverage.** Debug View = Coverage. Confirm the fallback regions are the expected ones.
5. **The payoff.** Overlay off, VBAO/SSILVB on a low-poly rock face or a character: the faceting
   the reconstruction produced should be gone, with no blur pass involved.
6. **Shadows.** Check the Receiver Normal debug view, then compare shadow quality against the
   buffer-off run.
7. **Everything at once.** VBAO/SSILVB + Realtime Sun Shadows + Deferred Fog + SMAA together — each
   pushes a draw into the scene pass, so this is where a missed pipeline surfaces.
8. **Perf.** Frame time with the buffer off vs on — the same install, so it is a clean A/B. Expect
   slightly more in the scene pass (one extra RGB10A2 target and a write per covered fragment), and
   less in the provider, which drops eight depth taps and two unprojections per pixel wherever an
   authored normal covers it.

## 4a. Realtime Sun Shadows had a second normal path

Found during the first in-game test: the shadow mod appeared not to use authored normals at all —
its Receiver Normal debug view still showed reconstructed normals and the Use Authored Normals
toggle made no visible difference, while SSILVB responded correctly.

The cause was **`Normal Smoothing` gating whether the provider was consulted at all**, not just
whether its output was blurred:

```cpp
const bool normalsWanted = smoothing > 0 && (...);   // ← the bug
```

At `Normal Smoothing = 0` the mod never called `get_frame`, bound no normal buffer, and
`world_normal_at` in `shadow.wgsl` fell through to its **inline 1px cross reconstruction** — a
second depth→normal path living inside the shadow composite that the provider work never touched.
And at the default of 4, the dense 32-tap bilateral blur flattens most of the authored-vs-
reconstructed difference anyway, so the toggle looks inert there too. Both readings of the symptom
had the same root cause.

Now the provider is consulted at **every** setting and Normal Smoothing is only post-processing:

| Normal Smoothing | Receiver normal |
|---|---|
| **0** | The provider's buffer bound directly — authored, unblurred, zero extra cost. |
| **> 0** | The same buffer, blurred by `normal_smooth.wgsl`. |
| *(provider unavailable)* | Inline 1px cross — now a genuine last-resort fallback only. |

Every failure path inside the normal setup degrades to the raw provider normal rather than to the
inline reconstruction, and the ping-pong blur targets are released when smoothing is 0.

**So: to see authored normals in the shadow mod, set Normal Smoothing to 0.** That is also the A/B
for whether the blur can be deleted outright — which is the next item.

### …and the gate was still incomplete (second round)

After the above, the Receiver Normal view showed authored normals but the **Shadow Factor** view
still did not react to the toggle at all. Two defects, both variants of the same mistake:

1. **The host gate did not mirror the shader's own condition.** `shadow.wgsl` reads the normal when
   `rpdb_enabled || slope_bias || normal_offset || attached_shadows`. The host only bound the
   buffer for `slopeBias > 0 || normalOffset > 0` — omitting **Receiver-Plane Bias** and
   **Attached Shadows**, which are *both on by default* and both read `n`. With Slope Bias and
   Normal Offset turned down to 0 — the natural setup once Receiver-Plane Bias replaces Slope
   Bias — the shader read `n`, found nothing bound, and fell through to the inline cross. The
   shadows ran on facet normals with no indication anywhere.
2. **The debug view forced the buffer on.** The gate began `debugMode == 13 || …`, so the Receiver
   Normal view bound the provider normal *even when the shadow path would not*. That is why it
   looked correct while the shadow term was unaffected — the view was reporting a normal the
   shadows were not using.

Both are fixed: the gate is now `normalConsumers && (mapReady || debugMode == 13)` with
`normalConsumers` mirroring the shader guard exactly, and the debug view no longer forces
anything. If every normal consumer is genuinely off, the view now honestly shows the inline
fallback.

**The rule this keeps violating, stated once:** a host-side "do I need to bind X" gate that
duplicates a shader-side "do I use X" condition will drift, and the failure is silent because the
shader has a fallback. When the two must be mirrored, say so at both ends — and never let a debug
view widen the gate, or it stops describing the thing it is supposed to diagnose.

### The same trap in VBAO's debug view

Swept for the same class of bug afterwards and found one more, in the debug view rather than in the
effect: **VBAO's "Normals" view always reconstructed from depth**, even while the AO pass itself was
consuming the provider's authored normal — its help text claimed it showed "the normals the
occlusion pass consumes", which was no longer true. It now makes the same choice `vbao.wgsl` makes
(provider normal when flags bit 3 is set, inline reconstruction otherwise), so it cannot claim a
source the AO is not using. (Since the provider was retired VBAO has no reconstruction fallback at
all; view 2 always shows the snapshot the AO reads.)

Checked and clean: SSILVB (hard service dependency, no inline reconstruction anywhere) and SMAA
(no normal debug view; its normal is an optional edge-detection input that stands in with the
colour snapshot). At the time, the only remaining inline depth→normal reconstructions were VBAO's
fallback for when the provider was absent, the shadow composite's last-resort cross, and the
provider's own. VBAO's fallback and the provider are gone now.

**Still to do, after verification** (deliberately not in the same push, so each reverts alone):

- ~~Delete `realtime_sun_shadows/res/normal_smooth.wgsl`~~ — **done.** The shader, both blur
  pipelines, the two full-res `rgba32float` ping-pong targets and their retire scheme, the compute
  payload and type, and the `normalSmooth` config var and UI control are all gone. The shadow mod
  binds the provider's normal directly. Its own header said it existed solely to smooth
  reconstruction faceting; authored normals have none, so it was pure cost — a dense 32-tap
  separable blur over the full screen — and it flattened the real curvature the bias could use.
- Retune the shadow mod's slope-scaled bias and normal-offset magnitudes. They were tuned against
  *blurred* normals; authored normals are smooth but not blurred, so they keep real curvature the
  blur was flattening. Expect both to want to come down.

## 5. The prerequisite that touches every mod

**A WebGPU render pass with two color attachments requires every pipeline drawing into it to
declare two color targets.** With the normal buffer on, the scene pass has two, or Dawn rejects the
draw on attachment count. Every stage that pushes draws (`SCENE_BEGIN`, `SCENE_AFTER_TERRAIN`,
`SCENE_AFTER_OPAQUE`, `FRAME_BEFORE_HUD`, `FRAME_AFTER_HUD`) lands inside that pass; there is no
exempt stage.

**Ask the service for the layout; do not rebuild it.** `get_scene_target_layout(…)` returns a
`GfxRenderTargetLayout` — one entry per attachment, each tagged with a `GfxAttachmentSemantic` — and
the SDK's inline `gfx_init_color_target_states` turns that into a `WGPUColorTargetState[]` with
every attachment the mod does not own already write-masked off. The released mods build their
scene-pass pipelines in the draw callback with `gfx_compat::scene_pass_layout_for_draw` and rebuild
them when `gfx_compat::scene_pass_layout_key` changes: VBAO's composites, SMAA's neighborhood blend
and Deferred Fog's fullscreen quads. The unreleased SSILVB and Realtime Sun Shadows still call the
older `scene_pass_layout` once and must be converted before they return (see
`docs/normal_buffer_portability.md`). The WGSL is unchanged — a fragment shader
returning a single `@location(0)` value is valid against a pipeline whose other targets are masked.

Two earlier versions of this section are worth remembering, because each shipped a silent failure.
The first told you to assemble the layout by hand from `g_deviceInfo.normal_format`, which is a copy
of the renderer's own logic and wrong the moment the pass changes shape; it came paired with a
per-draw guard comparing `GfxDrawContext::normal_format` against the device's, on a field the SDK
had stopped carrying, so the guard fired unconditionally and disabled every composite. The second
named upstream-1.2-era symbols (`get_pass_targets`, `GfxPassTargets`, `GFX_MAX_COLOR_TARGETS`) that
upstream then **renamed**; the compat header's `#if` went false, the whole tree compiled cleanly,
and every pipeline reverted to one colour target. Both are `normal_buffer_portability.md` §2 now,
and the second is why that header fails the build instead of guessing.

Offscreen passes from `create_pass` (shadow-map replays, the fog config-ID replay) stay
single-target: they render with the game's own pipelines, which the renderer builds from the
current pass.

**Any new mod pipeline recorded into the scene pass must take its layout from
`GfxDrawContext::layout` via `scene_pass_layout_for_draw`, and be rebuilt when the layout key
changes.**

## 6. Platform pin and rollback

`CMakeLists.txt` pins `DUSKLIGHT_VERSION = v2.0.3` at **upstream `TwilitRealm/dusklight`**. There
is no `DUSKLIGHT_SDK_STUB_URL` and no `DUSKLIGHT_AURORA_VERSION`; both were fork knobs and both are
gone. `cmake/FetchDusklight.cmake` is the stock template's, byte for byte.

**Moving off this pin in either direction is a matched-pair operation.** The base carries the
**GameService 2.0** major bump, so a game-linked mod (Deferred Fog) built against a 1.x SDK is
refused by this host and one built against this SDK is refused by a 1.x one. Service-only mods
(VBAO, SMAA) do not import GameService and are not affected by that bump. Changing platform means moving the pin *and*
rebuilding *and* installing the matching game build, with no overlap window where one set of `.dusk`
files works on both. No **source** change is needed either way: every authored-normal path goes
through `common/gfx_normal_compat.h` (which detects the two fields by member name) and the "is there
a normal buffer" question is answered by the scene layout's semantic tags, which simply list no
`GFX_ATTACHMENT_NORMAL` on a base without one.

**The cheap A/B is per-mod, not per-platform.** The fork had a Video setting for the buffer;
upstream does not (see the header), so to decide whether authored normals are the cause of
something, turn the *consumer* off — SMAA's `useNormalEdges`, or VBAO entirely — rather than trying
to take the buffer away.

## 7. API surface used

**All of it is upstream now** — GfxService 1.2 for the layout, 1.3 for the snapshot. Nothing here
is fork-local any more.

```c
/* 1.2 — scene pass layout, for building pipelines */
GfxService::get_scene_target_layout   /* -> GfxRenderTargetLayout */
GfxRenderTargetLayout::color_attachments[i].semantic   /* GFX_ATTACHMENT_NORMAL lives here */
GfxRenderTargetLayout::key            /* CHANGES when the pass shape does — rebuild on it */
gfx_init_color_target_states          /* inline SDK helper; write-masks off what you don't own */
GfxDrawContext::layout                /* the live layout, inside a draw callback */

/* 1.3 — the normal snapshot */
GfxResolveDesc::normal                /* uint32_t 0/1; request the per-frame normal snapshot */
GfxResolvedTargets::normal            /* single-sample snapshot, frame-valid, may be NULL */
```

**`layout.key` is not decoration.** Because the attachment latches on at runtime, the scene pass a
mod saw during `mod_initialize` is a *one*-target pass and the one it is recorded into a frame later
is a *two*-target pass. WebGPU rejects any pipeline whose target count disagrees with the pass, and
the rejection is silent in-game — the composite just stops appearing. Build scene-pass pipelines
lazily and rebuild them when the key changes: `gfx_compat::scene_pass_layout_for_draw()` and
`gfx_compat::scene_pass_layout_key()`, used by `ensure_composite_pipelines()` in `mods/vbao` and
`ensure_neighborhood_pipeline()` in `mods/smaa`. Upstream's own `mods/ao_mod` does the same thing
under the name `ensure_pipelines(ctx->layout)`, and it is the reference to copy.

**To ask whether this build has authored normals, scan the layout for a `GFX_ATTACHMENT_NORMAL`
semantic** — `gfx_compat::ScenePassLayout::has_normal_attachment` does exactly that. There is no
`normal_format` field on any struct any more. Two platforms had one and each produced a distinct
silent failure: an offset collision with upstream's `WGPUInstance`, and a per-draw guard that
compared a compile-time-absent field against a live value and disabled every composite. See
`docs/normal_buffer_portability.md` §2.1.

**`GfxResolveDesc::normal` is `struct_size`-policed, and that is the opposite of what our fork
did.** Upstream *appended* it as a `uint32_t` — its comment says "not a bool to avoid using the
previous padding" — so `sizeof(GfxResolveDesc)` grows 8 → 12 and the host can simply check
`desc->struct_size >= sizeof(GfxResolveDesc)` before reading the flag. Our fork instead hid a `bool`
in the existing tail padding so `sizeof` was unchanged, and gated the request on the *reply* struct
being 1.3-sized. Both are sound; they are not interchangeable, and a mod built against one gets no
normals on the other **without any error**. Initialise both structs from their `GFX_*_INIT` macros
and the current rule is satisfied automatically.

Snapshot contents: `rgb` = `normalize(mv_nrm) * 0.5 + 0.5`, the **view-space** authored normal;
`a` = 1.0 when the draw supplied a normal attribute, 0.0 otherwise. Ten bits per axis, which is what
keeps low-curvature surfaces from banding; the two alpha bits only ever carry the flag. Decode with
`normalize(texel.xyz * 2.0 - 1.0)` — **always renormalize**, since interpolation, quantization and
any MSAA resolve all denormalize it. The attachment is cleared to `(0,0,0,0)` on the frame's first
EFB pass and loaded on resumed segments, so a snapshot taken at `SCENE_AFTER_OPAQUE` holds every
opaque draw so far.

Coverage is exactly the depth buffer's: a draw writes a normal if and only if it writes depth. So a
normal snapshot and a depth snapshot always describe the same surface, and effects that only blend
over the scene (particle billboards, the game's projected shadow quads) cannot contaminate it.

### MSAA silhouettes — HISTORICAL; the case cannot arise on this platform

> **This entire subsection described the retired fork's renderer, and upstream made it
> unreachable.** The fork resolved the normal target through a hardware MSAA resolve
> (`g_normalBufferResolved`), so blended silhouette texels were a real hazard and `reconstruct.wgsl`
> grew a decoded-length test to reject them. Upstream aurora never creates the normal buffer unless
> `msaaSamples == 1` (`lib/webgpu/gpu.cpp` `enable_normal_buffer()`), so **MSAA and authored normals
> are mutually exclusive by construction**: there is no resolve, no averaging, and no blended texel
> to reject. There is also no `g_normalBufferResolved` and no `reconstruct.wgsl` — both went with
> the fork and the provider mod.
>
> Kept because the *analysis* below is the clearest statement of why an encoded normal must never be
> averaged, which is worth having if anyone ever proposes resolving one. Treat every line reference
> in it as pointing at code that no longer exists.

The fork's renderer resolved the normal target with a **hardware MSAA resolve**
(`g_normalBufferResolved`), which *averages* samples. For an encoded normal that is not a harmless
approximation — it produces directions that correspond to no surface at all:

| case | decoded value | length |
|---|---|---|
| one surface, full coverage | `n` | 1 |
| partial coverage vs cleared samples (fraction `k`) | `k·n + (k−1)` | far below 1 |
| silhouette shared by two surfaces | `(n1 + n2) / 2` | `cos(½ angle)` |

The design note in §12 of the renderer doc predicted "slight silhouette error… acceptable". In
practice it was neither slight nor confined to appearance:

- a **wrong-coloured rim** on every silhouette in the normal debug view (partial-coverage texels
  decode to a direction belonging to no real surface; at the time the camera-facing guard then
  flipped many of them as well, compounding it — that guard is gone, §2a, but the blend it was
  reacting to is what this section is about and the length test is what fixes it);
- the shadow mod's **attached-shadow term failing** on thin back-lit features — a nose tip, boot
  and tunic edges — because `n·L` computed from a blended normal can read as sun-facing, switching
  the term off exactly where it is needed.

**The validity alpha does not catch this.** It averages to `k`, so any pixel over half covered
still reads valid, and a two-surface pixel reads a fully confident `1.0`. That is why Coverage
showed green across the whole screen while the normals were wrong.

`reconstruct.wgsl` used the **decoded length as a confidence signal**: a texel written by one
surface decodes to unit length (10-bit quantization moves it well under 0.01), so anything below **0.92**
is a resolve average and is handed to the depth reconstruction instead, which is built for
silhouettes. Genuine curvature is untouched — adjacent samples a few degrees apart still measure
~0.999. With MSAA off every covered texel measures 1.0, so the check is inert.

After this change, silhouette rims show **red in the Coverage view** — that is the fallback working,
not a regression. The Depth to Normal status line reports the sample count so the MSAA state is
visible without leaving the game.

If the remaining reconstructed rim is objectionable, the renderer-side fix is to skip the hardware
resolve for normals and take a single sample (or the sample whose depth matches the resolved
depth) instead of averaging. That is an `aurora-ao` change.

**Precision is settled, not open.** `NormalBufferFormat` is already `RGB10A2Unorm`
(`aurora-ao lib/webgpu/gpu.hpp`), ten bits per axis, so the RGBA8 banding this paragraph used to
warn about cannot occur. §0 records it closed.

---

## 8. Findings that cost the most time

Each of these blocked progress for a long stretch. They are recorded with the **wrong theory** as
well as the right one, because the wrong theories were plausible and will re-suggest themselves.

### 8.1 A debug view is only trustworthy if it reads the buffer the effect reads

Hit **three separate times** in this work. Every time, a view showed one thing while the effect
consumed another, and the mismatch sent the investigation in the wrong direction for rounds:

1. The shadow mod's Receiver Normal view bound the provider normal *because the view asked for it*,
   while the shadow term itself had no buffer bound and silently used an inline reconstruction.
2. VBAO's "Normals" view always reconstructed from depth, while the AO pass consumed the provider —
   and its help text claimed it showed "the normals the occlusion pass consumes".
3. The Shadow Factor view shows `max(map, attached)` only. Two opposite bugs — the map missing an
   occluder, and `n·L` misreading a surface — produce *identical* bright pixels in it. Rounds were
   spent alternating between those two explanations before **Shadow Terms** (view 15) was built to
   separate them.

**Rule:** before diagnosing from a debug view, verify it samples the same resource the effect does,
under the same gate. If it forces a resource on that the effect wouldn't have, it is lying. And if a
view shows a *combined* result, it cannot diagnose which input failed — build the view that splits
them before theorising, not after.

### 8.2 Host-side "do I need to bind X" gates that duplicate shader-side "do I use X" conditions

`shadow.wgsl` reads the receiver normal when
`rpdb_enabled || slope_bias || normal_offset || attached_shadows`. The host bound the buffer for a
*narrower* condition, and `world_normal_at` has a silent fallback — so the mismatch produced no
error, just quietly wrong shading. This happened twice in a row:

- First the gate required `Normal Smoothing > 0`, so at 0 the provider was never consulted at all.
- Then the corrected gate still omitted **Receiver-Plane Bias** and **Attached Shadows**, which are
  *both on by default* and both read the normal. With Slope Bias and Normal Offset at 0 — the
  natural setup once Receiver-Plane Bias replaces Slope Bias — the shadows ran on facet normals.

Both conditions now carry a `KEEP MIRRORED` comment pointing at each other. **Adding a normal
consumer to the shader means adding it to `normalConsumers` in `mod.cpp`.**

Note the *other* capability gates in the shadow mod (`map_enabled`, `link_enabled`,
`contact_enabled`) are safe by construction: the host sets each uniform flag from the same variable
that chose what to bind, so there is one source of truth and nothing to drift. The receiver normal
was the only one where the shader re-derived the condition independently.

### 8.3 Symbolize crashes immediately; do not infer them from source

A startup crash cost two wrong "fixes" before the binary was consulted. The platform release ships
`debug.7z` containing `dusklight.pdb`; `llvm-symbolizer --inlines` turned the backtrace into an
exact inline chain in one step. Full runbook: `docs/mod-api-notes.md` → "Symbolizing a game crash".

The first wrong fix guarded `indoor_blocked()` with `draw_lists_ready()` on the assumption that it
meant "a scene exists". **It does not** — the draw lists are already populated on the logo scene
while the stage info is still null. Two independent pieces of state; the guard was inert.

### 8.4 Game accessors that are unguarded before a stage loads

`dKy_Indoor_check()` → `dStage_stagInfo_GetSTType(getStagInfo())` is
`return (pstag->field_0x0c >> 16) & 7;` with **no null check** (`d_stage.h`).
`dComIfGp_getStage()->getStagInfo()` is null until a stage loads, so it faults at address `0xc` —
matching `field_0x0c` exactly. The game never trips this because nothing of its own asks whether it
is indoors that early; a mod stage hook does, on the first frame the window appears.

**A fault address under ~0x100 is a null dereference at that struct offset.** Match it against the
header's field offsets to identify the object immediately.

### 8.5 MSAA is OFF — do not build theories on it (and if it were ON there would be no buffer)

A silhouette rim artifact was attributed to hardware MSAA resolve averaging normals. **Wrong.**
Dusklight never assigns `AuroraConfig::msaa`, and aurora defaults `0` → `1`
(`lib/aurora.cpp:123-124` on the current pin). No resolved normal texture is ever created. The
length-based rejection added for it lived in the retired provider's `reconstruct.wgsl` and went with
it.

**Since the move to upstream this is stronger than "MSAA happens to be off".** Aurora will not
create the normal buffer at all unless `msaaSamples == 1`, and `resolve_pass` does not even record
the request otherwise (`lib/webgpu/gpu.cpp` `enable_normal_buffer()`, `lib/gfx/recording.cpp`). So
MSAA and authored normals are mutually exclusive by construction: the moment MSAA is on there is no
normal texture to average. A normal-resolve artifact is therefore not merely unlikely — it is
unreachable. What MSAA *can* do is make a normal consumer look broken, which is why VBAO and SMAA
name it explicitly in their log line rather than blaming the renderer (see the header's blocker
table).

The distinguishing evidence was the user's: the artifact's **extent changed with camera position and
aim**. An MSAA resolve artifact would be a fixed ~1px rim. A view-dependent band is the signature of
a `dot(n, view) > 0` region — which led to 8.6.

### 8.6 The two normals do different jobs — never feed one to both

This is the single most important structural finding in the shadow mod.

- **Shading normal** (authored, smooth) — the `n·L` terminator, Attached Shadows, and the
  normal-offset receiver. Lighting quantities.
- **Geometric face normal** (from the depth buffer, `geometric_normal_at`) — Receiver-Plane Bias and
  the slope-bias `tan_t`. These solve the receiver's depth gradient *in light space*, a property of
  the triangle the pixel physically sits on.

Feeding the smooth normal to the bias tilts the comparison plane away from the real triangle by the
shading-vs-face angle, so every facet gets a systematically wrong bias — **per-facet patches in the
Shadow Factor with a perfectly smooth normal buffer**. That contradiction (smooth normals, faceted
shadows, same frame) is what proved it.

Authored normals *exposed* this rather than causing it: a depth-reconstructed normal **is** the face
normal, so the two uses coincided and the bug could not show. `normalSmooth` was an earlier partial
workaround from the same confusion — it traded bias banding at facet edges for bias error inside
facets, which is why no value of it ever looked right.

**Related:** the camera-facing guard was the same shape of error, twice over — a test that is right
for a face normal and wrong for an authored one, then "fixed" by retuning its threshold instead of
removing it. It is gone entirely (§2a).

### 8.7 Acne and light leaks are the same failure with opposite sign

A shadow-map comparison is only trustworthy where the surface faces the light. As it turns edge-on,
one shadow texel spans an ever-larger depth range, so the result is decided by bias error rather
than geometry. Too little bias there → acne; too much → leaks. **No setting of Bias, Slope Bias,
Normal Offset or Normal Smoothing can fix one without producing the other**, because they are two
ends of one broken input. This is why the tuning knobs felt like they were going in circles: they
were.

Fixes applied:
- `occlusion = max(map_occlusion * light_facing, 1 - light_facing)` — the map fades out exactly
  where it cannot be trusted, and `n·L` already dominates there, so nothing visible is lost. Cast
  shadows on lit surfaces (`light_facing = 1`) are completely unchanged. Monotone, so no seam.
- The normal offset was missing half of Holbert's method: it must scale by `sin(angle to light)`.
  A constant offset is simultaneously too small at grazing (acne) and too large head-on
  (peter-panning). **This changed what the Normal Offset number means** — it is now the
  grazing-incidence maximum.

### 8.8 The receiver-plane fractional-sampling term was larger than the geometry

The bug that best matches the long-running "improperly lit patches":

```wgsl
let cap = rpdb_max * map_size;                       // 0.02 * 4096 = 81.92
bias_uv = clamp(bias_uv, -cap, cap);
base_bias += (|bias_uv.x| + |bias_uv.y|) * inv_map_size;   // → up to 0.04
```

The term is derived from the **already-clamped** gradient. At grazing incidence the gradient sits
*at* the cap, so this added up to `2 × rpdb_max` = **4% of the cascade's light-space depth range as
a flat margin** — reintroducing as a constant precisely the explosion the clamp exists to prevent.
On a cascade covering ~25000 world units that is several hundred world units, against a character
roughly 150 units tall. **The bias was larger than the geometry it was biasing**, so a character's
own self-shadowing leaked straight through.

Why it evaded everything: it is scaled by `light_facing`, so it only fires on surfaces facing the
light — the up-facing boot tops, belt and tunic folds of a back-lit character, exactly where `n·L`
correctly abstains and the map works alone. And the constant `Bias` default is **2 world units**,
four orders of magnitude smaller, so moving `Bias` across its whole range did nothing.

Now taken over a half-texel and hard-capped at `kMaxFractionalBias = 0.001` (0.1% of the cascade
depth range).

### 8.9 Normal Smoothing is gone

Deleted entirely in `38386e4` — shader, both blur pipelines, the two full-res `rgba32float`
ping-pong targets and their retire scheme, the compute payload and type, the config var and the UI
control. It existed solely to hide depth-reconstruction faceting; authored normals have none. It was
a dense 32-tap separable blur over the full screen, and after 8.6 it was actively harmful, flattening
the curvature the shading normal carries.

### 8.10 Process notes

- **Do not ship a fix built on an unverified premise.** Two rounds were lost this way (the
  `draw_lists_ready` guard, the MSAA length check). If a premise is checkable in the source or the
  binary, check it before writing the fix — both of those were.
- **Verify the claim, not the plausibility.** `AuroraConfig::msaa` took one grep to disprove.
- **Read the user's observation literally.** "The affected area changes with camera position"
  discriminated between two theories instantly; it was in hand before the wrong fix was written.
- **CI is ~5 minutes for all 7 platforms.** A build that adds a diagnostic is cheap; a round trip
  through the user's testing is not. Prefer shipping the view that answers the question over
  shipping another guess.

### 8.11 A shading normal cannot define an AO hemisphere

**Symptom:** with the normal debug view correct and the seam gone, toggling *Use Authored Normals*
on still made SSILVB (bounce and probe off, so pure AO) *worse in one specific way* — shading got
smoother as expected, but **AO appeared on flat ground that has no occluder anywhere near it**.

**It is not a basis problem, and this is worth stating plainly because it looks like one.** The
provider's output really is world space: the authored normal arrives in view space and is rotated
out with the camera service's `world_from_view`; VBAO and SSILVB (in the provider era) rotated it straight back
with the same service's `view_from_world`. Those are exact inverses from the same struct in the same frame,
so the round trip is lossless to ~1e-7 — waste (two 3×3 rotations per pixel), never a visible
artifact.

**The cause is that the two normals do different jobs**, the same lesson as §8.6 but on the AO side:

- `ssilvb.wgsl:218` (`hh = (fbang + n)/PI + 0.5`) and VBAO's `carve_sample` map each sample's
  horizon angles into a 32-sector mask **centred on the normal angle `n`**. The normal therefore
  *defines the hemisphere* — it decides which directions are above the surface at all.
- A depth-reconstructed normal is perpendicular to the plane its own samples lie in **by
  construction**. Coplanar ground samples land exactly on the horizon and carve nothing. Flat ground
  is self-consistently unoccluded, for free.
- An authored normal is *deliberately not* perpendicular to its triangle — that is the entire point
  of a smoothed vertex normal. Tilt it by θ and the hemisphere tilts with it, swallowing the very
  plane the samples lie in. On TP's heavily smoothed low-poly terrain θ is easily 10–30°, which is
  θ/π of the slice: **3–5 of 32 sectors carved on a perfectly flat surface**.

**Fix:** keep the shading normal for the hemisphere and the cosine lobe — that is what buys the
smoothness — and reject samples that lie below the *geometric* plane, which is what actually
occludes:

```wgsl
if sp.w > 0.0 && dot(sp.xyz - pixel_position, geo_n) > 0.0 { ... }
```

`geo_n` is the face normal from depth: a **4-tap `geometric_normal_view`, character-identical in
both mods** — `vbao.wgsl` and `ssilvb.wgsl`. Keep it that way; see 8.11a for why the two copies
diverging is not a cosmetic difference. In the provider era it was **near-inert on the reconstruction path**, where the
shading normal was already a plane from depth and only the tap pattern differed, so the A/B across
*Use Authored Normals* changed the shading normal and essentially nothing else.

Three traps, all hit while writing that one line:

- `geo_n` must fall back to the **shading normal** when the cross product is degenerate, never to a
  zero vector. `dot(delta, 0) > 0` is false, so a zero `geo_n` rejects every sample and switches AO
  off entirely on those pixels — the opposite of "pass everything".
- The same applies to **NaN** from a degenerate normalize: every comparison against NaN is false, so
  it is the same silent AO-off. The guard is written `if !(len > 1.0e-12)`, negated so that NaN
  takes the fallback rather than sailing through.
- `geo_n` must be built from the **unbiased** centre position. SSILVB applied
  `pixel_position *= 1.0 - depth_bias` *before* calling `geometric_normal_view`, whose four taps are
  unbiased — leaving a spurious `depth_bias · P` offset along the view ray of 0.0040·z against a
  true one-pixel gradient of 0.0011·z. **3.7× the signal**, so the cross product measured the bias,
  not the surface. Build `geo_n` first, bias after.

### 8.11a The rejection plane must be the ±1 tap, not atyuwen's 5-tap

**Symptom:** with both mods at half res and slices, steps, black point and every other visible
setting matched 1:1, SSILVB held extremely thin mid-distance coverage that VBAO broke up — an area
reading solid in SSILVB looked *"almost half-res"* in VBAO, despite both being in half-res mode.

Everything else in the AO path is shared and was ruled out by direct comparison: MIP selection
during the march (`clamp(log2(max(dist, 1.0)) - 3.3, 0.0, 4.0)`), `load_sample_position`,
`calculate_neighboring_depth_differences` and its edge packing, `preprocess_depth.wgsl`, the
noise/jitter, the sector math, the denoise kernel, the composite shaping. Byte-identical or
algebraically identical.

The one real difference was the rejection plane introduced by 8.11: VBAO used `reconstruct_normal`
(atyuwen's 5-tap, taps at ±1 **and ±2** pixels) where SSILVB used the new 4-tap (±1 only).

**Why the tap radius matters here and not for shading.** At mid distance a thin feature is 1–2 chain
pixels wide, and the chain is half-res, so coarser again. A ±2 tap lands **both** far taps on the
background; atyuwen's side test then picks whichever side extrapolates most smoothly, which is the
background. `geo_n` becomes the *background's* plane, `dot(delta, geo_n) > 0` discards samples that
legitimately occlude the thin feature, and its occlusion breaks up per pixel — which through the
half-res upscale reads as lower resolution. A ±1 tap at least has a chance of straddling the
feature.

`reconstruct_normal` is not wrong; it is being asked the wrong question. Its wide taps are exactly
what make it **silhouette-robust for shading** — it is picking a stable plane across a
discontinuity. A per-pixel rejection plane wants the opposite: the plane of *this* pixel, however
small the feature it belongs to. (It was kept as VBAO's normal fallback for a while; that fallback no longer exists.)

**Rule:** the service returns a *shading* normal wherever the game supplied one. Anything asking
"is this direction above the surface" — an AO hemisphere, a shadow-map bias — must build its own
geometric normal from depth. The service header says so now.

### 8.12 `max` is not how you combine two independent visibilities

**Confirmed fixed in-game.**

**Symptom:** in Realtime Sun Shadows, a bright stripe like a **specular glint** running along the
light/shadow boundary on curved surfaces — reported from Debug View 15 as sitting exactly where the
red (map) region hands over to the green (`n·L`) region. Not at every shadow edge, which is what
made it look exotic.

The combine in `shadow.wgsl` was:

```wgsl
occlusion = max(map_occlusion * light_facing, 1.0 - light_facing);
```

Write it as `max(m·f, 1 − f)` and evaluate it for a pixel **fully inside a cast shadow**, `m = 1`:

| `f` (light_facing) | 1 | 0.75 | **0.5** | 0.25 | 0 |
|---|---|---|---|---|---|
| `max(m·f, 1 − f)` | 1 | 0.75 | **0.5** | 0.75 | 1 |

A **V-shaped dip to half darkness through the middle of the terminator band, inside a shadow**. At
the default Terminator Softness the band is ±0.1 in `n·L` — a few degrees of surface orientation —
so on anything curved the dip is a thin bright stripe following the terminator through a dark
region. It needs a cast shadow to *overlap* the terminator band, which is a much smaller set of
pixels than "every shadow edge": hence rare-but-common-enough.

**The fix is one line**, because the two terms are independent reasons not to receive sun —
something is in the way, or the surface is turned away — so the light that arrives is their
**product** and the darkening is one minus it:

```wgsl
occlusion = saturate(map_occlusion * light_facing + (1.0 - light_facing));  // = 1 - (1 - m) * f
```

Same endpoints (`f = 1` → `m`, `f = 0` → 1), no dip, and genuinely monotone in both inputs
(`∂/∂m = f ≥ 0`, `∂/∂f = m − 1 ≤ 0`) where `max` is not monotone in `f` at all.

**What made this survive so long** is the comment that defended it: *"at light_facing 0.5 the result
is 0.5 either way, so the fade is invisible."* Both halves of that are true — the terms really do
both equal 0.5 there, and the handover really is seamless — and the conclusion is still wrong,
because the *correct* value for a pixel that is both shadowed and facing away is 1.0. Two terms
agreeing on a number is not evidence that the number is right. The comment also claimed the
expression was "monotone in both inputs", which is false and checkable in one line of algebra.

**Rule:** when combining independent visibility/occlusion terms, multiply the visibilities. `max`
of occlusions is only correct when the terms are alternative *estimates of the same quantity*
(which is why `max` remains right for the Link cascade, and for folding in the Bend SSS term — both
are other measurements of "is something in the way").

## 9. Could a mod produce this buffer without the aurora change?

> **Historical.** Written while the normal buffer existed only in our fork. Upstream Dusklight 2.0
> now ships its own, the fork is retired, and statements below such as "the fork is deliberate" or
> "upstream still has no normal buffer" are about that time.

Investigated against **upstream `TwilitRealm/dusklight` HEAD `4504e5009`** (28 commits past our base
`76b56cd8`, which is a clean ancestor) — `docs/modding.md`, the whole `sdk/include/mods/` tree, and
aurora's GX code generator. Question: can a mod-API-only provider mod produce the authored-normal
buffer we currently get from the renderer, so the aurora/SDK delta could be dropped?

### 9.0 Verdict

| | |
|---|---|
| Does the mod API expose per-draw authored normals, MRT, or the game's geometry? | **No.** Nothing in GfxService 1.0 or 1.1 reaches a draw's vertex attributes or adds an attachment to a pass. |
| Is there *any* mod-only route to true authored normals? | **Yes, exactly one** — hijack GX's per-vertex lighting so the game's own shaders rasterize the normal as colour, into a replayed offscreen pass (§9.2). |
| Should we do it? | **No.** It is strictly worse on every axis that matters here (§9.3) and it does not remove the aurora fork (§9.4). |
| Is there a way to stop carrying the delta? | **Yes, and it is the plan — upstream it, then move the pin** (§9.5). Until then the fork is deliberate, and moving later costs one line. |

### 9.1 What the mod API actually offers

`GfxService` gives a mod four ways to touch rendering, and none of them can see a draw's normals:

- **`push_draw`** records a *mod-authored* pipeline into the current pass. Its vertex data comes from
  the mod's own `push_verts`/`push_indices`. `GfxDrawContext` does hand over `vertex_buffer` /
  `index_buffer`, but those are aurora's shared per-frame streaming buffers — the mod has no map of
  what the game put in them, in what layout, at what offset. Aurora decides that per draw while
  decoding GX display lists.
- **`create_pass` + `resolve_pass`** open an offscreen colour+depth pass (surface format, cleared to
  `(0,0,0,0)`) and snapshot it. This is how Realtime Sun Shadows renders its cascades.
- **Stage hooks** (`SCENE_BEGIN` … `FRAME_AFTER_HUD`) are timing points, not attachment control.
- **Present targets** (new in GfxService **1.1**, upstream commit `7305ef09b`) render a mod's own
  content into an *extra window or surface* alongside WindowService. Despite the name "external
  rendering" this has nothing to do with extra targets in the scene pass.

`GfxDeviceInfo` gained `instance` / `adapter` in 1.1; `GfxResolveDesc` / `GfxResolvedTargets` are
unchanged. **Upstream still has no normal buffer of any kind.**

The value we need — `mv_nrm` — exists only inside the *generated* GX vertex shader
(`aurora/lib/gx/shader.cpp:1022-1025`). Routing it anywhere is a shader-generator change, and the
shader generator is aurora.

### 9.2 The one route that does work: hijack GX lighting during a replay

GX computes per-vertex lighting from the authored normal, and aurora implements that faithfully
(`lib/gx/shader.cpp`, `build_light_source`):

```wgsl
lighting = amb;
for each enabled light {
    ldir = normalize(light.pos - mv_pos);   // aurora treats every light as positional
    attn = 1.0;                             // GX_AF_NONE
    diff = dot(ldir, mv_nrm);               // GX_DF_SIGN — signed, unclamped
    lighting += attn * diff * light.color;
}
out.cc0 = mat * clamp(lighting, 0, 1);
```

Set three lights very far along the view-space axes (`GXInitLightPos` takes view-space coordinates,
so `ldir` is the axis to within `|mv_pos| / D`), give them colours `(k,0,0)`, `(0,k,0)`, `(0,0,k)`,
set the ambient register to `(a,a,a)` and the material register to white, with
`GXSetChanCtrl(GX_COLOR0A0, enable, GX_SRC_REG, GX_SRC_REG, lightMask, GX_DF_SIGN, GX_AF_NONE)`:

```
out.cc0 = a + k * mv_nrm
```

With `k = 127/255`, `a = 128/255` that is **the same encoding the g-buffer writes**, in the same
space, at the same 8-bit precision, and it never trips the `clamp`. Interpolation is equivalent:
encode is affine, so interpolating the encoded value equals encoding the interpolated normal, and
consumers renormalize on read anyway. Point the last TEV stage's colour output at `RASC`
(`GXSetTevColorIn(stage, ZERO, ZERO, ZERO, RASC)` + `GXSetTevColorOp(..., GX_TEVPREV)`) and the
framebuffer receives the encoded normal.

The plumbing all exists on our side already:

- `DEFINE_HOOK(GXCopyTex, …)` and `DEFINE_HOOK(GXSetCullMode, …)` in Realtime Sun Shadows prove GX
  entry points are hookable **and** callable from a mod (`dolphin/gx/GXLighting.h` declares the
  whole lighting API, and aurora implements it in `lib/dolphin/gx/GXLighting.cpp`).
- The injection point is a **pre-hook on `J3DShape::drawFast`** — after the material has loaded its
  GX state, before the shape streams vertices. Deferred Fog already holds that hook, and Realtime
  Sun Shadows already holds `J3DMatPacket::draw`.
- The replay itself is the shadow mod's existing mechanism: `create_pass(w, h)` at render resolution
  with the main camera, then `dComIfGd_drawOpaListBG/DarkBG/Middle/…()`, then `resolve_pass(color)`.
- Validity needs no extra channel: a unit normal can never encode to `(0,0,0)` (that would be
  `n = (-1,-1,-1)`, length √3), and the offscreen pass clears to `(0,0,0,0)`, so "decoded length ≉ 1"
  *is* the validity test — the same length test §8.5 left inert would become the live one.

So the idea is sound, not hand-waving. It is still the wrong thing to build.

### 9.3 Why it is worse in practice

1. **It costs a second full opaque replay every frame.** Not a cheap one: the normal buffer must
   cover every visible surface at full resolution, so none of the shadow mod's levers apply — no
   light-column culling, no `casterMinTexels`, no staggering, no reduced map size. It is ~1× the
   main scene's geometry walk and vertex streaming, added to the **game thread**.
2. **It runs straight into the per-frame streaming budget**, the one whose overflow is an
   unconditional `abort()` (`ByteBuffer::resize`) — the v1.6.0 instant-crash-to-desktop. See
   `docs/unreleased/realtime_sun_shadows.md`. The renderer-side buffer streams *zero* extra vertices: it writes one
   more 4-byte value per fragment already being rasterized.
3. **Alpha-tested cutouts.** Forcing the colour path is safe; the alpha path is not. Leaves, grass,
   chains and ladders need their texture alpha test intact, and TP materials vary in which stage and
   map supply it. Get it wrong and foliage becomes solid quads in the normal buffer — wrong normals
   over exactly the geometry AO and shadows care most about.
4. **Coverage is strictly worse.** The renderer gates the normal write on `depthCompare &&
   depthUpdate`, so coverage matches the depth buffer *by construction*, including depth-writing
   transparencies. A replay only covers what the replayed lists contain; direct GX drawers (the
   grass/flower packet list is called out in the shadow docs) and anything outside those lists write
   whatever their own TEV state produces — garbage in the normal target unless individually handled.
5. **State leakage.** The shadow mod already has an open item to widen GX save/restore around its
   replays. This proposal hijacks channel control, eight light objects, and TEV stage state per
   shape, and must restore all of it. That is a much bigger blast radius on the same known-fragile
   seam.
6. **The provider becomes deeply game-linked.** Depth to Normal's normal path is service-only today.
   This would couple *the thing every other mod depends on* to J3D internals and TP's material
   conventions — the exact ABI treadmill CLAUDE.md tells us to keep the provider off.
7. **More code, in the hardest place.** The renderer delta is ~90 lines of additive aurora code plus
   five `struct_size`-guarded SDK fields. The mod version is a per-material state machine over TEV,
   lighting and alpha, plus a replay, plus a budget story.

### 9.4 It would not remove the aurora fork

`aurora-ao` historically carried **two** deltas, and the thin g-buffer was only one of them. The
other was the enlarged per-frame streaming buffers (Index 4 MB, Vertex 16 MB, Storage 16 MB), which
existed because the shadow mod's replays overflowed the aurora sizes **of the time** (Vertex 3 MB,
Index 1 MB); upstream has since raised both itself, so that delta is retired. Adding a second full-scene
replay would need *more* headroom, not less, so the trade bought nothing on the axis it was proposed
for.

**As of the current pin that second delta is gone** — the rebased branch is upstream aurora plus the
normal target and nothing else, so the buffers are back to 5 / 2 / 8. That does not revive this
proposal (it makes the headroom argument worse, not better), but it does mean the shadow mod's
cascade replays are running on stock sizes again; see CLAUDE.md's ABI pin.

### 9.5 The plan: upstream the delta, then move the pin

> **DONE — and not by us.** This section is kept because the *prediction* it made is worth
> checking against what happened. Upstream shipped its own equivalent (GfxService 1.3's resolve
> pair, plus the attachment in upstream aurora), `DUSKLIGHT_VERSION` moved to
> `TwilitRealm/dusklight`, and the fork is retired. Two halves of the prediction to grade:
>
> - **"Moving costs one line" — RIGHT about the shims, WRONG about the total.** The pin bump really
>   was free: `gfx_normal_compat.h` detects by member name, so it never noticed that upstream's
>   `normal` is an appended `uint32_t` where ours was a `bool` in tail padding, and
>   `gfx_scene_pass.h` reads the live layout either way. But upstream's snapshot **latches**, and no
>   compile-time shim can absorb a runtime behaviour change: every scene-pass pipeline had to become
>   lazy and keyed on `layout.key`. **That is the lesson to carry forward** — a compatibility layer
>   protects you from a changed *declaration*, not from changed *behaviour*.
> - **"A compatible equivalent lands there" — yes, but not a merge of ours.** Upstream solved the
>   same problem a different way, and the two are binary-incompatible in the silent direction (§0).
>   Do not assume a future upstream feature that matches ours by name matches it by shape.

**The original plan, as written:** we ran our own fork because it was the only build that provided
authored normals; the plan was to offer the change upstream and, once a compatible equivalent landed
there, move `DUSKLIGHT_VERSION` to upstream and stop carrying a fork at all. (This document is ours
and was never part of that PR — what would have been offered upstream is the platform change, not
these notes.)

The change was small, additive, off by default, and useful to any aurora consumer:

- **aurora** (`encounter/aurora`): `AuroraConfig::enableNormalBuffer` → optional second colour target
  + the `@location(1)` write. Documented end to end in the fork's `docs/thin-gbuffer-normals.md` (not in upstream).
- **Dusklight** (`TwilitRealm/dusklight`): the appended `struct_size`-guarded SDK fields (now just
  two, at GfxService 1.3 — upstream already shipped the scene-target-layout half itself), which
  is exactly the shape of change GfxService 1.1 already made for present targets. We carry it as
  GfxService **1.3**; upstream would assign whatever minor is next for them.

That removes the fork properly and leaves every consumer mod unchanged, whereas §9.2 removes nothing
and makes the provider fragile.

### 9.6 Upstream drift since our base (rebase notes)

Checked while investigating; relevant whenever we re-platform.

*(Hashes in the two bullets below are from the ORIGINAL investigation, against base `76b56cd8` and
upstream HEAD `4504e5009`. They are kept because the lessons are live; the platform has since moved
all the way to **upstream `v2.0.0`** — so do not treat any hash here as a current pin. "Drift since
our base" is also a question that no longer has a fork in it: we ARE on upstream now, and the
equivalent question at each re-platform is just "read the new SDK header".)*

- **The ABI collision that ended the first fork — and what NOT to do about it now.** Upstream
  appended `WGPUInstance instance; WGPUAdapter adapter;` to `GfxDeviceInfo`, in the same slot where
  our first fork appended `WGPUTextureFormat normal_format;`. That is what made fork-built mods read
  a live pointer as a texture format and silently draw nothing.

  **Do NOT resolve this by re-appending `normal_format` after upstream's fields.** An earlier
  revision of this section said exactly that, and it is the wrong lesson: the field is now **gone in
  every form**, and nothing should bring it back. Presence of the buffer is detected by finding a
  `GFX_ATTACHMENT_NORMAL` semantic in `get_scene_target_layout` — see §7.

  **Upstream's own answer to the same problem is different from the fork's, and is now the one that
  matters.** The fork tucked `normal` into `GfxResolveDesc`'s existing **tail padding** so `sizeof`
  was unchanged, and gated the request on `GfxResolvedTargets` being large enough to carry the
  result back. Upstream instead *appended* a `uint32_t` — "not a bool to avoid using the previous
  padding" — growing `sizeof(GfxResolveDesc)` 8 → 12 so an ordinary `struct_size` check polices it.
  Both are sound; they are not interchangeable, and a mod built against one silently gets no normals
  on the other. If a struct ever needs extending again, upstream's is the pattern to follow — and
  still do not append to `GfxDeviceInfo`, which is the struct that collided.
- **SDK source renames that touch our three game-linked mods** (`7305ef09b`):
  `mods/hook.hpp` → `mods/svc/hook.hpp`, and `mods::hook_add_pre/add_post/replace(svc_hook, fn)` →
  `mods::hook::add_pre/add_post/replace(fn)` (the service argument is now an optional overload).
  We already use the `mods::` namespace, so `dusk::mods::` → `mods::` costs us nothing. (Deferred
  Fog uses `mods/svc/hook.hpp` with `mods::hook::add_pre/add_post(svc_hook, fn)`.)
- **New and free if we want it:** an `fmt` feature with `mods/svc/log.hpp` formatted logging, UI
  toasts (`push_toast`), WindowService, and GfxService present targets.
