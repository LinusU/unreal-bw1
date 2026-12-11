use anyhow::{Context, Result, bail};
use bw1_formats::{l3d, lnd, pack};
use std::path::Path;

mod land_export;
mod mesh_export;
mod probe;
mod upscale;

fn main() -> Result<()> {
    let args: Vec<String> = std::env::args().skip(1).collect();
    match args.first().map(String::as_str) {
        Some("land-info") => land_info(Path::new(&args[1])),
        Some("export-land") => {
            let m = land_export::export(Path::new(&args[1]), Path::new(&args[2]))?;
            println!("{}", serde_json::to_string_pretty(&m)?);
            Ok(())
        }
        Some("probe") => {
            let mut a = probe::ProbeArgs {
                config: "local/bw1.json".into(),
                restore: None,
                advance: 0.0,
                out: "local/probe".into(),
            };
            let mut it = args[1..].iter();
            while let Some(k) = it.next() {
                let v = it.next().context("missing value")?;
                match k.as_str() {
                    "--config" => a.config = v.into(),
                    "--restore" => a.restore = Some(v.into()),
                    "--advance" => a.advance = v.parse()?,
                    "--out" => a.out = v.into(),
                    _ => bail!("unknown option {k}"),
                }
            }
            probe::run(a)
        }
        Some("export-meshes") => {
            let header = args.get(3).map(Path::new);
            let e = mesh_export::export(Path::new(&args[1]), header, Path::new(&args[2]))?;
            println!("exported {} meshes", e.len());
            Ok(())
        }
        Some("textures-out") => {
            let n = upscale::out(Path::new(&args[1]), Path::new(&args[2]), &args[3..])?;
            println!("wrote {n} textures to upscale");
            Ok(())
        }
        Some("textures-back") => {
            let n = upscale::back(Path::new(&args[1]), Path::new(&args[2]))?;
            println!("cut out {n} textures");
            Ok(())
        }
        Some("bench") => bench(args.get(1).map(String::as_str).unwrap_or("local/bw1.json"), args.get(2).map_or(Ok(10.0), |s| s.parse())?),
        Some("input-test") => input_test(args.get(1).map(String::as_str).unwrap_or("local/bw1.json"), Path::new(args.get(2).map(String::as_str).unwrap_or("local/probe"))),
        Some("camera-test") => camera_test(args.get(1).map(String::as_str).unwrap_or("local/bw1.json"), args.get(2).map(Path::new)),
        Some("pack-info") => pack_info(Path::new(&args[1])),
        Some("mesh-info") => mesh_info(Path::new(&args[1]), &args[2..]),
        _ => bail!("usage: bw1 land-info <file.lnd> | pack-info <file.g3d>"),
    }
}

fn land_info(path: &Path) -> Result<()> {
    let land = lnd::Land::parse(&std::fs::read(path)?)?;
    water_stats(&land);
    let (mut lo, mut hi) = (f32::MAX, f32::MIN);
    for z in 0..=512 {
        for x in 0..=512 {
            let h = land.height(x, z);
            lo = lo.min(h);
            hi = hi.max(h);
        }
    }
    println!(
        "blocks {} countries {} materials {} height {lo}..{hi}",
        land.blocks.len(),
        land.countries.len(),
        land.materials.len()
    );
    for (i, c) in land.countries.iter().enumerate() {
        println!("country {i}: type {}", c.terrain_type);
    }
    Ok(())
}

fn pack_info(path: &Path) -> Result<()> {
    let p = pack::Pack::parse(&std::fs::read(path)?)?;
    let meshes = p.meshes()?;
    let tex = p.texture_ids()?;
    println!("blocks {} meshes {} textures {}", p.blocks.len(), meshes.len(), tex.len());
    let (mut ok, mut prims, mut verts) = (0, 0, 0);
    for (i, m) in meshes.iter().enumerate() {
        match l3d::Mesh::parse(m) {
            Ok(mesh) => {
                ok += 1;
                for s in &mesh.submeshes {
                    prims += s.primitives.len();
                    verts += s.primitives.iter().map(|p| p.vertices.len()).sum::<usize>();
                }
            }
            Err(e) => println!("mesh {i}: {e:#}"),
        }
    }
    println!("parsed {ok} meshes, {prims} primitives, {verts} vertices");
    let mut bad = 0;
    for id in &tex {
        if let Err(e) = p.texture(*id).with_context(|| format!("texture {id:x}")) {
            bad += 1;
            if bad < 5 {
                println!("{e:#}");
            }
        }
    }
    println!("textures failing: {bad}");
    Ok(())
}

pub fn mesh_bounds(mesh: &l3d::Mesh) -> ([f32; 3], [f32; 3]) {
    let mut lo = [f32::MAX; 3];
    let mut hi = [f32::MIN; 3];
    if let Some(s) = mesh.submeshes.first() {
        for p in &s.primitives {
            for v in &p.vertices {
                for k in 0..3 {
                    lo[k] = lo[k].min(v.position[k]);
                    hi[k] = hi[k].max(v.position[k]);
                }
            }
        }
    }
    (lo, hi)
}

fn mesh_info(path: &Path, ids: &[String]) -> Result<()> {
    let p = pack::Pack::parse(&std::fs::read(path)?)?;
    let meshes = p.meshes()?;
    for id in ids {
        let i: usize = id.parse()?;
        let m = l3d::Mesh::parse(meshes[i])?;
        let (lo, hi) = mesh_bounds(&m);
        println!(
            "mesh {i}: flags {:#x} submeshes {} skins {} lo {lo:?} hi {hi:?}",
            m.flags,
            m.submeshes.len(),
            m.skins.len()
        );
        for (si, s) in m.submeshes.iter().enumerate() {
            println!(
                "  sub {si}: flags {:#x} lod {} bones {} prims {} verts {}",
                s.flags,
                s.lod_mask(),
                s.bones.len(),
                s.primitives.len(),
                s.primitives.iter().map(|p| p.vertices.len()).sum::<usize>()
            );
        }
    }
    Ok(())
}

pub fn dump_land_materials(land: &lnd::Land, out: &Path) -> Result<()> {
    std::fs::create_dir_all(out)?;
    for (i, m) in land.materials.iter().enumerate() {
        let img = m.to_rgba();
        let mut avg = [0u64; 3];
        for px in img.pixels.chunks(4) {
            for k in 0..3 {
                avg[k] += px[k] as u64;
            }
        }
        let n = (img.pixels.len() / 4) as u64;
        println!("material {i}: type {} avg {:?}", m.terrain_type, avg.map(|a| a / n));
        write_png(&out.join(format!("land_material_{i:02}.png")), &img)?;
    }
    Ok(())
}

pub fn write_png(path: &Path, img: &bw1_formats::Rgba8Image) -> Result<()> {
    let f = std::io::BufWriter::new(std::fs::File::create(path)?);
    let mut e = png::Encoder::new(f, img.width, img.height);
    e.set_color(png::ColorType::Rgba);
    e.set_depth(png::BitDepth::Eight);
    e.write_header()?.write_image_data(&img.pixels)?;
    Ok(())
}

pub fn water_stats(land: &lnd::Land) {
    let mut by_alt = std::collections::BTreeMap::<u8, [u32; 4]>::new();
    for z in 0..512 {
        for x in 0..512 {
            let c = land.cell(x, z);
            let e = by_alt.entry(c.altitude).or_default();
            e[0] += 1;
            e[1] += c.has_water() as u32;
            e[2] += c.full_water() as u32;
            e[3] += c.coastline() as u32;
        }
    }
    for (a, v) in by_alt.iter().take(30) {
        println!("alt {a}: cells {} water {} full {} coast {}", v[0], v[1], v[2], v[3]);
    }
}

/// Bilinear height of the game's terrain at a world position (metres).
pub fn land_height_at(land: &lnd::Land, x: f32, z: f32) -> f32 {
    let (cx, cz) = (x / lnd::CELL_SIZE, z / lnd::CELL_SIZE);
    let (x0, z0) = (cx.floor().max(0.0) as usize, cz.floor().max(0.0) as usize);
    let (tx, tz) = (cx - x0 as f32, cz - z0 as f32);
    let h = |a, b| land.height(a, b);
    let a = h(x0, z0) * (1.0 - tz) + h(x0, z0 + 1) * tz;
    let b = h(x0 + 1, z0) * (1.0 - tz) + h(x0 + 1, z0 + 1) * tz;
    a * (1.0 - tx) + b * tx
}

pub fn write_gray_png(path: &Path, w: u32, h: u32, px: &[u8]) -> Result<()> {
    let f = std::io::BufWriter::new(std::fs::File::create(path)?);
    let mut e = png::Encoder::new(f, w, h);
    e.set_color(png::ColorType::Grayscale);
    e.set_depth(png::BitDepth::Eight);
    e.write_header()?.write_image_data(px)?;
    Ok(())
}

/// Run the game as the renderer does (advance to each frame, then snapshot) and
/// report guest speed and how much memory each snapshot reads.
fn bench(config: &str, wall: f64) -> Result<()> {
    let mut cfg: bw1_bridge::Config = serde_json::from_slice(&std::fs::read(config)?)?;
    cfg.audio = None; // silent: these are measurements
    let mut s = bw1_bridge::Session::open(&cfg)?;
    let (v0, b0, t0) = (s.virtual_s, s.dd.bytes_read, std::time::Instant::now());
    let (mut snaps, mut snap_time, mut entities) = (0u32, std::time::Duration::ZERO, 0usize);
    let mut last = f64::NEG_INFINITY;
    while t0.elapsed().as_secs_f64() < wall {
        if s.advance(0.1)? && s.virtual_s - last >= bw1_bridge::runner::SNAPSHOT_INTERVAL {
            last = s.virtual_s;
            let t = std::time::Instant::now();
            entities = s.snapshot()?.entities.len();
            snap_time += t.elapsed();
            snaps += 1;
        }
    }
    let dt = t0.elapsed().as_secs_f64();
    let n = snaps.max(1);
    println!(
        "speed {:.2}x, {} snapshots ({:.1}/guest s), {:.0} KiB and {:.1} ms each, {} entities",
        (s.virtual_s - v0) / dt,
        snaps,
        snaps as f64 / (s.virtual_s - v0),
        (s.dd.bytes_read - b0) as f64 / 1024.0 / n as f64,
        snap_time.as_secs_f64() * 1000.0 / n as f64,
        entities
    );
    Ok(())
}

/// Send the events the renderer forwards (wheel, a left-button drag, a key) and
/// print the game camera after each, with the game's own frame for comparison.
fn input_test(config: &str, out: &Path) -> Result<()> {
    use serde_json::json;
    let mut cfg: bw1_bridge::Config = serde_json::from_slice(&std::fs::read(config)?)?;
    cfg.audio = None; // silent: these are measurements
    let mut s = bw1_bridge::Session::open(&cfg)?;
    std::fs::create_dir_all(out)?;
    let step = |s: &mut bw1_bridge::Session, label: &str, events: Vec<serde_json::Value>, secs: f64| -> Result<()> {
        for e in events {
            s.input(vec![e])?;
            s.advance(1.0 / 30.0)?;
        }
        let end = s.virtual_s + secs;
        // Drydock's clock is in nanoseconds: stop within a microsecond of the target.
        while end - s.virtual_s > 1e-6 {
            s.advance(end - s.virtual_s)?;
        }
        let c = s.snapshot()?.camera;
        println!("{label:>10}: eye {:?} focus {:?}", c.eye.map(|v| (v * 10.0).round() / 10.0), c.focus.map(|v| (v * 10.0).round() / 10.0));
        s.screenshot(&out.join(format!("input_{label}.png")))
    };
    step(&mut s, "start", vec![json!({"type": "mouse_move", "x": 400, "y": 300})], 1.0)?;
    step(&mut s, "wheel_out", (0..6).map(|_| json!({"type": "wheel", "delta": -120})).collect(), 2.0)?;
    step(&mut s, "wheel_in", (0..6).map(|_| json!({"type": "wheel", "delta": 120})).collect(), 2.0)?;
    let mut drag = vec![json!({"type": "mouse_move", "x": 400, "y": 400}), json!({"type": "mouse_button", "button": 0, "down": true})];
    drag.extend((1..=10).map(|i| json!({"type": "mouse_move", "x": 400, "y": 400 - i * 15})));
    drag.push(json!({"type": "mouse_button", "button": 0, "down": false}));
    step(&mut s, "drag_left", drag, 1.5)?;
    // Both buttons held while moving vertically zooms in the original controls.
    let mut both = vec![json!({"type": "mouse_move", "x": 400, "y": 300}), json!({"type": "mouse_button", "button": 0, "down": true}), json!({"type": "mouse_button", "button": 1, "down": true})];
    both.extend((1..=10).map(|i| json!({"type": "mouse_move", "x": 400, "y": 300 + i * 15})));
    both.push(json!({"type": "mouse_button", "button": 0, "down": false}));
    both.push(json!({"type": "mouse_button", "button": 1, "down": false}));
    step(&mut s, "both_drag", both, 1.5)?;
    let mut mid = vec![json!({"type": "mouse_move", "x": 400, "y": 300}), json!({"type": "mouse_button", "button": 2, "down": true})];
    mid.extend((1..=10).map(|i| json!({"type": "mouse_move", "x": 400 + i * 15, "y": 300})));
    mid.push(json!({"type": "mouse_button", "button": 2, "down": false}));
    step(&mut s, "mid_drag", mid, 1.5)?;
    // Arrow-left (VK_LEFT, scan 0x4B extended) held for a second rotates the camera.
    let mut key = vec![json!({"type": "key", "vk": 0x25, "scan": 0x4B, "extended": true, "down": true})];
    key.extend((0..30).map(|_| json!({"type": "mouse_move", "x": 400, "y": 300})));
    key.push(json!({"type": "key", "vk": 0x25, "scan": 0x4B, "extended": true, "down": false}));
    step(&mut s, "key_left", key, 1.0)?;
    Ok(())
}

/// Drive the game's camera round its focus from outside (see `bw1_bridge::camera`)
/// and check that each frame is drawn with the pose it was given, that the game's
/// own camera then has nowhere else it wants to be, and that the land round the
/// camera comes with its objects.
fn camera_test(config: &str, restore: Option<&Path>) -> Result<()> {
    use bw1_bridge::camera::{Drive, Pose};
    use serde_json::json;
    let mut cfg: bw1_bridge::Config = serde_json::from_slice(&std::fs::read(config)?)?;
    cfg.audio = None;
    cfg.overlay = None;
    if let Some(r) = restore {
        cfg.restore = Some(r.into());
    }
    let mut s = bw1_bridge::Session::open(&cfg)?;
    let frame = |s: &mut bw1_bridge::Session| -> Result<bw1_bridge::Snapshot> {
        while !s.advance(0.1)? {
            if s.ended.is_some() {
                bail!("the game ended");
            }
        }
        s.snapshot()
    };
    // What a frame costs, emulated and read, with the objects in view and with those all round.
    let timed = |s: &mut bw1_bridge::Session| -> Result<(bw1_bridge::Snapshot, f64)> {
        let wall = std::time::Instant::now();
        let mut last = frame(s)?;
        for _ in 1..20 {
            last = frame(s)?;
        }
        Ok((last, wall.elapsed().as_secs_f64() * 50.0))
    };
    let (before, ms) = timed(&mut s)?;
    println!("in view: {} objects ({} animated), {ms:.1} ms a frame, camera {:?}", before.entities.len(), before.posed.len(), before.camera.eye);
    // Something the hand names when it is over it, for the picking check below:
    // what the game says, and where the hand is then.
    let point = |s: &mut bw1_bridge::Session, x: i32, y: i32| -> Result<(String, Option<[f32; 3]>)> {
        s.input(vec![json!({"type": "mouse_move", "x": x, "y": y})])?;
        let mut snap = frame(s)?;
        for _ in 1..6 {
            snap = frame(s)?;
        }
        let said = snap.hud.prompts.first().map(|p| p.text.clone()).unwrap_or_default();
        let at = snap.hand.as_ref().filter(|h| !h.positions.is_empty()).map(|h| {
            let n = h.positions.len() as f32;
            std::array::from_fn(|k| h.positions.iter().map(|p| p[k]).sum::<f32>() / n)
        });
        Ok((said, at))
    };
    let mut named: Option<(String, [f32; 3])> = None;
    'scan: for y in (100..600).step_by(100) {
        for x in (100..800).step_by(100) {
            if let (said, Some(at)) = point(&mut s, x, y)? {
                if !said.is_empty() && said != "Move" {
                    println!("the hand at {x}, {y} says {said:?}");
                    named = Some((said, at));
                    break 'scan;
                }
            }
        }
    }
    s.hook_camera()?;
    let (start, ms) = timed(&mut s)?;
    let link = start.link.context("no camera link")?;
    println!(
        "round the camera: {} objects ({} animated), {ms:.1} ms a frame; drivable {}, features {:#x}",
        start.entities.len(),
        start.posed.len(),
        link.drivable,
        link.features
    );
    if !link.drivable {
        println!("the camera is not the player's to move here");
        return Ok(());
    }
    let (eye, focus) = (start.camera.eye, start.camera.focus);
    let (dx, dz) = (eye[0] - focus[0], eye[2] - focus[2]);
    let (mut worst, mut drift) = (0f32, 0f32);
    let wall = std::time::Instant::now();
    const FRAMES: u32 = 60;
    for i in 1..=FRAMES {
        let a = (i as f32 * 2.0).to_radians();
        let pose = Pose { eye: [focus[0] + dx * a.cos() - dz * a.sin(), eye[1], focus[2] + dx * a.sin() + dz * a.cos()], focus };
        let last = s.drive.map(|d| d.pose);
        s.drive = Some(Drive { pose, sample: i });
        let snap = frame(&mut s)?;
        let link = snap.link.context("no camera link")?;
        if link.applied != Some(i) || link.frame != snap.frame {
            bail!("frame {i}: applied {:?} in frame {} of {}", link.applied, link.frame, snap.frame);
        }
        let off = |a: [f32; 3], b: [f32; 3]| (0..3).map(|k| (a[k] - b[k]).abs()).fold(0.0, f32::max);
        worst = worst.max(off(snap.camera.eye, pose.eye)).max(off(snap.camera.focus, pose.focus));
        if let Some(last) = last {
            // The game slides its focus along the line of sight to its own land:
            // only the eye and the direction say whether its camera stayed put.
            let sight = |p: &Pose| {
                let d: [f32; 3] = std::array::from_fn(|k| p.focus[k] - p.eye[k]);
                let l = d.iter().map(|v| v * v).sum::<f32>().sqrt().max(1e-6);
                d.map(|v| v / l)
            };
            drift = drift.max(off(link.wanted.eye, last.eye)).max(off(sight(&link.wanted), sight(&last)) * 100.0);
        }
    }
    let per_frame = wall.elapsed().as_secs_f64() * 1000.0 / FRAMES as f64;
    println!("{FRAMES} frames driven, {per_frame:.1} ms each: drawn within {worst} m of the pose given; the game's own camera wanted to be within {drift} m of the last");
    // Picking goes by the camera we gave: look at the named thing from round its
    // side, which puts it in the middle of the picture, and the hand there names it
    // again; look past it, and the hand in the middle does not.
    let mut picked = true;
    if let Some((said, at)) = &named {
        let from = start.camera.eye;
        let (sin, cos) = 40f32.to_radians().sin_cos();
        let (dx, dz) = (from[0] - at[0], from[2] - at[2]);
        let eye = [at[0] + dx * cos - dz * sin, from[1], at[2] + dx * sin + dz * cos];
        s.drive = Some(Drive { pose: Pose { eye, focus: *at }, sample: 1000 });
        let (there, _) = point(&mut s, 400, 300)?;
        let aside = [at[0] + 60.0 * cos, at[1], at[2] + 60.0 * sin];
        s.drive = Some(Drive { pose: Pose { eye, focus: aside }, sample: 1001 });
        let (elsewhere, _) = point(&mut s, 400, 300)?;
        picked = there == *said && elsewhere != *said;
        println!("looking at it from 40 degrees round, the hand in the middle says {there:?}; looking 60 m past it, {elsewhere:?}");
    } else {
        println!("nothing here that the hand names: picking not checked");
    }
    s.drive = None;
    let after = frame(&mut s)?;
    let link = after.link.context("no camera link")?;
    println!("released: applied {:?}, camera {:?}", link.applied, after.camera.eye);
    if worst > 1e-3 || drift > 1e-2 || link.applied.is_some() {
        bail!("the camera did not follow");
    }
    if !picked {
        bail!("the hand did not pick by the camera given");
    }
    Ok(())
}
