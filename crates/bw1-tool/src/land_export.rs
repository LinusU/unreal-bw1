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
pub const ALBEDO_SIZE: usize = 4096;
const MAP_METRES: f32 = lnd::MAP_CELLS as f32 * lnd::CELL_SIZE;
/// Unreal landscape Z scale (percent): a height value step is 1/128 of this, in cm.
const LANDSCAPE_SCALE_Z: f32 = 100.0;
/// Land at or below this altitude is drawn under the sea plane by the game.
const SEA_ALTITUDE: u8 = 2;
/// How far below the original (flat) sea floor the shelf drops, in metres.
const MAX_SEA_DEPTH: f32 = 60.0;
/// The water surface, in metres: just under the altitude-3 beach ring that circles
/// every island, so the altitude 0–2 shallows are under water and the beach is not.
const SEA_LEVEL_M: f32 = (SEA_ALTITUDE as f32 + 0.85) * lnd::HEIGHT_UNIT;
/// How much the ground near the waterline is roughened, in metres up or down, and
/// how far above or below the sea that fades out.
const SHORE_ROUGHNESS_M: f32 = 0.45;
const SHORE_BAND_M: f32 = 1.2;

#[derive(Serialize)]
pub struct LandManifest {
    pub source: String,
    pub size: usize,
    /// Landscape actor scale in Unreal units (cm per quad, and Z percent).
    pub scale_xy: f32,
    pub scale_z: f32,
    pub sea_level_cm: f32,
    pub map_size_cm: f32,
    pub heightmap: String,
    pub albedo: String,
    pub layers: Vec<LayerManifest>,
}

#[derive(Serialize)]
pub struct LayerManifest {
    pub name: String,
    pub weightmap: String,
    pub detail: Option<String>,
}

const LAYERS: [&str; 4] = ["Grass", "Rock", "Sand", "Dirt"];

fn layer_of(terrain_type: u16) -> usize {
    match terrain_type {
        5 | 18 | 25 => 0,
        14 | 15 | 16 => 1,
        7 => 2,
        _ => 3,
    }
}

pub fn export(lnd_path: &Path, out: &Path) -> Result<LandManifest> {
    let land = lnd::Land::parse(&std::fs::read(lnd_path)?)?;
    std::fs::create_dir_all(out)?;
    let n = lnd::MAP_CELLS + 1;

    // Base height field on the 513² vertex grid, with an ocean shelf carved into
    // open water so the horizon is not a 1 m deep paddling pool.
    let mut base = vec![0f32; n * n];
    let mut is_land = vec![false; n * n];
    for x in 0..n {
        for z in 0..n {
            let c = land.cell(x, z);
            base[x * n + z] = c.altitude as f32 * lnd::HEIGHT_UNIT;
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
    let sample = |xf: f32, zf: f32| catmull_rom_2d(&base, n, xf, zf);

    // Heightmap, 16-bit: world Z (cm) = (v - 32768) / 128 * scale_z.
    let m = LANDSCAPE_SIZE;
    let step = lnd::MAP_CELLS as f32 / (m - 1) as f32;
    let mut height_bytes = Vec::with_capacity(m * m * 2);
    for row in 0..m {
        for col in 0..m {
            let mut h_m = sample(row as f32 * step, col as f32 * step);
            // The game's coast is ragged; the cell grid alone gives straight edges.
            let near = (1.0 - (h_m - SEA_LEVEL_M).abs() / SHORE_BAND_M).max(0.0);
            if near > 0.0 {
                let noise = value_noise(row as f32 / 2.5, col as f32 / 2.5) + 0.5 * value_noise(row as f32 / 1.2, col as f32 / 1.2);
                h_m += noise / 1.5 * SHORE_ROUGHNESS_M * near;
            }
            let v = (32768.0 + h_m * 100.0 * 128.0 / LANDSCAPE_SCALE_Z).round().clamp(0.0, 65535.0) as u16;
            height_bytes.extend_from_slice(&v.to_le_bytes());
        }
    }
    std::fs::write(out.join("heightmap.r16"), &height_bytes)?;

    // Per-vertex layer weights from the game's material table, then upsampled.
    let mut vertex_weights = vec![[0f32; 4]; n * n];
    let mut usage = vec![0f32; land.materials.len()];
    for x in 0..n {
        for z in 0..n {
            let w = &mut vertex_weights[x * n + z];
            if let Some(mm) = land.map_material(x, z) {
                let t = mm.coefficient.min(255) as f32 / 255.0;
                for (k, idx) in mm.indices.iter().enumerate() {
                    if let Some(mat) = land.materials.get(*idx as usize) {
                        let wt = if k == 0 { 1.0 - t } else { t };
                        w[layer_of(mat.terrain_type)] += wt;
                        if is_land[x * n + z] {
                            usage[*idx as usize] += wt;
                        }
                    }
                }
            }
            if !is_land[x * n + z] {
                *w = [0.0, 0.0, 1.0, 0.0]; // beach and sea floor
            }
        }
    }
    let mut layers = Vec::new();
    for (li, name) in LAYERS.iter().enumerate() {
        let mut px = Vec::with_capacity(m * m);
        for row in 0..m {
            for col in 0..m {
                let v = bilinear(n, row as f32 * step, col as f32 * step, |i| vertex_weights[i][li]);
                let g = (v.clamp(0.0, 1.0) * 255.0).round() as u8;
                px.push(g);
            }
        }
        let file = format!("weight_{}.png", name.to_lowercase());
        crate::write_gray_png(&out.join(&file), m as u32, m as u32, &px)?;
        // The most used game texture of this layer, tiled as close-up detail.
        let detail = (0..land.materials.len())
            .filter(|&i| layer_of(land.materials[i].terrain_type) == li)
            .max_by(|&a, &b| usage[a].total_cmp(&usage[b]))
            .map(|i| {
                let f = format!("detail_{}.png", name.to_lowercase());
                write_png(&out.join(&f), &land.materials[i].to_rgba()).map(|_| f)
            })
            .transpose()?;
        layers.push(LayerManifest { name: name.to_string(), weightmap: file, detail });
    }

    // Macro albedo: the game's own land textures, one 256² texture per 160 m block,
    // blended per vertex as the game does.
    let textures: Vec<Rgba8Image> = land.materials.iter().map(|m| m.to_rgba()).collect();
    let seabed = land.materials.iter().position(|m| layer_of(m.terrain_type) == 2).unwrap_or(0) as u32;
    let a = ALBEDO_SIZE;
    let cells_per_px = lnd::MAP_CELLS as f32 / a as f32;
    let mut albedo = vec![0u8; a * a * 4];
    for row in 0..a {
        for col in 0..a {
            let (xf, zf) = (row as f32 * cells_per_px, col as f32 * cells_per_px);
            // Texel within the 16-cell block texture.
            let tu = ((zf % 16.0) / 16.0 * 256.0) as usize & 255;
            let tv = ((xf % 16.0) / 16.0 * 256.0) as usize & 255;
            let (x0, z0) = (xf.floor() as usize, zf.floor() as usize);
            let (fx, fz) = (xf - x0 as f32, zf - z0 as f32);
            let mut rgb = [0f32; 3];
            for (dx, dz, w) in [(0, 0, (1.0 - fx) * (1.0 - fz)), (1, 0, fx * (1.0 - fz)), (0, 1, (1.0 - fx) * fz), (1, 1, fx * fz)] {
                let (vx, vz) = ((x0 + dx).min(n - 1), (z0 + dz).min(n - 1));
                let mm = if is_land[vx * n + vz] {
                    let Some(mm) = land.map_material(vx, vz) else { continue };
                    mm
                } else {
                    lnd::MapMaterial { indices: [seabed, seabed], coefficient: 0 }
                };
                let t = mm.coefficient.min(255) as f32 / 255.0;
                for (k, idx) in mm.indices.iter().enumerate() {
                    let Some(tex) = textures.get(*idx as usize) else { continue };
                    let ww = w * if k == 0 { 1.0 - t } else { t };
                    let p = &tex.pixels[(tv * 256 + tu) * 4..];
                    for c in 0..3 {
                        rgb[c] += ww * p[c] as f32;
                    }
                }
            }
            let o = (row * a + col) * 4;
            for c in 0..3 {
                albedo[o + c] = rgb[c].round().clamp(0.0, 255.0) as u8;
            }
            albedo[o + 3] = 255;
        }
    }
    write_png(&out.join("albedo.png"), &Rgba8Image { width: a as u32, height: a as u32, pixels: albedo })?;

    let manifest = LandManifest {
        source: lnd_path.file_name().unwrap().to_string_lossy().into_owned(),
        size: m,
        scale_xy: MAP_METRES * 100.0 / (m - 1) as f32,
        scale_z: LANDSCAPE_SCALE_Z,
        sea_level_cm: SEA_LEVEL_M * 100.0,
        map_size_cm: MAP_METRES * 100.0,
        heightmap: "heightmap.r16".into(),
        albedo: "albedo.png".into(),
        layers,
    };
    std::fs::write(out.join("land.json"), serde_json::to_string_pretty(&manifest)?)?;
    Ok(manifest)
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
    cr(rows[0], rows[1], rows[2], rows[3], tx)
}

fn cr(p0: f32, p1: f32, p2: f32, p3: f32, t: f32) -> f32 {
    0.5 * ((2.0 * p1) + (-p0 + p2) * t + (2.0 * p0 - 5.0 * p1 + 4.0 * p2 - p3) * t * t + (-p0 + 3.0 * p1 - 3.0 * p2 + p3) * t * t * t)
}

fn bilinear(n: usize, xf: f32, zf: f32, f: impl Fn(usize) -> f32) -> f32 {
    let (x0, z0) = (xf.floor() as usize, zf.floor() as usize);
    let (x1, z1) = ((x0 + 1).min(n - 1), (z0 + 1).min(n - 1));
    let (tx, tz) = (xf - x0 as f32, zf - z0 as f32);
    let a = f(x0 * n + z0) * (1.0 - tz) + f(x0 * n + z1) * tz;
    let b = f(x1 * n + z0) * (1.0 - tz) + f(x1 * n + z1) * tz;
    a * (1.0 - tx) + b * tx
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
