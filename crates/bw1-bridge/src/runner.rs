//! Runs a [`Session`] on its own thread in (approximately) real time, publishing the
//! newest snapshot and delivering queued input between guest frames.

use crate::game::Snapshot;
use crate::session::{Config, Session};
use anyhow::Result;
use serde_json::Value;
use std::collections::VecDeque;
use std::path::PathBuf;
use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::mpsc::{Receiver, Sender, channel};
use std::sync::{Arc, Mutex};
use std::thread::JoinHandle;
use std::time::{Duration, Instant};

#[derive(Default)]
pub struct Shared {
    pub snapshot: Option<Arc<Snapshot>>,
    pub error: Option<String>,
    /// Guest seconds advanced per wall second over the last second or so.
    pub speed: f64,
    pub screen: (u32, u32),
    /// The game has stopped: its exit code, or `None` inside if it halted.
    pub ended: Option<Option<u32>>,
    /// The game's own latest frame, while [`Runner::set_original`] is on.
    pub frame: Option<Arc<crate::session::Frame>>,
    /// Bumped for every new `frame`.
    pub frame_serial: u64,
    /// The guest is stopped after a presented frame, and `frame` and `snapshot` are
    /// both of that frame (see [`Runner::set_hold`]).
    pub held: bool,
    /// A checkpoint asked for with [`Runner::checkpoint`] is being written.
    pub checkpoint_pending: bool,
    /// Why the last checkpoint could not be written, if it could not.
    pub checkpoint_error: Option<String>,
}

/// Guest seconds between snapshots: at most 30 a second, which only matters when the
/// game presents faster (a refresh rate above 30 Hz). Reading every frame at 60 Hz cost
/// about as much as emulating it, and the renderer interpolates anyway.
pub const SNAPSHOT_INTERVAL: f64 = 1.0 / 30.0 - 0.002;

pub struct Runner {
    shared: Arc<Mutex<Shared>>,
    input: Sender<Value>,
    checkpoints: Sender<PathBuf>,
    stop: Arc<AtomicBool>,
    original: Arc<AtomicBool>,
    hold: Arc<AtomicBool>,
    thread: Option<JoinHandle<()>>,
}

impl Runner {
    pub fn start(cfg: Config) -> Self {
        let shared = Arc::new(Mutex::new(Shared { screen: (800, 600), ..Default::default() }));
        let (tx, rx) = channel();
        let (cp_tx, cp_rx) = channel();
        let stop = Arc::new(AtomicBool::new(false));
        let original = Arc::new(AtomicBool::new(false));
        let hold = Arc::new(AtomicBool::new(false));
        let thread = {
            let (shared, stop, original, hold) = (shared.clone(), stop.clone(), original.clone(), hold.clone());
            std::thread::Builder::new()
                .name("bw1-drydock".into())
                .spawn(move || {
                    if let Err(e) = run(cfg, &shared, rx, cp_rx, &stop, &original, &hold) {
                        shared.lock().unwrap().error = Some(format!("{e:#}"));
                    }
                })
                .expect("spawn bridge thread")
        };
        Self { shared, input: tx, checkpoints: cp_tx, stop, original, hold, thread: Some(thread) }
    }

    /// Also capture the game's own frames (costs a PNG round trip per frame).
    pub fn set_original(&self, on: bool) {
        self.original.store(on, Ordering::Relaxed);
    }

    /// Stop the guest after its next frame, publishing that frame and its snapshot
    /// together, until turned off again. Input stays queued meanwhile.
    pub fn set_hold(&self, on: bool) {
        // Cleared before asking and after releasing, so it never reports an old hold.
        if on {
            self.shared().held = false;
        }
        self.hold.store(on, Ordering::Relaxed);
        if !on {
            self.shared().held = false;
        }
    }

    /// Save a Drydock checkpoint of the guest to `path` before it runs any further.
    /// Asked while held, it is of the held frame. See `checkpoint_pending`.
    pub fn checkpoint(&self, path: PathBuf) {
        {
            let mut sh = self.shared();
            sh.checkpoint_pending = true;
            sh.checkpoint_error = None;
        }
        let _ = self.checkpoints.send(path);
    }

    pub fn shared(&self) -> std::sync::MutexGuard<'_, Shared> {
        self.shared.lock().unwrap()
    }

    pub fn send(&self, event: Value) {
        let _ = self.input.send(event);
    }
}

impl Drop for Runner {
    fn drop(&mut self) {
        self.stop.store(true, Ordering::Relaxed);
        if let Some(t) = self.thread.take() {
            let _ = t.join();
        }
    }
}

fn run(
    cfg: Config,
    shared: &Mutex<Shared>,
    input: Receiver<Value>,
    checkpoints: Receiver<PathBuf>,
    stop: &AtomicBool, original: &AtomicBool,
    hold: &AtomicBool,
) -> Result<()> {
    let mut s = Session::open(&cfg)?;
    let mut wall0 = Instant::now();
    let virt0 = s.virtual_s;
    let (mut speed_wall, mut speed_virt) = (Instant::now(), s.virtual_s);
    let mut last_snapshot = f64::NEG_INFINITY;
    // When the current hold began.
    let mut held_since: Option<Instant> = None;
    // Input not yet given to the guest.
    let mut pending: VecDeque<Value> = VecDeque::new();
    while !stop.load(Ordering::Relaxed) {
        // Before the hold check, so a held guest is saved as it is held.
        for path in checkpoints.try_iter() {
            let label = path.parent().and_then(|d| d.file_name()).map(|n| n.to_string_lossy().into_owned());
            let result = s.checkpoint(&path, label.as_deref().unwrap_or(""));
            let mut sh = shared.lock().unwrap();
            sh.checkpoint_pending = false;
            sh.checkpoint_error = result.err().map(|e| format!("{e:#}"));
        }
        if let Some(since) = held_since {
            if hold.load(Ordering::Relaxed) {
                std::thread::sleep(Duration::from_millis(5));
                continue;
            }
            // The held time is not time the guest has to catch up on.
            wall0 += since.elapsed();
            held_since = None;
        }
        // Keep guest time at or behind wall time; if emulation is slower than real
        // time the game simply runs slow.
        let ahead = (s.virtual_s - virt0) - wall0.elapsed().as_secs_f64();
        if ahead > 0.002 {
            std::thread::sleep(Duration::from_secs_f64(ahead.min(0.05)));
            continue;
        }
        // As late as can be, so the guest's next frame has the newest there is.
        pending.extend(input.try_iter());
        let events = next_input(&mut pending, &mut s)?;
        s.input(events)?;
        let presented = s.advance(0.1)?;
        if let Some(ended) = s.ended {
            let mut sh = shared.lock().unwrap();
            sh.ended = Some(ended);
            if let Some(halt) = &s.halt {
                sh.error = Some(format!("the game halted: {halt}"));
            }
            break;
        }
        if presented && hold.load(Ordering::Relaxed) {
            let frame = Arc::new(s.frame()?);
            let snap = Arc::new(s.snapshot()?);
            last_snapshot = s.virtual_s;
            let mut sh = shared.lock().unwrap();
            sh.screen = (frame.width, frame.height);
            sh.frame = Some(frame);
            sh.frame_serial += 1;
            sh.snapshot = Some(snap);
            sh.held = true;
            held_since = Some(Instant::now());
            continue;
        }
        // The game's own frame: every presented frame, in menus and loading too.
        if presented && original.load(Ordering::Relaxed) {
            let frame = Arc::new(s.frame()?);
            let mut sh = shared.lock().unwrap();
            sh.screen = (frame.width, frame.height);
            sh.frame = Some(frame);
            sh.frame_serial += 1;
        }
        if presented && s.virtual_s - last_snapshot >= SNAPSHOT_INTERVAL {
            last_snapshot = s.virtual_s;
            let snap = s.snapshot()?;
            let mut sh = shared.lock().unwrap();
            sh.snapshot = Some(Arc::new(snap));
            let dt = speed_wall.elapsed().as_secs_f64();
            if dt > 1.0 {
                sh.speed = (s.virtual_s - speed_virt) / dt;
                speed_wall = Instant::now();
                speed_virt = s.virtual_s;
            }
        }
    }
    Ok(())
}

/// Take the input for the guest's next frame off the queue.
///
/// Camera poses ride the same queue as the mouse (see [`Runner::send`]): the last one
/// taken is what the frame's camera becomes, so the game sees each mouse position with
/// the camera its sender showed it under. While the camera is driven, a button going
/// down or up ends the frame's input, so the game makes of a click what the player
/// saw when clicking, not what came after.
///
/// When the game puts the cursor somewhere itself, the mouse positions that follow
/// are of a mouse that does not know yet, and would put it back. A sender that
/// follows the game's cursor says so (`cursor_followed`, with the last move of the
/// game's it has made its own): from then on such positions are left out.
fn next_input(pending: &mut VecDeque<Value>, s: &mut Session) -> Result<Vec<Value>> {
    let mut events = Vec::new();
    while let Some(e) = pending.pop_front() {
        match e["type"].as_str() {
            Some("camera") => {
                s.hook_camera()?;
                s.drive = serde_json::from_value(e["drive"].clone()).ok();
            }
            Some("cursor_followed") => s.cursor_followed = e["sets"].as_u64(),
            Some("mouse_move") if stale_mouse(s.cursor_set.map(|c| c.sets), s.cursor_followed) => {}
            Some("mouse_button") if s.drive.is_some() => {
                events.push(e);
                break;
            }
            _ => events.push(e),
        }
    }
    Ok(events)
}

/// Whether a mouse position comes from before its sender knew of the game's last
/// move of the cursor (its `set`th), having `followed` those up to another.
fn stale_mouse(set: Option<u64>, followed: Option<u64>) -> bool {
    matches!((set, followed), (Some(set), Some(followed)) if followed < set)
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn mouse_positions_are_left_out_only_until_the_games_cursor_is_followed() {
        // The game has not moved the cursor, or nobody follows it.
        assert!(!stale_mouse(None, Some(0)));
        assert!(!stale_mouse(Some(3), None));
        // It moved it a third time, and the sender has followed two.
        assert!(stale_mouse(Some(3), Some(2)));
        assert!(!stale_mouse(Some(3), Some(3)));
    }

    use crate::camera::{Drive, Pose};
    use serde_json::json;

    #[test]
    fn a_camera_event_carries_its_pose() {
        let d = Drive { pose: Pose { eye: [1.0, 2.0, 3.0], focus: [4.0, 5.0, 6.0] }, sample: 7 };
        let back: Option<Drive> = serde_json::from_value(json!({ "type": "camera", "drive": d })["drive"].clone()).ok();
        assert_eq!(back.map(|d| (d.pose, d.sample)), Some((d.pose, 7)));
        let none: Option<Drive> = serde_json::from_value(json!({ "type": "camera" })["drive"].clone()).ok();
        assert!(none.is_none());
    }
}
