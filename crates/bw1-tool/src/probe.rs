//! Checks the bridge against the game's own rendering: projects terrain vertices and
//! object origins with the camera read from memory onto the frame Drydock rendered.

use anyhow::{Context, Result};
use bw1_bridge::{Config, Session, project};
use bw1_formats::lnd;
use std::path::{Path, PathBuf};

pub struct ProbeArgs {
    pub config: PathBuf,
    pub restore: Option<PathBuf>,
    pub advance: f64,
    pub out: PathBuf,
}

pub fn run(a: ProbeArgs) -> Result<()> {
    let mut cfg: Config = serde_json::from_slice(&std::fs::read(&a.config)?)?;
    cfg.audio = None;
    if a.restore.is_some() {
        cfg.restore = a.restore.clone();
    }
    std::fs::create_dir_all(&a.out)?;
    let mut s = Session::open(&cfg)?;
    let t0 = std::time::Instant::now();
    let mut presented = false;
    let target = s.virtual_s + a.advance;
    while s.virtual_s < target || !presented {
        presented = s.advance(0.5)?;
    }
    let t1 = std::time::Instant::now();
    let snap = s.snapshot()?;
    let t2 = std::time::Instant::now();
    let shot = a.out.join("frame.png");
    s.screenshot(&shot)?;
    println!(
        "virtual {:.2}s frame {} land {:?} camera {:?} entities {} (advance {:?}, snapshot {:?})",
        snap.virtual_s,
        snap.frame,
        snap.land,
        snap.camera,
        snap.entities.len(),
        t1 - t0,
        t2 - t1
    );
    println!("  sky {:?} darkness {:.2}", snap.sky, snap.sky.darkness());
    for m in &snap.mists {
        println!("  mist {:#x} at {:?} radius {:.1} height {:.2} colour {:?}", m.id, m.position, m.radius, m.height, m.color);
    }
    let mut by_type = std::collections::BTreeMap::<u32, (usize, Vec<i32>)>::new();
    for e in &snap.entities {
        let v = by_type.entry(e.object_type).or_default();
        v.0 += 1;
        if !v.1.contains(&e.mesh) {
            v.1.push(e.mesh);
        }
    }
    for (t, (n, meshes)) in &by_type {
        println!("  type {t} {:?}: {n} meshes {meshes:?}", s.object_type_name(*t).unwrap_or("?"));
    }
    std::fs::write(a.out.join("snapshot.json"), serde_json::to_string_pretty(&snap)?)?;
    // Objects whose mesh is not in AllMeshes.g3d: parse each from memory and list
    // the pack meshes with the same structure.
    let signature = |m: &bw1_formats::l3d::Mesh| -> Vec<(u32, Vec<(usize, usize)>)> {
        m.submeshes.iter().map(|sm| (sm.lod_mask(), sm.primitives.iter().map(|p| (p.vertices.len(), p.indices.len())).collect())).collect()
    };
    let pack_data = std::fs::read(cfg.root.join("Data/AllMeshes.g3d"))?;
    let pack = bw1_formats::pack::Pack::parse(&pack_data)?;
    let pack_sigs: Vec<_> = pack.meshes()?.iter().map(|d| bw1_formats::l3d::Mesh::parse(d).map(|m| signature(&m)).ok()).collect();
    let mut seen = std::collections::BTreeSet::new();
    for e in snap.entities.iter().filter(|e| e.mesh < 0 && seen.insert(e.mesh_ptr)) {
        let mut mesh = None;
        for len in [64 << 10, 256 << 10, 1 << 20] {
            if let Ok(data) = s.dd.read(e.mesh_ptr, len) {
                if let Ok(m) = bw1_formats::l3d::Mesh::parse_at(&data, e.mesh_ptr) {
                    mesh = Some(m);
                    break;
                }
            }
        }
        let name = s.object_type_name(e.object_type).unwrap_or("?").to_string();
        let Some(m) = mesh else {
            println!("  unknown mesh {:#x} ({name}): does not parse", e.mesh_ptr);
            continue;
        };
        let sig = signature(&m);
        let same: Vec<usize> = pack_sigs.iter().enumerate().filter(|(_, p)| p.as_ref() == Some(&sig)).map(|(i, _)| i).collect();
        println!("  unknown mesh {:#x} ({name}): flags {:#x} {:?} same structure as pack meshes {same:?}", e.mesh_ptr, m.flags, sig);
    }

    // Overlay.
    let (mut img, w, h) = read_png(&shot)?;
    let (wf, hf) = (w as f32, h as f32);
    let land_file = snap.land.rsplit(['\\', '/']).next().unwrap_or("Land1.lnd").to_string();
    let land_path = find_case_insensitive(&cfg.root.join("Data/Landscape"), &land_file)?;
    let land = lnd::Land::parse(&std::fs::read(&land_path)?)?;
    for x in 0..=512usize {
        for z in 0..=512usize {
            let (dx, dz) = (x as f32 * 10.0 - snap.camera.eye[0], z as f32 * 10.0 - snap.camera.eye[2]);
            let near = dx * dx + dz * dz < 250.0 * 250.0;
            if !near && (x % 4 != 0 || z % 4 != 0) {
                continue;
            }
            let p = [x as f32 * lnd::CELL_SIZE, land.height(x, z), z as f32 * lnd::CELL_SIZE];
            if let Some([px, py]) = project(&snap.camera, p, wf, hf) {
                dot(&mut img, w, h, px, py, 1, [0, 255, 0]);
            }
        }
    }
    let mut errs: Vec<f32> = snap
        .entities
        .iter()
        .map(|e| e.matrix[10] - crate::land_height_at(&land, e.matrix[9], e.matrix[11]))
        .collect();
    errs.sort_by(f32::total_cmp);
    if !errs.is_empty() {
        println!(
            "entity y - terrain height: min {:.2} median {:.2} max {:.2}",
            errs[0],
            errs[errs.len() / 2],
            errs[errs.len() - 1]
        );
    }
    // Wireframes of nearby entities with their real meshes.
    let pack = bw1_formats::pack::Pack::parse(&std::fs::read(cfg.root.join("Data/AllMeshes.g3d"))?)?;
    let raws = pack.meshes()?;
    let mut baked = std::collections::HashMap::new();
    for e in &snap.entities {
        let d = bw1_bridge_dist(&snap.camera.eye, &[e.matrix[9], e.matrix[10], e.matrix[11]]);
        if e.mesh < 0 || d > 120.0 {
            continue;
        }
        let sections = baked.entry(e.mesh).or_insert_with(|| {
            bw1_formats::l3d::Mesh::parse(raws[e.mesh as usize]).map(|m| crate::mesh_export::bake(&m)).unwrap_or_default()
        });
        for s in sections.iter() {
            for t in s.indices.chunks_exact(3) {
                let pts: Vec<Option<[f32; 2]>> = t
                    .iter()
                    .map(|&i| project(&snap.camera, crate::mesh_export::transform(&e.matrix, s.positions[i as usize], true), wf, hf))
                    .collect();
                for k in 0..3 {
                    if let (Some(a), Some(b)) = (pts[k], pts[(k + 1) % 3]) {
                        line(&mut img, w, h, a, b, [255, 255, 0]);
                    }
                }
            }
        }
    }
    for e in &snap.entities {
        let p = [e.matrix[9], e.matrix[10], e.matrix[11]];
        if let Some([px, py]) = project(&snap.camera, p, wf, hf) {
            dot(&mut img, w, h, px, py, 3, [255, 0, 0]);
        }
    }
    write_png(&a.out.join("overlay.png"), &img, w, h)?;
    Ok(())
}

fn find_case_insensitive(dir: &Path, name: &str) -> Result<PathBuf> {
    for e in std::fs::read_dir(dir)? {
        let e = e?;
        if e.file_name().to_string_lossy().eq_ignore_ascii_case(name) {
            return Ok(e.path());
        }
    }
    anyhow::bail!("{name} not found in {}", dir.display())
}

fn dot(img: &mut [u8], w: u32, h: u32, x: f32, y: f32, r: i32, c: [u8; 3]) {
    for dy in -r..=r {
        for dx in -r..=r {
            let (px, py) = (x as i32 + dx, y as i32 + dy);
            if px >= 0 && py >= 0 && (px as u32) < w && (py as u32) < h {
                let o = ((py as u32 * w + px as u32) * 4) as usize;
                img[o..o + 3].copy_from_slice(&c);
            }
        }
    }
}

pub(crate) fn read_png(p: &Path) -> Result<(Vec<u8>, u32, u32)> {
    let mut dec = png::Decoder::new(std::io::BufReader::new(std::fs::File::open(p)?));
    dec.set_transformations(png::Transformations::EXPAND | png::Transformations::ALPHA);
    let mut r = dec.read_info().context("png")?;
    let mut buf = vec![0; r.output_buffer_size()];
    let info = r.next_frame(&mut buf)?;
    buf.truncate(info.buffer_size());
    let (w, h) = (info.width, info.height);
    let rgba = match info.color_type {
        png::ColorType::Rgba => buf,
        png::ColorType::Rgb => buf.chunks(3).flat_map(|c| [c[0], c[1], c[2], 255]).collect(),
        other => anyhow::bail!("unexpected png color type {other:?}"),
    };
    Ok((rgba, w, h))
}

fn write_png(p: &Path, px: &[u8], w: u32, h: u32) -> Result<()> {
    crate::write_png(p, &bw1_formats::Rgba8Image { width: w, height: h, pixels: px.to_vec() })
}

fn bw1_bridge_dist(a: &[f32; 3], b: &[f32; 3]) -> f32 {
    ((a[0] - b[0]).powi(2) + (a[1] - b[1]).powi(2) + (a[2] - b[2]).powi(2)).sqrt()
}

fn line(img: &mut [u8], w: u32, h: u32, a: [f32; 2], b: [f32; 2], c: [u8; 3]) {
    let n = ((b[0] - a[0]).abs().max((b[1] - a[1]).abs()) as i32).clamp(1, 4000);
    for i in 0..=n {
        let t = i as f32 / n as f32;
        dot(img, w, h, a[0] + (b[0] - a[0]) * t, a[1] + (b[1] - a[1]) * t, 0, c);
    }
}
