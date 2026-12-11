//! A running game: a Drydock or Theseus child process plus the state reader.

use crate::drydock::Drydock;
use crate::game::{Reader, Snapshot};
use anyhow::{Context, Result};
use serde::{Deserialize, Serialize};
use serde_json::{Value, json};
use std::path::PathBuf;

#[derive(Clone, Debug, Serialize, Deserialize)]
pub struct Config {
    /// The `drydock` binary.
    #[serde(default)]
    pub drydock: Option<PathBuf>,
    /// The game translated by Theseus (`out/bw1` there), to run instead of
    /// Drydock. It runs natively and so much faster, but cannot save or
    /// restore checkpoints.
    #[serde(default)]
    pub theseus: Option<PathBuf>,
    /// Game installation directory (mounted read-only as `C:\GAME`).
    pub root: PathBuf,
    /// The executable; v1.20 (`runblack-decrypted.exe` from bw1-decomp) is the
    /// version whose memory layout `game.rs` knows. Theseus has it built in.
    #[serde(default)]
    pub exe: PathBuf,
    #[serde(default)]
    pub reg: Vec<PathBuf>,
    /// Persist guest file and registry writes (profiles, saves) here. Drydock
    /// and Theseus keep them differently, so give each its own.
    #[serde(default)]
    pub overlay: Option<PathBuf>,
    /// Start from a Drydock checkpoint instead of process start.
    #[serde(default)]
    pub restore: Option<PathBuf>,
    #[serde(default)]
    pub artifacts: Option<PathBuf>,
    /// `meshes.json` from `bw1 export-meshes`, to recognise meshes the game loads
    /// from their own files (the temple, creatures, the intro family).
    #[serde(default)]
    pub meshes: Option<PathBuf>,
    /// Drydock audio output: "device" plays through the host's speakers, "discard"
    /// (the default) mixes and drops. See `drydock run --help` for the others.
    #[serde(default)]
    pub audio: Option<String>,
    /// Display refresh rate for the guest. The game draws one frame per vertical
    /// blank, and each frame's transform and lighting is emulated, so a lower rate
    /// makes the game run faster. We interpolate between snapshots anyway.
    /// Drydock only: under Theseus the game draws as often as it can.
    #[serde(default)]
    pub refresh_hz: Option<u32>,
}

pub struct Session {
    pub dd: Drydock,
    /// Whether the guest can be saved to a checkpoint (Drydock can, Theseus not).
    checkpoints: bool,
    reader: Reader,
    land: String,
    pub frames: u64,
    pub virtual_s: f64,
    pub screen: (u32, u32),
    /// Set once the game has stopped running: its exit code, or `None` inside if it
    /// halted without exiting (a crash Drydock could not continue past).
    pub ended: Option<Option<u32>>,
    /// Why the game halted, from Drydock's diagnostics.
    pub halt: Option<String>,
    /// Where to write Drydock's report when the game halts.
    pub halt_report: Option<PathBuf>,
    /// The guest stops where it sets its camera (see [`crate::camera`]).
    hooked: bool,
    /// The pose to give the game's camera there, if any.
    pub drive: Option<crate::camera::Drive>,
    /// What the last such stop found and did.
    pub link: crate::camera::Link,
    /// How many times Drydock says the game has put the cursor somewhere itself.
    cursor_sets: Option<u64>,
    /// The last time it did so since the session opened.
    pub cursor_set: Option<CursorSet>,
    /// The last of those that whoever sends the mouse says it has followed, once it
    /// has said so at all (see `runner`).
    pub cursor_followed: Option<u64>,
}

/// The game put the cursor somewhere itself (`LHMouse::SetPosition`, as it does when
/// the middle button is let go after turning the camera): the `sets`th time, to `x`,
/// `y` of the game's screen. On Windows the mouse goes on from there.
#[derive(Clone, Copy, Debug, PartialEq, Serialize)]
pub struct CursorSet {
    pub sets: u64,
    pub x: i32,
    pub y: i32,
}

impl Session {
    pub fn open(cfg: &Config) -> Result<Self> {
        let (binary, halt_report) = match (&cfg.theseus, &cfg.drydock) {
            (Some(theseus), _) => (theseus, "theseus-halt.json"),
            (None, Some(drydock)) => (drydock, "drydock-halt.json"),
            (None, None) => anyhow::bail!("the config names neither drydock nor theseus"),
        };
        let mut dd = Drydock::spawn(binary)?;
        let mut p = json!({
            "exe": cfg.exe,
            "root": cfg.root,
            "audio": cfg.audio.as_deref().unwrap_or("discard"),
            "reg": cfg.reg,
        });
        if let Some(o) = &cfg.overlay {
            p["overlay"] = json!(o);
        }
        if let Some(r) = &cfg.restore {
            p["restore"] = json!(r);
        }
        if let Some(a) = &cfg.artifacts {
            p["artifacts"] = json!(a);
        }
        if let Some(hz) = cfg.refresh_hz {
            p["refresh_hz"] = json!(hz);
        }
        let opened = dd.call("open", p).with_context(|| format!("opening the game in {}", binary.display()))?;
        let state = dd.call("state", json!({}))?;
        let mut reader = Reader::default();
        if let Some(path) = &cfg.meshes {
            (reader.signatures, reader.scaffolds, reader.eye_meshes) = load_signatures(path).with_context(|| format!("reading {}", path.display()))?;
        }
        Ok(Self {
            dd,
            checkpoints: cfg.theseus.is_none(),
            reader,
            land: String::new(),
            frames: state["frames_presented"].as_u64().unwrap_or(0),
            virtual_s: opened["virtual_s"].as_f64().unwrap_or(0.0),
            screen: (800, 600),
            ended: None,
            halt: None,
            halt_report: cfg.overlay.as_ref().and_then(|o| Some(o.parent()?.join(halt_report))),
            hooked: false,
            drive: None,
            link: Default::default(),
            cursor_sets: None,
            cursor_set: None,
            cursor_followed: None,
        })
    }

    /// From now on the game's camera can be driven with [`Self::drive`], each
    /// snapshot says what the game's own camera wanted (its `link`), and has the
    /// objects all round the camera instead of only those the game had in view.
    pub fn hook_camera(&mut self) -> Result<()> {
        if !self.hooked {
            crate::camera::install(&mut self.dd)?;
            self.hooked = true;
        }
        Ok(())
    }

    /// Advance the guest by up to `seconds` of virtual time, stopping early at a
    /// presented frame. Returns whether a frame was presented.
    pub fn advance(&mut self, seconds: f64) -> Result<bool> {
        let mut r = self.dd.call("run", json!({ "seconds": seconds, "until_present": true }))?;
        self.note_cursor(&r);
        // The game is about to set its camera: see to that, and carry on.
        while r["stop"]["Breakpoint"]["addr"].as_u64() == Some(crate::camera::HOOK as u64) {
            let frame = r["frames_presented"].as_u64().unwrap_or(self.frames) + 1;
            self.link = crate::camera::stopped(&mut self.dd, self.drive, &self.link, frame)?;
            r = self.dd.call("run", json!({ "seconds": seconds, "until_present": true }))?;
            self.note_cursor(&r);
        }
        self.virtual_s = r["virtual_s"].as_f64().unwrap_or(self.virtual_s);
        let frames = r["frames_presented"].as_u64().unwrap_or(self.frames);
        let presented = frames != self.frames;
        // Drydock's RunStop, serialised externally tagged.
        match &r["stop"] {
            Value::Object(o) if o.contains_key("Exited") => {
                self.ended = Some(o["Exited"]["code"].as_u64().map(|c| c as u32));
            }
            Value::String(s) if s == "Halted" => {
                self.ended = Some(None);
                let state = self.dd.call("state", json!({})).unwrap_or_default();
                self.halt = Some(serde_json::to_string(&state["halt"]).unwrap_or_default());
                // Keep Drydock's full report for diagnosing it.
                if let (Some(path), Ok(report)) = (&self.halt_report, self.dd.call("report", json!({}))) {
                    let _ = std::fs::write(path, serde_json::to_vec_pretty(&report).unwrap_or_default());
                }
            }
            _ => {}
        }
        self.frames = frames;
        Ok(presented)
    }

    /// Take from a `run`'s result whether the game has moved the cursor itself. No
    /// input reaches the game during a run, so the cursor is then where it put it.
    fn note_cursor(&mut self, r: &Value) {
        let c = &r["cursor"];
        let (Some(sets), Some(x), Some(y)) = (c["sets"].as_u64(), c["x"].as_i64(), c["y"].as_i64()) else { return };
        if self.cursor_sets.is_some_and(|before| before != sets) {
            self.cursor_set = Some(CursorSet { sets, x: x as i32, y: y as i32 });
        }
        self.cursor_sets = Some(sets);
    }

    /// Read the camera and visible objects. Call right after a presented frame,
    /// when the game's draw list is complete.
    pub fn snapshot(&mut self) -> Result<Snapshot> {
        let mut snap = Snapshot { virtual_s: self.virtual_s, frame: self.frames, ..Default::default() };
        if !Reader::in_game(&mut self.dd)? {
            return Ok(snap);
        }
        let land = Reader::land_filename(&mut self.dd)?;
        if land != self.land {
            self.reader.reset();
            self.land = land.clone();
        }
        snap.land = land;
        snap.camera = Reader::camera(&mut self.dd)?;
        snap.sky = Reader::sky(&mut self.dd)?;
        // All round the camera only while the game set its camera for this frame where
        // we can drive it: in a temple's rooms it does not, and neither are its
        // objects those of the land round the camera.
        let wide = self.hooked && self.link.frame == self.frames;
        (snap.entities, snap.posed) = self.reader.entities(&mut self.dd, wide.then_some(&snap.camera))?;
        snap.link = self.hooked.then_some(self.link);
        snap.cursor_set = self.cursor_set;
        snap.mists = Reader::mists(&mut self.dd)?;
        snap.hand = self.reader.hand(&mut self.dd)?;
        if snap.hand.is_some() {
            snap.hand_place = crate::hand::place(&mut self.dd, &snap.camera, self.screen)?;
        }
        let at = crate::hand::position(&mut self.dd)?;
        snap.hud = crate::hud::read(&mut self.dd, at)?;
        Ok(snap)
    }

    pub fn object_type_name(&self, t: u32) -> Option<&str> {
        self.reader.names.get(&t).map(String::as_str)
    }

    /// Queue input events (Drydock protocol JSON) for immediate delivery.
    pub fn input(&mut self, events: Vec<Value>) -> Result<()> {
        if !events.is_empty() {
            self.dd.call("input", json!({ "events": events }))?;
        }
        Ok(())
    }

    /// The frame the game last presented, as RGBA8.
    pub fn frame(&mut self) -> Result<Frame> {
        let r = self.dd.call("screenshot", json!({}))?;
        // Theseus sends the pixels as they are.
        if let Some(rgba) = r["rgba_base64"].as_str() {
            let (width, height) = (r["width"].as_u64().context("screenshot: no width")? as u32, r["height"].as_u64().context("screenshot: no height")? as u32);
            self.screen = (width, height);
            return Ok(Frame { width, height, rgba: crate::drydock::decode_base64(rgba)? });
        }
        let png = crate::drydock::decode_base64(r["png_base64"].as_str().context("screenshot: no png_base64")?)?;
        let mut dec = png::Decoder::new(std::io::Cursor::new(png));
        dec.set_transformations(png::Transformations::EXPAND | png::Transformations::STRIP_16);
        let mut reader = dec.read_info()?;
        let mut buf = vec![0; reader.output_buffer_size()];
        let info = reader.next_frame(&mut buf)?;
        buf.truncate(info.buffer_size());
        let rgba = match info.color_type {
            png::ColorType::Rgba => buf,
            png::ColorType::Rgb => buf.chunks_exact(3).flat_map(|p| [p[0], p[1], p[2], 255]).collect(),
            t => anyhow::bail!("screenshot: unexpected colour type {t:?}"),
        };
        self.screen = (info.width, info.height);
        Ok(Frame { width: info.width, height: info.height, rgba })
    }

    pub fn screenshot(&mut self, path: &std::path::Path) -> Result<()> {
        let frame = self.frame()?;
        let mut enc = png::Encoder::new(std::io::BufWriter::new(std::fs::File::create(path)?), frame.width, frame.height);
        enc.set_color(png::ColorType::Rgba);
        enc.set_depth(png::BitDepth::Eight);
        enc.write_header()?.write_image_data(&frame.rgba)?;
        Ok(())
    }

    /// Save a checkpoint of the guest to `path`. Under Theseus, which cannot,
    /// this does nothing.
    pub fn checkpoint(&mut self, path: &std::path::Path, label: &str) -> Result<()> {
        if self.checkpoints {
            self.dd.call("checkpoint.save", json!({ "path": path, "label": label }))?;
        }
        Ok(())
    }
}

/// A frame of the game's own output.
pub struct Frame {
    pub width: u32,
    pub height: u32,
    pub rgba: Vec<u8>,
}

/// Signature → index for the meshes outside the pack (first one wins), each
/// building's scaffolding, and the meshes of the intro family's eyes.
type Signatures = (std::collections::HashMap<String, i32>, std::collections::HashMap<i32, i32>, std::collections::HashSet<i32>);
fn load_signatures(path: &std::path::Path) -> Result<Signatures> {
    #[derive(serde::Deserialize)]
    struct Entry {
        index: i32,
        #[serde(default)]
        signature: String,
        #[serde(default)]
        scaffold: Option<i32>,
        #[serde(default)]
        name: String,
    }
    let entries: Vec<Entry> = serde_json::from_slice(&std::fs::read(path)?)?;
    let mut map = std::collections::HashMap::new();
    let mut scaffolds = std::collections::HashMap::new();
    let mut eyes = std::collections::HashSet::new();
    for e in entries {
        if e.name.starts_with("Misc_Eyes_") {
            eyes.insert(e.index);
        }
        if let Some(s) = e.scaffold {
            scaffolds.insert(e.index, s);
        }
        if e.index >= 1000 && !e.signature.is_empty() {
            map.entry(e.signature).or_insert(e.index);
        }
    }
    Ok((map, scaffolds, eyes))
}
