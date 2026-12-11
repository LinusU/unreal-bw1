//! Driving the game's camera from outside it.
//!
//! `GCamera::Update` runs once a frame: the current camera mode moves the camera's
//! two zoomers (where it is and what it looks at), the land and the world's edge
//! push the result about, and `LH3DTech::UpdateCamera` then makes it the camera the
//! frame is drawn, picked and culled with. We stop the guest at that last call and
//! put our own pose in its arguments and in the zoomers. The game builds every
//! matrix from it itself, and its camera mode starts the next frame from it, so
//! nothing in the game holds a second opinion of where the camera is.
//!
//! Each stop also reports where the game's own camera wanted to go this frame. Its
//! mode still sees all the input, so whoever drives can tell when the game has a
//! camera move of its own to make and let it.

use crate::drydock::Drydock;
use anyhow::{Context, Result};
use serde_json::json;

/// `call LH3DTech::UpdateCamera` in `GCamera::Update` (0x441F80): `ecx` and `edx`
/// point at the position and focus it is about to set, `esi` is the `GCamera`.
pub const HOOK: u32 = 0x0044_2622;
/// The camera the game draws with: position, then focus (`LH3DCamera`).
const DRAWN: u32 = 0x00EA_1DB8;
/// `GCamera`: its camera modes, which of them is current, and the zoomers of what
/// it looks at (`CameraHeadingZoomer`) and where it is (`CameraOriginZoomer`), each
/// three [`ZOOMER`]s, one after the other.
const CAMERA_MODES: u32 = 0x28;
const CAMERA_MODE_COUNT: usize = 12;
const CAMERA_ZOOMERS: u32 = 0x88;
/// A `Zoomer`: value, destination, three floats of motion, time, duration, start
/// value, and 16 bytes more of motion.
const ZOOMER: usize = 0x30;
/// Vtable of `CameraModeNew3`, the camera the player moves.
const PLAYER_MODE: u32 = 0x008C_7BFC;
/// `CameraModeNew3`: whether it follows a fight, which buttons it sees held (1 the
/// left, 2 the middle), whether it flies somewhere by way of a point, what the hand
/// does to it (`HandStatus`), and a count that keeps it from taking input.
const MODE_FIGHT: usize = 0x44;
const MODE_BUTTONS: usize = 0x8C;
const MODE_VIA: usize = 0x100;
const MODE_HAND: usize = 0x1AC;
const MODE_LOCKED: usize = 0x2EC;
const MODE_SIZE: usize = 0x2F0;
/// `CameraHelp::EnabledFeatures`: which camera moves the player is allowed.
const FEATURES: u32 = 0x009C_DD6C;

/// Where a camera is and what it looks at, in the game's metres.
#[derive(Clone, Copy, Default, Debug, PartialEq, serde::Serialize, serde::Deserialize)]
pub struct Pose {
    pub eye: [f32; 3],
    pub focus: [f32; 3],
}

/// A pose to give the game, and the number its sender knows it by.
#[derive(Clone, Copy, Debug, serde::Serialize, serde::Deserialize)]
pub struct Drive {
    pub pose: Pose,
    pub sample: u32,
}

/// What the last stop at [`HOOK`] found and did.
#[derive(Clone, Copy, Default, Debug, serde::Serialize)]
pub struct Link {
    /// How many stops there have been.
    pub serial: u64,
    /// The guest frame it was in: the one presented next.
    pub frame: u64,
    /// The camera that frame started from.
    pub from: Pose,
    /// Where the game's own camera would have been this frame.
    pub wanted: Pose,
    /// The player's camera mode is current and nothing else is moving it (no
    /// flight, no fight, no script holding it).
    pub drivable: bool,
    /// The sample whose pose the frame got instead, if it got one.
    pub applied: Option<u32>,
    /// `CameraHelp::EnabledFeatures`.
    pub features: u32,
    /// The player's camera mode's `HandStatus` and held buttons.
    pub hand: u32,
    pub buttons: u32,
}

fn floats<const N: usize>(b: &[u8]) -> [f32; N] {
    std::array::from_fn(|i| f32::from_le_bytes(b[i * 4..i * 4 + 4].try_into().unwrap()))
}

fn pose(b: &[u8]) -> Pose {
    let v: [f32; 6] = floats(b);
    Pose { eye: [v[0], v[1], v[2]], focus: [v[3], v[4], v[5]] }
}

fn hex(bytes: &[u8]) -> String {
    use std::fmt::Write;
    bytes.iter().fold(String::with_capacity(bytes.len() * 2), |mut s, b| {
        let _ = write!(s, "{b:02x}");
        s
    })
}

fn write(dd: &mut Drydock, addr: u32, bytes: &[u8]) -> Result<()> {
    dd.call("memory.write", json!({ "addr": addr, "hex": hex(bytes) }))?;
    Ok(())
}

/// Three zoomers at rest at `v`, as `GCamera::SetPositionAndFocus` leaves them.
fn zoomers(v: [f32; 3], out: &mut Vec<u8>) {
    for x in v {
        let mut z = [0u8; ZOOMER];
        for at in [0x00, 0x04, 0x1C] {
            z[at..at + 4].copy_from_slice(&x.to_le_bytes());
        }
        out.extend_from_slice(&z);
    }
}

/// Start stopping the guest at [`HOOK`].
pub fn install(dd: &mut Drydock) -> Result<()> {
    dd.call("breakpoint.add", json!({ "addr": HOOK }))?;
    Ok(())
}

/// The guest is stopped at [`HOOK`]: read what the game wants, and give it
/// `drive`'s pose instead if the camera is the player's to move.
pub fn stopped(dd: &mut Drydock, drive: Option<Drive>, previous: &Link, frame: u64) -> Result<Link> {
    let regs = dd.call("regs.get", json!({}))?;
    let reg = |name: &str| regs["regs"][name].as_u64().map(|v| v as u32).with_context(|| format!("regs.get: no {name}"));
    let (eye_at, focus_at, camera) = (reg("ecx")?, reg("edx")?, reg("esi")?);
    let wanted = Pose { eye: floats(&dd.read(eye_at, 12)?), focus: floats(&dd.read(focus_at, 12)?) };
    let from = pose(&dd.read(DRAWN, 24)?);
    let modes = dd.read(camera + CAMERA_MODES, CAMERA_MODE_COUNT * 4 + 4)?;
    let word = |b: &[u8], at: usize| u32::from_le_bytes(b[at..at + 4].try_into().unwrap());
    let current = word(&modes, CAMERA_MODE_COUNT * 4) as usize;
    let mode = if current < CAMERA_MODE_COUNT { word(&modes, current * 4) } else { 0 };
    let mut link = Link { serial: previous.serial + 1, frame, from, wanted, features: dd.read_u32(FEATURES)?, ..Default::default() };
    if mode != 0 && dd.read_u32(mode)? == PLAYER_MODE {
        let m = dd.read(mode, MODE_SIZE)?;
        link.hand = word(&m, MODE_HAND);
        link.buttons = word(&m, MODE_BUTTONS);
        link.drivable = word(&m, MODE_FIGHT) == 0 && m[MODE_VIA] == 0 && m[MODE_VIA + 1] == 0 && word(&m, MODE_LOCKED) == 0;
    }
    if let (true, Some(d)) = (link.drivable, drive) {
        let p = d.pose;
        if p.eye.iter().chain(&p.focus).all(|v| v.is_finite()) && p.eye != p.focus {
            write(dd, eye_at, &p.eye.map(f32::to_le_bytes).concat())?;
            write(dd, focus_at, &p.focus.map(f32::to_le_bytes).concat())?;
            let mut z = Vec::with_capacity(6 * ZOOMER);
            zoomers(p.focus, &mut z);
            zoomers(p.eye, &mut z);
            write(dd, camera + CAMERA_ZOOMERS, &z)?;
            link.applied = Some(d.sample);
        }
    }
    Ok(link)
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn a_zoomer_at_rest_has_its_value_as_destination_and_start() {
        let mut z = Vec::new();
        zoomers([1.0, 2.0, 3.0], &mut z);
        assert_eq!(z.len(), 3 * ZOOMER);
        let f = |at: usize| f32::from_le_bytes(z[at..at + 4].try_into().unwrap());
        assert_eq!((f(ZOOMER), f(ZOOMER + 4), f(ZOOMER + 0x1C)), (2.0, 2.0, 2.0));
        assert_eq!(f(ZOOMER + 8), 0.0);
    }

    #[test]
    fn hex_is_two_lowercase_digits_a_byte() {
        assert_eq!(hex(&[0, 0xab, 0x10]), "00ab10");
    }
}
