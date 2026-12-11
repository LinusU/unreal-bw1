//! The player's hand: the game poses it bone by bone each frame, and we skin its mesh
//! with those bones.
//!
//! `GGame::MyInterface` gives the local player's `GInterface`, whose `CHand` is drawn
//! by `CHand::Draw` as an `LH3DComplexObject`: an object with a matrix per bone of
//! its mesh. The game fills those in world space, scale included, so a vertex goes
//! where its bone's matrix takes it from the bone's own space, which is how L3D keeps
//! the vertices of a boned mesh.

use crate::drydock::Drydock;
use anyhow::Result;
use crate::skin::{Posed, Skin};
use bw1_formats::l3d;

/// `GGame*`.
const GAME: u32 = 0x00D0_195C;
/// `GGame` members `GGame::MyInterface` reads: which player is ours, and which of its
/// interfaces.
const GAME_MY_PLAYER: u32 = 0x0020_5A59;
const GAME_MY_INTERFACE: u32 = 0x0020_5A5A;
/// `GGame`'s players: the first one's offset, and their size.
const GAME_PLAYERS: u32 = 0x18;
const PLAYER_SIZE: u32 = 0xA60;
/// `GPlayer`'s interfaces, as `GPlayer::GetRealInterface` reads them.
const PLAYER_INTERFACES: u32 = 0x14;
/// `GInterface`'s hand, as `GPlayer::GetRenderHand` reads it.
const INTERFACE_HAND: u32 = 0x3A0;
/// Vtable of `CHand`.
const HAND_VTABLE: u32 = 0x008C_BECC;
/// The `CHand` members `CHand::Draw` checks before it draws the hand, and the
/// complex object it draws.
const HAND_SIZE: usize = 0x49C4;
const HAND_COMPLEX: usize = 0x482C;
const HAND_PLAYING: usize = 0x47BC;
const HAND_HIDDEN: usize = 0x483C;
const HAND_STATE: usize = 0x4878;
const HAND_OFF: usize = 0x49A0;
/// The `Object` held in the hand.
const HAND_HELD: usize = 0x4904;
/// Where the hand is, how far that is from the view, and the mouse position it was
/// put there for (`ObtainRequiredHandPosition`, 0x5B5E70).
const HAND_AT: usize = 0x78;
const HAND_DISTANCE: usize = 0x4854;
const HAND_MOUSE: usize = 0x485C;
/// How far off the mouse's line of sight the hand may be and still be under the
/// mouse, in radians: a quarter of one of the game's pixels.
const UNDER_MOUSE: f32 = 0.0004;
/// A line of sight goes this much sideways at least, of its length, for it to be
/// told how far up from it a hand is that holds something.
const STEEPEST: f32 = 0.1;
/// A held thing is held up less than this (metres).
const HIGHEST: f32 = 30.0;
/// A global flag under which `CHand::Draw` draws no hand.
const NO_HAND: u32 = 0x00C4_CCEE;
/// `LH3DComplexObject` members: the `LH3DObject`'s flags and mesh, then its bones.
const OBJ_FLAGS2: usize = 0x08;
const OBJ_MESH: usize = 0x7C;
/// Where its matrix puts it.
const OBJ_MATRIX_ORIGIN: u32 = 0x38;
const COMPLEX_BONES: usize = 0x80;
const COMPLEX_SIZE: usize = 0x84;

/// The local player's `CHand` and its members, if there is one.
fn find(dd: &mut Drydock) -> Result<Option<Vec<u8>>> {
    let game = dd.read_u32(GAME)?;
    if game == 0 {
        return Ok(None);
    }
    let mine = dd.read(game + GAME_MY_PLAYER, 2)?;
    let player = game + GAME_PLAYERS + PLAYER_SIZE * mine[0] as u32;
    let which = mine[(GAME_MY_INTERFACE - GAME_MY_PLAYER) as usize] as u32;
    let interface = dd.read_u32(player + PLAYER_INTERFACES + 4 * which)?;
    if interface == 0 {
        return Ok(None);
    }
    let hand = dd.read_u32(interface + INTERFACE_HAND)?;
    if hand == 0 {
        return Ok(None);
    }
    let h = dd.read(hand, HAND_SIZE)?;
    Ok((u32::from_le_bytes(h[..4].try_into().unwrap()) == HAND_VTABLE).then_some(h))
}

/// Where the game put the hand, when it put it under the mouse.
#[derive(Clone, Copy, Debug, PartialEq, serde::Serialize)]
pub struct Place {
    /// Where the hand is (game space): `distance` from the camera along the mouse's
    /// line of sight, and from there `lift` straight up. A hand that holds
    /// something is held up so, by the same much however far away it is.
    pub at: [f32; 3],
    pub distance: f32,
    pub lift: f32,
    /// The mouse position it was put under, 0 to 1 across and down the screen.
    pub mouse: [f32; 2],
    /// Which of its states the hand is in (1 free, 2 holding the land, 4 holding
    /// an object, ...).
    pub state: u32,
    /// The `Object` drawn in it (see [`held`]), which goes where it goes.
    pub held: Option<u32>,
}

/// The direction the game looks in through a point of its screen: `x` and `y` in
/// pixels of a screen `width` by `height`.
pub fn sight(camera: &crate::game::Camera, x: f32, y: f32, (width, height): (u32, u32)) -> Option<[f32; 3]> {
    let unit = |v: [f32; 3]| {
        let n = v.iter().map(|c| c * c).sum::<f32>().sqrt();
        (n > 1e-6).then(|| v.map(|c| c / n))
    };
    let forward = unit(std::array::from_fn(|i| camera.focus[i] - camera.eye[i]))?;
    // The view is never rolled: its right is level.
    let right = unit([forward[2], 0.0, -forward[0]])?;
    let up = [
        forward[1] * right[2] - forward[2] * right[1],
        forward[2] * right[0] - forward[0] * right[2],
        forward[0] * right[1] - forward[1] * right[0],
    ];
    let half = (camera.fov * 0.5).tan();
    let (a, b) = ((2.0 * x / width as f32 - 1.0) * half, (1.0 - 2.0 * y / height as f32) * half * height as f32 / width as f32);
    unit(std::array::from_fn(|i| forward[i] + right[i] * a + up[i] * b))
}

/// How far along a line of sight (a unit vector) from the camera, and how far
/// straight up from there, the hand is that is at `to` from the camera: if it is
/// under the mouse that looks along the line, as a hand is that holds something
/// (`holding`) or that does not.
fn under(line: [f32; 3], to: [f32; 3], holding: bool) -> Option<(f32, f32)> {
    let distance = to.iter().map(|c| c * c).sum::<f32>().sqrt();
    if !(distance.is_finite() && distance > 0.5) {
        return None;
    }
    if !holding {
        // The sine of the angle between them.
        let off = [line[1] * to[2] - line[2] * to[1], line[2] * to[0] - line[0] * to[2], line[0] * to[1] - line[1] * to[0]];
        let sine = off.iter().map(|c| c * c).sum::<f32>().sqrt() / distance;
        let ahead: f32 = (0..3).map(|i| line[i] * to[i]).sum();
        return (sine < UNDER_MOUSE && ahead > 0.0).then_some((distance, 0.0));
    }
    // Over the line as the map shows the two, by no more than a held thing is held up.
    let level = line[0] * line[0] + line[2] * line[2];
    if level < STEEPEST * STEEPEST {
        return None;
    }
    let along = (to[0] * line[0] + to[2] * line[2]) / level;
    let aside = (to[0] - along * line[0]).hypot(to[2] - along * line[2]);
    let lift = to[1] - along * line[1];
    (aside < UNDER_MOUSE * distance && along > 0.0 && (-0.05..HIGHEST).contains(&lift)).then_some((along, lift))
}

/// Where the game put the hand this frame, if that is under the mouse as `camera`
/// (the frame's) sees it on a screen of `screen` pixels.
///
/// Every state that follows the mouse puts the hand on the mouse's line of sight
/// in the same frame, at a distance that it eases, and a hand that holds something
/// then straight up from there: so whoever draws the hand can put it under a newer
/// mouse position, or a newer camera, in the same way. A hand that is somewhere
/// for another reason (an animation, a script) is not there, and is to be drawn
/// where it is.
pub fn place(dd: &mut Drydock, camera: &crate::game::Camera, screen: (u32, u32)) -> Result<Option<Place>> {
    let Some(h) = find(dd)? else { return Ok(None) };
    let float = |at: usize| f32::from_le_bytes(h[at..at + 4].try_into().unwrap());
    let int = |at: usize| i32::from_le_bytes(h[at..at + 4].try_into().unwrap());
    let at: [f32; 3] = std::array::from_fn(|i| float(HAND_AT + 4 * i));
    let to: [f32; 3] = std::array::from_fn(|i| at[i] - camera.eye[i]);
    let Some(line) = sight(camera, int(HAND_MOUSE) as f32, int(HAND_MOUSE + 4) as f32, screen) else { return Ok(None) };
    let state = int(HAND_STATE) as u32;
    let holding = (3..=8).contains(&state);
    let Some((distance, lift)) = under(line, to, holding) else { return Ok(None) };
    // The distance the hand goes by is the one from the camera to where it is.
    let from = to.iter().map(|c| c * c).sum::<f32>().sqrt();
    if (float(HAND_DISTANCE) - from).abs() >= 0.01 * from + 0.05 {
        return Ok(None);
    }
    let held = Some(int(HAND_HELD) as u32).filter(|&o| o != 0 && holding);
    let mouse = [int(HAND_MOUSE) as f32 / screen.0 as f32, int(HAND_MOUSE + 4) as f32 / screen.1 as f32];
    Ok(Some(Place { at, distance, lift, mouse, state, held }))
}

/// The `Object` the local player's hand holds and the game draws in it, if any.
///
/// `CHand::DrawTheHeldObject` draws it in the hand states 3 to 8 (holding, picking
/// up several, tugging) through `Object::DrawOutOfMap`, which puts its 3D object
/// where it is held. It is not on the map, so not in the draw list.
pub fn held(dd: &mut Drydock) -> Result<Option<u32>> {
    let Some(h) = find(dd)? else { return Ok(None) };
    let word = |at: usize| u32::from_le_bytes(h[at..at + 4].try_into().unwrap());
    if !(3..=8).contains(&word(HAND_STATE)) || dd.read(NO_HAND, 1)?[0] != 0 {
        return Ok(None);
    }
    Ok(Some(word(HAND_HELD)).filter(|&o| o != 0))
}

/// Where the hand is, in game space: the prompts by the hand are put there.
pub fn position(dd: &mut Drydock) -> Result<Option<[f32; 3]>> {
    let Some(h) = find(dd)? else { return Ok(None) };
    let complex = u32::from_le_bytes(h[HAND_COMPLEX..HAND_COMPLEX + 4].try_into().unwrap());
    if complex == 0 {
        return Ok(None);
    }
    let b = dd.read(complex + OBJ_MATRIX_ORIGIN, 12)?;
    let p: [f32; 3] = std::array::from_fn(|i| f32::from_le_bytes(b[i * 4..i * 4 + 4].try_into().unwrap()));
    Ok(p.iter().all(|v| v.is_finite()).then_some(p))
}

/// Where the local player's hand is drawn this frame, if it is.
///
/// `skin` keeps the hand's mesh between calls; `identify` names a mesh pointer's
/// index. The mesh is parsed from game memory again only when it changes.
pub fn read(dd: &mut Drydock, skin: &mut Option<Skin>, identify: impl FnOnce(&mut Drydock, u32) -> i32) -> Result<Option<Posed>> {
    let Some(h) = find(dd)? else { return Ok(None) };
    let word = |at: usize| u32::from_le_bytes(h[at..at + 4].try_into().unwrap());
    // `CHand::Draw` leaves it out unless it is playing an animation of its own or is in
    // a state that shows it. It also asks the interface something we cannot, which so
    // far has never hidden it.
    let shown = word(HAND_OFF) != 1 && (word(HAND_PLAYING) != 0 || (word(HAND_STATE) != 0 && word(HAND_HIDDEN) == 0));
    if !shown || dd.read(NO_HAND, 1)?[0] != 0 {
        return Ok(None);
    }
    pose_complex(dd, word(HAND_COMPLEX), skin, identify)
}

/// A skinned `LH3DComplexObject` (the hand, the advisors) as it is drawn now: its
/// bones are already in world space. `skin` is kept for the next frame.
pub fn pose_complex(
    dd: &mut Drydock,
    complex: u32,
    skin: &mut Option<Skin>,
    identify: impl FnOnce(&mut Drydock, u32) -> i32,
) -> Result<Option<Posed>> {
    if complex == 0 {
        return Ok(None);
    }
    let c = dd.read(complex, COMPLEX_SIZE)?;
    let cword = |at: usize| u32::from_le_bytes(c[at..at + 4].try_into().unwrap());
    if (cword(OBJ_FLAGS2) >> 4) & 1 != 0 {
        return Ok(None); // DontDraw
    }
    let (mesh_ptr, bones_ptr) = (cword(OBJ_MESH), cword(COMPLEX_BONES));
    if mesh_ptr == 0 || bones_ptr == 0 {
        return Ok(None);
    }
    if skin.as_ref().is_none_or(|s| s.mesh_ptr != mesh_ptr) {
        *skin = None;
        for len in [64 << 10, 256 << 10, 1 << 20] {
            let Ok(data) = dd.read(mesh_ptr, len) else { continue };
            if let Ok(mesh) = l3d::Mesh::parse_at(&data, mesh_ptr) {
                *skin = Skin::new(mesh_ptr, &mesh);
                break;
            }
        }
    }
    let Some(s) = skin.as_ref() else { return Ok(None) };
    let raw = dd.read(bones_ptr, s.bones * 48)?;
    let bones: Vec<[f32; 12]> =
        raw.chunks_exact(48).map(|b| std::array::from_fn(|k| f32::from_le_bytes(b[k * 4..k * 4 + 4].try_into().unwrap()))).collect();
    if bones.iter().flatten().any(|v| !v.is_finite()) {
        return Ok(None);
    }
    let mesh = identify(dd, mesh_ptr);
    Ok(Some(s.pose(mesh, &bones)))
}


#[cfg(test)]
mod tests {
    use super::*;
    use crate::game::Camera;

    #[test]
    fn a_free_hand_is_under_the_mouse_only_on_its_line_of_sight() {
        let line = [0.6, -0.8, 0.0];
        assert_eq!(under(line, [6.0, -8.0, 0.0], false), Some((10.0, 0.0)));
        // Half a metre up from it, ten metres away.
        assert_eq!(under(line, [6.0, -7.5, 0.0], false), None);
        assert_eq!(under(line, [-6.0, 8.0, 0.0], false), None);
    }

    #[test]
    fn a_hand_that_holds_something_is_straight_up_from_the_line_of_sight() {
        let line = [0.6, -0.8, 0.0];
        let (along, lift) = under(line, [6.0, -5.5, 0.0], true).unwrap();
        assert!((along - 10.0).abs() < 1e-4 && (lift - 2.5).abs() < 1e-4);
        // Not to the side of it, nor under it.
        assert_eq!(under(line, [6.0, -5.5, 0.1], true), None);
        assert_eq!(under(line, [6.0, -9.0, 0.0], true), None);
        // Looking straight down, up from the line is along it.
        assert_eq!(under([0.0, -1.0, 0.0], [0.0, -8.0, 0.0], true), None);
    }

    #[test]
    fn the_middle_of_the_screen_is_straight_ahead() {
        let camera = Camera { eye: [0.0, 10.0, 0.0], focus: [0.0, 0.0, 10.0], fov: 1.2, near: 1.0 };
        let s = sight(&camera, 400.0, 300.0, (800, 600)).unwrap();
        let d = std::f32::consts::FRAC_1_SQRT_2;
        assert!((s[0]).abs() < 1e-6 && (s[1] + d).abs() < 1e-6 && (s[2] - d).abs() < 1e-6, "{s:?}");
    }

    #[test]
    fn the_right_of_the_screen_is_to_the_right() {
        // Looking along +z in a left-handed space, +x is to the right.
        let camera = Camera { eye: [0.0, 0.0, 0.0], focus: [0.0, 0.0, 1.0], fov: std::f32::consts::FRAC_PI_2, near: 1.0 };
        let s = sight(&camera, 800.0, 300.0, (800, 600)).unwrap();
        assert!((s[0] - s[2]).abs() < 1e-6 && s[0] > 0.0 && s[1].abs() < 1e-6, "{s:?}");
        let up = sight(&camera, 400.0, 0.0, (800, 600)).unwrap();
        assert!(up[1] > 0.0 && (up[1] / up[2] - 0.75).abs() < 1e-6, "{up:?}");
    }
}
