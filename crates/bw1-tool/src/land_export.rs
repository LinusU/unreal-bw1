//! Converts a `.lnd` island into Unreal Landscape inputs.
//!
//! Axis convention (shared with the bridge and the Unreal plugin): a Black & White
//! world point `(x, y, z)` (left-handed, Y up, metres) maps to Unreal
//! `(X, Y, Z) = (z, x, y) * 100` (left-handed, Z up, centimetres). The cyclic
//! permutation preserves handedness, so nothing is mirrored.
//!
//! Every raster written here is indexed `[row][col]` with row = Unreal Y (game x)
//! and col = Unreal X (game z), which is the layout `ALandscape::Import` expects.

use crate::write_png;
use anyhow::Result;
use bw1_formats::{Rgba8Image, lnd};
use serde::Serialize;
use std::path::Path;

/// Landscape vertices per side: 16×16 components of 2×2 sections of 63 quads.
pub const LANDSCAPE_SIZE: usize = 2017;
/// Texels per side of the paint maps, which cover the same square as the landscape.
pub const PAINT_SIZE: usize = 4096;
const MAP_METRES: f32 = lnd::MAP_CELLS as f32 * lnd::CELL_SIZE;
/// Landscape quads per game cell when the island fits: 1.25 m apart instead of 2.5 m.
const FINE_QUADS_PER_CELL: usize = 8;
/// Sea kept around the island in the fine landscape, in cells: far enough out for
/// the shelf to drop out of sight before the landscape ends.
const SHORE_MARGIN_CELLS: usize = 14;
/// Unreal landscape Z scale (percent): a height value step is 1/128 of this, in cm.
const LANDSCAPE_SCALE_Z: f32 = 100.0;
/// Land at or below this altitude is drawn under the sea plane by the game.
const SEA_ALTITUDE: u8 = 2;
/// How far below the original (flat) sea floor the shelf drops, in metres.
const MAX_SEA_DEPTH: f32 = 60.0;
/// The game draws every altitude up to this at height 0 (`LH3DIsland::GetAltitude`,
/// near the sea), so the beach ring round each island is at sea level, and so are
/// the people standing on it.
const FLAT_ALTITUDE: u8 = 3;
/// The water surface, in metres: just under the beach, as the game has it.
const SEA_LEVEL_M: f32 = -0.25;
/// Where the shallows (altitude 0 to 2) lie under it, from deepest to shallowest.
const SHALLOWS_M: [f32; 3] = [-0.9, -0.7, -0.5];
/// How deep the sea floor is where the shore field is fully sea, near the beach.
const SHORE_SLOPE_M: f32 = 0.8;
/// How much the ground near the waterline is roughened, in metres up or down, and
/// how far above or below the sea that fades out.
const SHORE_ROUGHNESS_M: f32 = 0.12;
const SHORE_BAND_M: f32 = 1.2;

#[derive(Serialize)]
pub struct LandManifest {
    pub source: String,
    pub size: usize,
    /// Landscape actor scale in Unreal units (cm per quad, and Z percent).
    pub scale_xy: f32,
    pub scale_z: f32,
    /// Unreal X and Y of the landscape's first vertex: it covers the island, not the map.
    pub origin_cm: [f32; 2],
    pub sea_level_cm: f32,
    pub map_size_cm: f32,
    pub heightmap: String,
    /// What grows where, over the landscape's square: one ground cover per channel.
    pub paint: Vec<PaintManifest>,
}

#[derive(Serialize)]
pub struct PaintManifest {
    pub file: String,
    pub channels: Vec<String>,
}

/// Ground covers the game's land textures are sorted into, in paint channel order.
const COVERS: [&str; 7] = ["Grass", "WildGrass", "ForestFloor", "Dirt", "Rock", "Sand", "Chalk"];
const ROCK: usize = 4;
const SAND: usize = 5;
const CHALK: usize = 6;

/// How much of each ground cover a land texture stands for, judged by its average
/// colour: grey is rock, pale is sand, green is grass (dark, yellowish or lush) and
/// the browns between are bare earth.
fn cover_of(rgb: [f32; 3]) -> [f32; 7] {
    let (hue, saturation, lightness) = hsl(rgb);
    let rock = 1.0 - smoothstep(0.24, 0.40, saturation);
    let sand = (1.0 - rock) * smoothstep(0.42, 0.55, lightness);
    let soil = 1.0 - rock - sand;
    let green = smoothstep(44.0, 56.0, hue);
    let forest = green * (1.0 - smoothstep(0.17, 0.21, lightness));
    let wild = (green - forest) * (1.0 - smoothstep(60.0, 66.0, hue));
    let lush = green - forest - wild;
    [soil * lush, soil * wild, soil * forest, soil * (1.0 - green), rock, sand, 0.0]
}

/// Whether a texel is part of a white drawing on the land, like the chalk giant.
fn chalk_of(rgb: [f32; 3]) -> f32 {
    let (_, saturation, lightness) = hsl(rgb);
    smoothstep(0.50, 0.68, lightness) * (1.0 - smoothstep(0.25, 0.45, saturation))
}

fn hsl(rgb: [f32; 3]) -> (f32, f32, f32) {
    let [r, g, b] = rgb;
    let (hi, lo) = (r.max(g).max(b), r.min(g).min(b));
    let lightness = (hi + lo) / 2.0;
    let delta = hi - lo;
    if delta < 1e-5 {
        return (0.0, 0.0, lightness);
    }
    let saturation = delta / (1.0 - (2.0 * lightness - 1.0).abs());
    let hue = if hi == r {
        ((g - b) / delta).rem_euclid(6.0)
    } else if hi == g {
        (b - r) / delta + 2.0
    } else {
        (r - g) / delta + 4.0
    };
    (hue * 60.0, saturation, lightness)
}

fn smoothstep(lo: f32, hi: f32, v: f32) -> f32 {
    let t = ((v - lo) / (hi - lo)).clamp(0.0, 1.0);
    t * t * (3.0 - 2.0 * t)
}

/// One land texture as paint: its ground covers, and where it is drawn on in white.
struct Paint {
    cover: [f32; 7],
    /// Per texel, 256×256; empty when the texture has no drawing.
    chalk: Vec<f32>,
}

fn paint_of(material: &lnd::Material) -> Paint {
    let img = material.to_rgba();
    let texel = |i: usize| [0, 1, 2].map(|c| img.pixels[i * 4 + c] as f32 / 255.0);
    let chalk: Vec<f32> = (0..256 * 256).map(|i| chalk_of(texel(i))).collect();
    let cover_under = |keep: &dyn Fn(usize) -> f32| {
        let mut sum = [0f32; 3];
        let mut count = 0f32;
        for i in 0..256 * 256 {
            let t = texel(i);
            for c in 0..3 {
                sum[c] += keep(i) * t[c];
            }
            count += keep(i);
        }
        cover_of(sum.map(|v| v / count.max(1.0)))
    };
    // A little white is a drawing; a lot is just a pale texture, and none is none.
    let drawn = chalk.iter().sum::<f32>() / chalk.len() as f32;
    if (0.005..0.25).contains(&drawn) {
        let cover = cover_under(&|i| 1.0 - chalk[i]);
        // And it is drawn on turf: pale flecks in rock or sand are only that.
        if cover[ROCK] + cover[SAND] < 0.3 {
            return Paint { cover, chalk };
        }
    }
    Paint { cover: cover_under(&|_| 1.0), chalk: Vec::new() }
}

pub fn export(lnd_path: &Path, out: &Path) -> Result<LandManifest> {
    let land = lnd::Land::parse(&std::fs::read(lnd_path)?)?;
    std::fs::create_dir_all(out)?;
    let n = lnd::MAP_CELLS + 1;

    // Base height field on the 513² vertex grid, with an ocean shelf carved into
    // open water so the horizon is not a 1 m deep paddling pool.
    let mut base = vec![0f32; n * n];
    let mut is_land = vec![false; n * n];
    let mut split = vec![false; n * n];
    for x in 0..n {
        for z in 0..n {
            let c = land.cell(x, z);
            split[x * n + z] = c.split();
            base[x * n + z] = match c.altitude {
                a if a <= SEA_ALTITUDE => SHALLOWS_M[a as usize],
                a if a <= FLAT_ALTITUDE => 0.0,
                a => a as f32 * lnd::HEIGHT_UNIT,
            };
            is_land[x * n + z] = c.altitude > SEA_ALTITUDE;
        }
    }
    let dist = distance_to(&is_land, n);
    let mut depth: Vec<f32> = dist
        .iter()
        .map(|&d| if d > 2.0 { MAX_SEA_DEPTH * (1.0 - (-(d - 2.0) * lnd::CELL_SIZE / 400.0).exp()) } else { 0.0 })
        .collect();
    // The chamfer metric leaves creases along the medial axis; blur them away.
    for _ in 0..4 {
        depth = box_blur(&depth, n, 6);
    }
    for i in 0..n * n {
        if !is_land[i] {
            base[i] -= depth[i];
        }
    }
    // Smooth the sea floor up to the beach. The beach stays where the game has it:
    // the waterline then runs across the triangles as the game's does.
    let capped: Vec<f32> = base.iter().map(|&h| h.min(0.0)).collect();
    let mut soft = box_blur(&capped, n, 2);
    soft = box_blur(&soft, n, 2);
    for i in 0..n * n {
        if base[i] < 0.0 {
            base[i] = soft[i].min(-0.02);
        }
    }
    // +1 on land, -1 in the sea, smoothed: the coast's shape without the cells.
    let mut shore: Vec<f32> = base.iter().map(|&h| if h >= 0.0 { 1.0 } else { -1.0 }).collect();
    for _ in 0..2 {
        shore = box_blur(&shore, n, 1);
    }
    // Low ground the way the game has it, flat on its two triangles: people stand
    // on its beaches at exactly the height it gives. Higher ground is smoothed, and
    // so is the waterline.
    let low_ground = FLAT_ALTITUDE as f32 * lnd::HEIGHT_UNIT + lnd::HEIGHT_UNIT + 0.01;
    let sample = |xf: f32, zf: f32| {
        let (x0, z0) = ((xf.floor() as usize).min(n - 2), (zf.floor() as usize).min(n - 2));
        let corners = [base[x0 * n + z0], base[(x0 + 1) * n + z0], base[x0 * n + z0 + 1], base[(x0 + 1) * n + z0 + 1]];
        if corners.iter().all(|&h| h <= 0.0) {
            // Beach and sea: the waterline is where the smoothed shore field crosses
            // zero, so it runs round the coast instead of along the cells.
            let s = catmull_rom_2d(&shore, n, xf, zf);
            if s > -0.95 {
                (s * SHORE_SLOPE_M).min(0.0)
            } else {
                catmull_rom_2d(&base, n, xf, zf).min(-0.95 * SHORE_SLOPE_M)
            }
        } else if corners.iter().all(|&h| h <= low_ground) {
            triangles(corners, split[x0 * n + z0], xf - x0 as f32, zf - z0 as f32)
        } else {
            catmull_rom_2d(&base, n, xf, zf)
        }
    };

    // The landscape covers the island and some sea around it at twice the detail
    // when that fits, and the whole map when it does not.
    let m = LANDSCAPE_SIZE;
    let quads = m - 1;
    let (origin, span) = island_square(&is_land, n, quads / FINE_QUADS_PER_CELL).unwrap_or(([0, 0], lnd::MAP_CELLS));
    let step = span as f32 / quads as f32;

    // Heightmap, 16-bit: world Z (cm) = (v - 32768) / 128 * scale_z.
    let mut height_bytes = Vec::with_capacity(m * m * 2);
    for row in 0..m {
        for col in 0..m {
            let (xf, zf) = (origin[0] as f32 + row as f32 * step, origin[1] as f32 + col as f32 * step);
            let (x_m, z_m) = (xf * lnd::CELL_SIZE, zf * lnd::CELL_SIZE);
            let mut h_m = sample(xf, zf);
            // Crags break up cliffs, but must not dig pools at their foot.
            let before = h_m;
            h_m += relief(&sample, xf, zf, h_m);
            if before > SEA_LEVEL_M {
                h_m = h_m.max(before.min(SEA_LEVEL_M + SHORE_BAND_M));
            }
            // The game's coast is ragged; the cell grid alone gives straight edges.
            let near = (1.0 - (h_m - SEA_LEVEL_M).abs() / SHORE_BAND_M).max(0.0);
            if near > 0.0 {
                let noise = value_noise(x_m / 6.35, z_m / 6.35) + 0.5 * value_noise(x_m / 3.05, z_m / 3.05);
                h_m += noise / 1.5 * SHORE_ROUGHNESS_M * near;
            }
            let v = (32768.0 + h_m * 100.0 * 128.0 / LANDSCAPE_SCALE_Z).round().clamp(0.0, 65535.0) as u16;
            height_bytes.extend_from_slice(&v.to_le_bytes());
        }
    }
    std::fs::write(out.join("heightmap.r16"), &height_bytes)?;

    // Paint maps: the ground covers of the land textures the game blends at each
    // vertex, at about the game's own texel size.
    let paints: Vec<Paint> = land.materials.iter().map(paint_of).collect();
    let p = PAINT_SIZE;
    let cells_per_texel = span as f32 / p as f32;
    let mut maps = [vec![0u8; p * p * 4], vec![0u8; p * p * 4]];
    for row in 0..p {
        for col in 0..p {
            let xf = origin[0] as f32 + (row as f32 + 0.5) * cells_per_texel;
            let zf = origin[1] as f32 + (col as f32 + 0.5) * cells_per_texel;
            // Position within the 16-cell block texture, as the game maps it.
            let (tu, tv) = ((zf % 16.0) / 16.0 * 256.0, (xf % 16.0) / 16.0 * 256.0);
            let (x0, z0) = (xf.floor() as usize, zf.floor() as usize);
            let (fx, fz) = (xf - x0 as f32, zf - z0 as f32);
            let mut cover = [0f32; 7];
            for (dx, dz, w) in [(0, 0, (1.0 - fx) * (1.0 - fz)), (1, 0, fx * (1.0 - fz)), (0, 1, (1.0 - fx) * fz), (1, 1, fx * fz)] {
                let (vx, vz) = ((x0 + dx).min(n - 1), (z0 + dz).min(n - 1));
                if !is_land[vx * n + vz] {
                    cover[SAND] += w; // beach and sea floor
                    continue;
                }
                let Some(mm) = land.map_material(vx, vz) else { continue };
                let t = mm.coefficient.min(255) as f32 / 255.0;
                for (k, idx) in mm.indices.iter().enumerate() {
                    let Some(paint) = paints.get(*idx as usize) else { continue };
                    let ww = w * if k == 0 { 1.0 - t } else { t };
                    let chalk = if paint.chalk.is_empty() { 0.0 } else { bilinear_wrap(&paint.chalk, 256, tu, tv) };
                    for c in 0..7 {
                        cover[c] += ww * (1.0 - chalk) * paint.cover[c];
                    }
                    cover[CHALK] += ww * chalk;
                }
            }
            let total: f32 = cover.iter().sum();
            if total < 1e-4 {
                cover = [0.0; 7];
                cover[SAND] = 1.0;
            } else {
                cover = cover.map(|v| v / total);
            }
            let o = (row * p + col) * 4;
            for c in 0..7 {
                maps[c / 4][o + c % 4] = (cover[c] * 255.0).round() as u8;
            }
            maps[1][o + 3] = 255;
        }
    }
    let mut paint = Vec::new();
    for (i, pixels) in maps.into_iter().enumerate() {
        let file = format!("paint{i}.png");
        write_png(&out.join(&file), &Rgba8Image { width: p as u32, height: p as u32, pixels })?;
        paint.push(PaintManifest { file, channels: COVERS.iter().skip(i * 4).take(4).map(|c| c.to_string()).collect() });
    }

    let manifest = LandManifest {
        source: lnd_path.file_name().unwrap().to_string_lossy().into_owned(),
        size: m,
        scale_xy: span as f32 * lnd::CELL_SIZE * 100.0 / quads as f32,
        scale_z: LANDSCAPE_SCALE_Z,
        // Rasters are [row][col] = [game x][game z] = [Unreal Y][Unreal X].
        origin_cm: [origin[1] as f32 * lnd::CELL_SIZE * 100.0, origin[0] as f32 * lnd::CELL_SIZE * 100.0],
        sea_level_cm: SEA_LEVEL_M * 100.0,
        map_size_cm: MAP_METRES * 100.0,
        heightmap: "heightmap.r16".into(),
        paint,
    };
    std::fs::write(out.join("land.json"), serde_json::to_string_pretty(&manifest)?)?;
    Ok(manifest)
}

/// The square of `cells` cells a side that holds all land with sea to spare, as its
/// first cell on each axis, or `None` when the land is too wide for it.
fn island_square(is_land: &[bool], n: usize, cells: usize) -> Option<([usize; 2], usize)> {
    let (mut lo, mut hi) = ([usize::MAX; 2], [0usize; 2]);
    for x in 0..n {
        for z in 0..n {
            if is_land[x * n + z] {
                lo = [lo[0].min(x), lo[1].min(z)];
                hi = [hi[0].max(x), hi[1].max(z)];
            }
        }
    }
    if lo[0] > hi[0] {
        return None;
    }
    let mut origin = [0; 2];
    for axis in 0..2 {
        if hi[axis] - lo[axis] + 2 * SHORE_MARGIN_CELLS > cells {
            return None;
        }
        let centre = (lo[axis] + hi[axis]) / 2;
        origin[axis] = centre.saturating_sub(cells / 2).min(lnd::MAP_CELLS - cells);
    }
    Some((origin, cells))
}

/// Height to add, in metres, so that steep ground is broken rock and not a smooth
/// ramp: the game's 10 m cells carry the shape of a mountain and nothing finer.
/// Level ground, where things stand, is left as the game has it.
fn relief(sample: &impl Fn(f32, f32) -> f32, xf: f32, zf: f32, h_m: f32) -> f32 {
    let d = 0.5;
    let gx = (sample(xf + d, zf) - sample(xf - d, zf)) / (2.0 * d * lnd::CELL_SIZE);
    let gz = (sample(xf, zf + d) - sample(xf, zf - d)) / (2.0 * d * lnd::CELL_SIZE);
    let slope = (gx * gx + gz * gz).sqrt();
    let hilly = smoothstep(0.12, 0.45, slope);
    if hilly == 0.0 {
        return 0.0;
    }
    let (x, z) = (xf * lnd::CELL_SIZE, zf * lnd::CELL_SIZE);
    // Lumps on any hillside.
    let mut add = hilly * 0.35 * (value_noise(x / 13.0, z / 13.0) + 0.5 * value_noise(x / 5.0, z / 5.0));
    let steep = smoothstep(0.5, 1.2, slope);
    if steep > 0.0 {
        // Buttresses and gullies, bent so they do not line up, then smaller breaks.
        let (wx, wz) = (x + 9.0 * value_noise(x / 41.0, z / 41.0), z + 9.0 * value_noise(z / 41.0 + 40.0, x / 41.0));
        let crags = 3.2 * ridge(wx / 26.0, wz / 26.0) + 1.3 * ridge(wx / 9.5, wz / 9.5) + 0.45 * ridge(x / 3.7, z / 3.7);
        // Ledges: beds a few metres thick, dipping a little so they are not contour lines.
        let bed = 4.5;
        let t = (h_m + 0.07 * x - 0.04 * z + 1.5 * value_noise(x / 60.0, z / 60.0)) / bed;
        let f = t - t.floor();
        let ledges = bed * (smoothstep(0.25, 0.75, f) - f);
        add += steep * (crags + 0.6 * ledges);
    }
    add
}

/// Noise with sharp crests, about zero on average.
fn ridge(x: f32, y: f32) -> f32 {
    0.38 - value_noise(x, y).abs()
}

fn bilinear_wrap(grid: &[f32], n: usize, u: f32, v: f32) -> f32 {
    let (u, v) = (u - 0.5, v - 0.5);
    let (u0, v0) = (u.floor(), v.floor());
    let (fu, fv) = (u - u0, v - v0);
    let at = |du: i64, dv: i64| grid[(v0 as i64 + dv).rem_euclid(n as i64) as usize * n + (u0 as i64 + du).rem_euclid(n as i64) as usize];
    let a = at(0, 0) * (1.0 - fu) + at(1, 0) * fu;
    let b = at(0, 1) * (1.0 - fu) + at(1, 1) * fu;
    a * (1.0 - fv) + b * fv
}

/// Smooth pseudo-random field in -1..1 with features about one unit across.
fn value_noise(x: f32, y: f32) -> f32 {
    let at = |x: i32, y: i32| {
        let h = (x as u32).wrapping_mul(0x8da6_b343) ^ (y as u32).wrapping_mul(0xd816_3841);
        let h = (h ^ (h >> 13)).wrapping_mul(0x5bd1_e995);
        ((h ^ (h >> 15)) & 0xffff) as f32 / 32767.5 - 1.0
    };
    let (x0, y0) = (x.floor() as i32, y.floor() as i32);
    let smooth = |t: f32| t * t * (3.0 - 2.0 * t);
    let (tx, ty) = (smooth(x - x0 as f32), smooth(y - y0 as f32));
    let a = at(x0, y0) * (1.0 - ty) + at(x0, y0 + 1) * ty;
    let b = at(x0 + 1, y0) * (1.0 - ty) + at(x0 + 1, y0 + 1) * ty;
    a * (1.0 - tx) + b * tx
}

fn box_blur(src: &[f32], n: usize, r: isize) -> Vec<f32> {
    let mut tmp = vec![0f32; n * n];
    let mut out = vec![0f32; n * n];
    let k = (2 * r + 1) as f32;
    let idx = |v: isize| v.clamp(0, n as isize - 1) as usize;
    for x in 0..n {
        for z in 0..n {
            tmp[x * n + z] = (-r..=r).map(|d| src[x * n + idx(z as isize + d)]).sum::<f32>() / k;
        }
    }
    for x in 0..n {
        for z in 0..n {
            out[x * n + z] = (-r..=r).map(|d| tmp[idx(x as isize + d) * n + z]).sum::<f32>() / k;
        }
    }
    out
}

fn catmull_rom_2d(grid: &[f32], n: usize, xf: f32, zf: f32) -> f32 {
    let x0 = xf.floor() as isize;
    let z0 = zf.floor() as isize;
    let (tx, tz) = (xf - x0 as f32, zf - z0 as f32);
    let at = |x: isize, z: isize| grid[(x.clamp(0, n as isize - 1) as usize) * n + z.clamp(0, n as isize - 1) as usize];
    let mut rows = [0f32; 4];
    for (i, r) in rows.iter_mut().enumerate() {
        let x = x0 - 1 + i as isize;
        *r = cr(at(x, z0 - 1), at(x, z0), at(x, z0 + 1), at(x, z0 + 2), tz);
    }
    // Kept within the four vertices around it: a spline overshoots next to a cliff,
    // and on a beach just above the sea that digs a pond in every cell.
    let (x1, z1) = (x0 + 1, z0 + 1);
    let corners = [at(x0, z0), at(x1, z0), at(x0, z1), at(x1, z1)];
    let lo = corners.iter().copied().fold(f32::INFINITY, f32::min);
    let hi = corners.iter().copied().fold(f32::NEG_INFINITY, f32::max);
    cr(rows[0], rows[1], rows[2], rows[3], tx).clamp(lo, hi)
}

/// `LH3DIsland::GetAltitude`: a cell's height on its two triangles. `h` is the
/// corners (x, z), (x+1, z), (x, z+1), (x+1, z+1); a split cell is cut along the
/// other diagonal.
fn triangles(h: [f32; 4], split: bool, fx: f32, fz: f32) -> f32 {
    let [h00, h10, h01, h11] = h;
    match (split, fx + fz <= 1.0, fx >= fz) {
        (true, true, _) => h00 + (h10 - h00) * fx + (h01 - h00) * fz,
        (true, false, _) => h11 + (h01 - h11) * (1.0 - fx) + (h10 - h11) * (1.0 - fz),
        (false, _, true) => h00 + (h10 - h00) * fx + (h11 - h10) * fz,
        (false, _, false) => h00 + (h01 - h00) * fz + (h11 - h01) * fx,
    }
}

fn cr(p0: f32, p1: f32, p2: f32, p3: f32, t: f32) -> f32 {
    0.5 * ((2.0 * p1) + (-p0 + p2) * t + (2.0 * p0 - 5.0 * p1 + 4.0 * p2 - p3) * t * t + (-p0 + 3.0 * p1 - 3.0 * p2 + p3) * t * t * t)
}

/// Chamfer distance (in cells) from every vertex to the nearest `true` vertex.
fn distance_to(mask: &[bool], n: usize) -> Vec<f32> {
    let inf = 1e9f32;
    let mut d: Vec<f32> = mask.iter().map(|&m| if m { 0.0 } else { inf }).collect();
    let s2 = std::f32::consts::SQRT_2;
    for x in 0..n {
        for z in 0..n {
            let i = x * n + z;
            if x > 0 {
                d[i] = d[i].min(d[i - n] + 1.0);
                if z > 0 {
                    d[i] = d[i].min(d[i - n - 1] + s2);
                }
                if z + 1 < n {
                    d[i] = d[i].min(d[i - n + 1] + s2);
                }
            }
            if z > 0 {
                d[i] = d[i].min(d[i - 1] + 1.0);
            }
        }
    }
    for x in (0..n).rev() {
        for z in (0..n).rev() {
            let i = x * n + z;
            if x + 1 < n {
                d[i] = d[i].min(d[i + n] + 1.0);
                if z + 1 < n {
                    d[i] = d[i].min(d[i + n + 1] + s2);
                }
                if z > 0 {
                    d[i] = d[i].min(d[i + n - 1] + s2);
                }
            }
            if z + 1 < n {
                d[i] = d[i].min(d[i + 1] + 1.0);
            }
        }
    }
    d
}
