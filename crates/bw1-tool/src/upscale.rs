//! Sharper textures for the game's cut-out meshes, by way of an image upscaler.
//!
//! An upscaler knows nothing of alpha, and upscaling the alpha as a picture of its
//! own gives edges that do not follow the leaves it draws. So a texture goes out
//! on a backdrop of a blue that no tree has, and comes back with the backdrop cut
//! away: where the upscaler drew a gap between two twigs, there is one.

use anyhow::{Context, Result, bail};
use std::collections::BTreeSet;
use std::path::Path;

/// Clear-sky blue, since trees against the sky are what an upscaler has seen most of.
const BACKDROP: [f32; 3] = [30.0, 90.0, 255.0];

/// How much bluer than anything else a pixel is: high on the backdrop, below zero on leaves and bark.
fn blueness(p: [f32; 3]) -> f32 {
    p[2] - p[0].max(p[1])
}

/// Write the textures of the masked materials of the meshes whose names start with
/// one of `prefixes` to `out`, drawn over the backdrop.
pub fn out(meshes: &Path, out: &Path, prefixes: &[String]) -> Result<usize> {
    let index: serde_json::Value = serde_json::from_slice(&std::fs::read(meshes.join("meshes.json")).context("meshes.json")?)?;
    let mut textures = BTreeSet::new();
    for mesh in index.as_array().context("meshes.json is not a list")? {
        let name = mesh["name"].as_str().unwrap_or_default();
        if !prefixes.iter().any(|p| name.starts_with(p.as_str())) {
            continue;
        }
        for material in mesh["materials"].as_array().into_iter().flatten() {
            if let (Some("masked"), Some(texture)) = (material["blend"].as_str(), material["texture"].as_str()) {
                textures.insert(texture.to_owned());
            }
        }
    }
    std::fs::create_dir_all(out)?;
    for texture in &textures {
        let (mut px, w, h) = crate::probe::read_png(&meshes.join(texture))?;
        for p in px.chunks_exact_mut(4) {
            let a = p[3] as f32 / 255.0;
            for c in 0..3 {
                p[c] = (p[c] as f32 * a + BACKDROP[c] * (1.0 - a)).round() as u8;
            }
            p[3] = 255;
        }
        crate::write_png(&out.join(texture), &bw1_formats::Rgba8Image { width: w, height: h, pixels: px })?;
    }
    Ok(textures.len())
}

/// Cut the backdrop out of every PNG in `upscaled`, each a texture of `meshes` under
/// its own name, and write the result to the `hd` directory of `meshes`.
pub fn back(upscaled: &Path, meshes: &Path) -> Result<usize> {
    let out = meshes.join("hd");
    std::fs::create_dir_all(&out)?;
    let mut count = 0;
    for entry in std::fs::read_dir(upscaled)? {
        let path = entry?.path();
        if path.extension().and_then(|e| e.to_str()) != Some("png") {
            continue;
        }
        let name = path.file_name().context("file name")?;
        let (px, w, h) = crate::probe::read_png(&path)?;
        let (was, was_w, was_h) = crate::probe::read_png(&meshes.join(name)).with_context(|| format!("{name:?} is not a texture of {}", meshes.display()))?;
        let was = Was { alpha: was.chunks_exact(4).map(|p| p[3]).collect(), w: was_w as usize, h: was_h as usize };
        let image = cut_out(&px, w as usize, h as usize, &was);
        crate::write_png(&out.join(name), &bw1_formats::Rgba8Image { width: w, height: h, pixels: image })?;
        count += 1;
    }
    if count == 0 {
        bail!("no PNG files in {}", upscaled.display());
    }
    Ok(count)
}

/// The alpha of the texture as the game has it.
struct Was {
    alpha: Vec<u8>,
    w: usize,
    h: usize,
}

impl Was {
    /// The least and the most alpha within `reach` texels of a point, given from 0 to 1 across the texture.
    fn around(&self, u: f32, v: f32, reach: i32) -> (u8, u8) {
        let (x, y) = ((u * self.w as f32) as i32, (v * self.h as f32) as i32);
        let (mut lo, mut hi) = (255, 0);
        for dy in -reach..=reach {
            for dx in -reach..=reach {
                let (nx, ny) = ((x + dx).clamp(0, self.w as i32 - 1), (y + dy).clamp(0, self.h as i32 - 1));
                let a = self.alpha[ny as usize * self.w + nx as usize];
                lo = lo.min(a);
                hi = hi.max(a);
            }
        }
        (lo, hi)
    }
}

fn cut_out(px: &[u8], w: usize, h: usize, was: &Was) -> Vec<u8> {
    let full = blueness(BACKDROP);
    let mut rgb = vec![[0f32; 3]; w * h];
    let mut alpha = vec![0f32; w * h];
    for (i, p) in px.chunks_exact(4).enumerate() {
        let c = [p[0] as f32, p[1] as f32, p[2] as f32];
        let (u, v) = (((i % w) as f32 + 0.5) / w as f32, ((i / w) as f32 + 0.5) / h as f32);
        // Well inside what the game draws, blue is paint: an atlas of trees may hold
        // a toy ball as well. Well outside it there is nothing, whatever was drawn.
        if was.around(u, v, 1).0 == 255 {
            rgb[i] = c;
            alpha[i] = 1.0;
            continue;
        }
        if was.around(u, v, 2).1 == 0 {
            continue;
        }
        // The share of the backdrop in this pixel. The upscaler leaves a haze of
        // blue-grey beside the leaves it draws, so a third of the way to the backdrop
        // is all the way: the edge of a leaf is crisp, and the haze is gone.
        let through = ((blueness(c) - 10.0) / (0.35 * full - 10.0)).clamp(0.0, 1.0);
        alpha[i] = 1.0 - through;
        // What is left once that share of blue is taken out again, and the sky's
        // tint with it: nothing that is cut out like this is bluer than it is green.
        if alpha[i] > 0.05 {
            for k in 0..3 {
                rgb[i][k] = ((c[k] - through * BACKDROP[k]) / alpha[i]).clamp(0.0, 255.0);
            }
            rgb[i][2] = rgb[i][2].min(rgb[i][0].max(rgb[i][1]));
        }
    }

    // Texture filtering and mipmaps mix in the colour of what is cut away, so that
    // takes the colour of the nearest leaves: spread outwards, a texel a pass.
    // A texel at the edge of a leaf is part backdrop, and taking the blue out of it
    // again is never exact, so those take their colour from further in as well.
    let mut known: Vec<bool> = alpha.iter().map(|&a| a >= 0.95).collect();
    let (mut sum, mut n) = ([0f64; 3], 0f64);
    for i in 0..w * h {
        if known[i] {
            for k in 0..3 {
                sum[k] += rgb[i][k] as f64;
            }
            n += 1.0;
        }
    }
    let mean = if n > 0.0 { [(sum[0] / n) as f32, (sum[1] / n) as f32, (sum[2] / n) as f32] } else { [0.0; 3] };
    for _ in 0..24 {
        let before = known.clone();
        let from = rgb.clone();
        for y in 0..h {
            for x in 0..w {
                let i = y * w + x;
                if before[i] {
                    continue;
                }
                let (mut acc, mut m) = ([0f32; 3], 0f32);
                for (dx, dy) in [(-1i32, 0i32), (1, 0), (0, -1), (0, 1), (-1, -1), (1, -1), (-1, 1), (1, 1)] {
                    let (nx, ny) = (x as i32 + dx, y as i32 + dy);
                    if nx < 0 || ny < 0 || nx >= w as i32 || ny >= h as i32 {
                        continue;
                    }
                    let j = ny as usize * w + nx as usize;
                    if before[j] {
                        for k in 0..3 {
                            acc[k] += from[j][k];
                        }
                        m += 1.0;
                    }
                }
                if m > 0.0 {
                    rgb[i] = [acc[0] / m, acc[1] / m, acc[2] / m];
                    known[i] = true;
                }
            }
        }
    }
    let mut image = vec![0u8; w * h * 4];
    for i in 0..w * h {
        let c = if known[i] { rgb[i] } else { mean };
        image[i * 4] = c[0].round() as u8;
        image[i * 4 + 1] = c[1].round() as u8;
        image[i * 4 + 2] = c[2].round() as u8;
        image[i * 4 + 3] = (alpha[i] * 255.0).round() as u8;
    }
    image
}
