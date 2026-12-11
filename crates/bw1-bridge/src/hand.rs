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

