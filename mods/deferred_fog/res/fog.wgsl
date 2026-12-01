// Deferred Fog: fullscreen re-application of the game's fog after other mods' screen-space
// composites (AO, shadows).
//
// Follows aurora's generated fog code. With reversed-Z (1 = near):
//     fogF = clamp(a / (b - (1.0 - z)) * range_mul - c, 0.0, 1.0)
// then one of five curves, then mix(pixel, fogColor, fogZ). The only per-fragment input is depth,
// which the scene depth snapshot holds, so each pixel gets the fog of the surface that owns its
// depth. The (a, b, c) coefficients come from mod.cpp through the same BP-register quantization
// the game's fog goes through (src/fog_math.h). Differences from aurora: range_mul is computed per
// pixel from the full-target uv, where aurora bakes a per-column LUT over the render viewport (the
// two agree when the world viewport spans the target), and orthographic fog is treated as
// perspective.
//
// Blending: (SrcAlpha, OneMinusSrcAlpha) on colour with fogZ in alpha reproduces aurora's mix();
// alpha is left untouched (Zero, One), as forward fog leaves it.
//
// Sky pixels are skipped: the sky lists draw before the suppression scope opens and keep their own
// forward fog. A pixel is the sky's when its raw depth is 0 (cleared) or still equals the sky-depth
// snapshot mod.cpp takes when the scope opens (see is_sky).

// GX fog range adjustment ("XFog"; see FogRangeAdj in mod.cpp): a per-column multiplier on the fog
// term, applied before the start-Z bias c is subtracted, because a pixel near the screen edge is
// further from the eye than a centre pixel with the same Z.
struct FogRange {
    center: f32,    // centre column in NDC x (2 * center / viewport_width - 1)
    _pad0: f32,
    _pad1: f32,
    _pad2: f32,
    k: array<vec4f, 3>,  // the 10 range constants, pair-swapped and scaled by 1/64 as aurora does;
                         // entries 10 and 11 repeat entry 9
}

struct FogUniforms {
    color: vec4f,   // fog colour (rgb; a unused)
    a: f32,         // decoded fog coefficients, see above
    b: f32,
    c: f32,
    fog_type: u32,  // low 3 bits of GXFogType: 2 LIN, 4 EXP, 5 EXP2, 6 REVEXP, 7 REVEXP2.
                    // 0x10 = apply range adjustment (GXFogType's own 0x08, orthographic, is
                    // masked off).
    debug_mode: u32, // 1 = output the fog factor as grayscale (unblended pipeline)
    _pad0: f32,
    _pad1: f32,
    _pad2: f32,
    range: FogRange,
}

// fs_mixed, used whenever the replay ran: the replay buffer, made by redrawing the opaque lists
// offscreen, says per pixel how to fog it (read_stamp). Most pixels carry the fog amount aurora
// itself computed for the surface there, and the configuration whose colour to mix in; the rest
// carry a configuration to compute the fog from depth with.
struct MixedFogEntry {
    color: vec4f,
    a: f32,
    b: f32,
    c: f32,
    fog_type: u32,
}

struct MixedFogUniforms {
    configs: array<MixedFogEntry, 8>,
    count: u32,
    debug_mode: u32, // 1 = combined fog factor, 2 = config-ID visualization, 3 = replay coverage
    fallback_index: u32, // config for pixels the ID replay could not stamp (see stamped_index_at)
    _pad1: f32,
    range: FogRange, // shared by every config; each config opts in via its fog_type bit 0x10
}

@group(0) @binding(0) var scene_depth: texture_2d<f32>;
@group(0) @binding(4) var sky_depth: texture_2d<f32>;
@group(0) @binding(1) var<uniform> uniforms: FogUniforms;
// fs_mixed only:
@group(0) @binding(2) var config_ids: texture_2d<f32>;
@group(0) @binding(3) var<uniform> mixed: MixedFogUniforms;

struct VertexOutput {
    @builtin(position) position: vec4f,
    @location(0) uv: vec2f,
}

@vertex
fn vs_main(@builtin(vertex_index) index: u32) -> VertexOutput {
    var out: VertexOutput;
    let uv = vec2f(f32((index << 1u) & 2u), f32(index & 2u));
    out.position = vec4f(uv * vec2f(2.0, -2.0) + vec2f(-1.0, 1.0), 0.0, 1.0);
    out.uv = uv;
    return out;
}

fn scene_depth_at(uv: vec2f) -> f32 {
    let size = vec2<i32>(textureDimensions(scene_depth));
    let texel = clamp(vec2<i32>(uv * vec2f(size)), vec2<i32>(0i), size - 1i);
    return textureLoad(scene_depth, texel, 0i).r;
}

// Whether nothing after the sky lists wrote this pixel's depth. Some sky draws write depth (the
// drifting clouds do while the sun is on screen); the world drawn later either replaces it or is
// hidden behind it. Both snapshots are copies of the same depth buffer made the same way, so an
// untouched pixel compares exactly equal.
fn is_sky(uv: vec2f, depth: f32) -> bool {
    if depth <= 0.0 {
        return true;
    }
    let size = vec2<i32>(textureDimensions(sky_depth));
    let texel = clamp(vec2<i32>(uv * vec2f(size)), vec2<i32>(0i), size - 1i);
    return textureLoad(sky_depth, texel, 0i).r == depth;
}

// The range-adjust multiplier, the same function aurora's build_fog_range_lut bakes per column:
// the table runs from entry 9 at the centre column to entry 0 at |offset| >= 1, linearly
// interpolated, and the result is the ratio of eye distance to axial distance at that offset.
fn fog_range_factor(range: FogRange, ndc_x: f32) -> f32 {
    let offset = ndc_x - range.center;
    let index = clamp(9.0 - abs(offset) * 9.0, 0.0, 9.0);
    let lower = u32(index);
    let upper = min(lower + 1u, 9u);
    let fraction = index - f32(lower);
    let k_lower = range.k[lower / 4u][lower % 4u];
    let k_upper = range.k[upper / 4u][upper % 4u];
    let k = max(mix(k_lower, k_upper, fraction), 0.000001);
    return sqrt(offset * offset + k * k) / k;
}

// Aurora's fog term and curves. (1.0 - depth) converts reversed-Z to GX screen z (0 = near).
// range_mul (1.0 when the config has range adjustment off) scales the a / (b - z) term before c is
// subtracted, as aurora does; c is large for far-starting bands, so the order matters.
fn fog_z_for(a: f32, b: f32, c: f32, fog_type: u32, depth: f32, range_mul: f32) -> f32 {
    var fog_f = clamp((a / (b - (1.0 - depth))) * range_mul - c, 0.0, 1.0);
    var fog_z: f32;
    switch fog_type & 7u {
        case 4u: { // GX_FOG_(PERSP|ORTHO)_EXP
            fog_z = 1.0 - exp2(-8.0 * fog_f);
        }
        case 5u: { // GX_FOG_(PERSP|ORTHO)_EXP2
            fog_z = 1.0 - exp2(-8.0 * fog_f * fog_f);
        }
        case 6u: { // GX_FOG_(PERSP|ORTHO)_REVEXP
            fog_z = exp2(-8.0 * (1.0 - fog_f));
        }
        case 7u: { // GX_FOG_(PERSP|ORTHO)_REVEXP2
            fog_f = 1.0 - fog_f;
            fog_z = exp2(-8.0 * fog_f * fog_f);
        }
        default: { // GX_FOG_(PERSP|ORTHO)_LIN
            fog_z = fog_f;
        }
    }
    return clamp(fog_z, 0.0, 1.0);
}

@fragment
fn fs_main(in: VertexOutput) -> @location(0) vec4f {
    let depth = scene_depth_at(in.uv);
    if is_sky(in.uv, depth) {
        // The sky keeps its own (forward) fog.
        if uniforms.debug_mode != 0u {
            return vec4f(0.0, 0.0, 0.0, 1.0);
        }
        return vec4f(0.0);
    }

    var range_mul = 1.0;
    if (uniforms.fog_type & 0x10u) != 0u {
        range_mul = fog_range_factor(uniforms.range, in.uv.x * 2.0 - 1.0);
    }
    let fog_z =
        fog_z_for(uniforms.a, uniforms.b, uniforms.c, uniforms.fog_type, depth, range_mul);
    if uniforms.debug_mode != 0u {
        return vec4f(fog_z, fog_z, fog_z, 1.0);
    }
    return vec4f(uniforms.color.rgb, fog_z);
}

// What the replay recorded for a pixel (mod.cpp, "the replay draws every opaque shape again"):
//   measured  red = the fog amount, green = kMarkMeasured (80), blue = the slot code.
//   flat      red = 0, green = kMarkFlat (176), blue = the slot code: fog from depth.
//   anything else: geometry the replay cannot recolour (grass, flowers and other directly drawn
//   packets, which render lit colours), fogged from depth with mixed.fallback_index.
// A slot code is (slot + 1) * 24, so slots 0..7 use 24..192, decoded within +-4. The barrier and
// fog-off draws that write no depth write nothing, so their pixels keep what is behind them.
const KIND_UNSTAMPED: u32 = 0u;
const KIND_MEASURED: u32 = 1u;
const KIND_FLAT: u32 = 2u;

struct Stamp {
    kind: u32,
    index: u32,  // configuration slot (fallback for unstamped pixels)
    amount: f32, // the measured fog amount (measured pixels only)
}

fn decode_slot(code: f32) -> u32 {
    let v = i32(round(code * 255.0));
    let slot = (v + 12i) / 24i;
    if slot >= 1i && u32(slot) <= mixed.count && abs(v - slot * 24i) <= 4i {
        return u32(slot) - 1u;
    }
    return 0xFFFFFFFFu;
}

fn read_stamp(uv: vec2f) -> Stamp {
    let size = vec2<i32>(textureDimensions(config_ids));
    let texel = clamp(vec2<i32>(uv * vec2f(size)), vec2<i32>(0i), size - 1i);
    let c = textureLoad(config_ids, texel, 0i);
    let marker = i32(round(c.g * 255.0));
    let slot = decode_slot(c.b);
    var stamp = Stamp(KIND_UNSTAMPED, mixed.fallback_index, 0.0);
    if slot == 0xFFFFFFFFu {
        return stamp;
    }
    if abs(marker - 80i) <= 3i {
        stamp = Stamp(KIND_MEASURED, slot, c.r);
    } else if abs(marker - 176i) <= 3i && c.r < 0.03 {
        stamp = Stamp(KIND_FLAT, slot, 0.0);
    }
    return stamp;
}

// Replay Coverage debug view: green measured, cyan computed from depth with the draw's own
// configuration, blue not drawn by the replay (computed with the fallback configuration).
fn replay_coverage_color(stamp: Stamp) -> vec4f {
    switch stamp.kind {
        case 1u: { return vec4f(0.0, 0.8, 0.2, 1.0); }
        case 2u: { return vec4f(0.0, 0.9, 0.9, 1.0); }
        default: { return vec4f(0.0, 0.25, 1.0, 1.0); }
    }
}

@fragment
fn fs_mixed(in: VertexOutput) -> @location(0) vec4f {
    let depth = scene_depth_at(in.uv);
    if is_sky(in.uv, depth) {
        if mixed.debug_mode != 0u {
            return vec4f(0.0, 0.0, 0.0, 1.0);
        }
        return vec4f(0.0);
    }

    let stamp = read_stamp(in.uv);
    if mixed.debug_mode == 3u {
        return replay_coverage_color(stamp);
    }
    if mixed.debug_mode == 2u {
        // Config-ID visualization: one gray level per config.
        let value = (f32(stamp.index) + 1.0) / max(f32(mixed.count), 1.0);
        return vec4f(value, value, value, 1.0);
    }
    let entry = mixed.configs[stamp.index];
    var fog_z = stamp.amount;
    if stamp.kind != KIND_MEASURED {
        var range_mul = 1.0;
        if (entry.fog_type & 0x10u) != 0u {
            range_mul = fog_range_factor(mixed.range, in.uv.x * 2.0 - 1.0);
        }
        fog_z = fog_z_for(entry.a, entry.b, entry.c, entry.fog_type, depth, range_mul);
    }
    if mixed.debug_mode != 0u {
        return vec4f(fog_z, fog_z, fog_z, 1.0);
    }
    return vec4f(entry.color.rgb, fog_z);
}
