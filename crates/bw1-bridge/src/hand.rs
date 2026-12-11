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
/// A global flag under which `CHand::Draw` draws no hand.
const NO_HAND: u32 = 0x00C4_CCEE;
/// `LH3DComplexObject` members: the `LH3DObject`'s flags and mesh, then its bones.
const OBJ_FLAGS2: usize = 0x08;
const OBJ_MESH: usize = 0x7C;
const COMPLEX_BONES: usize = 0x80;
const COMPLEX_SIZE: usize = 0x84;
/// More bones than any mesh of the game has.
const MAX_BONES: usize = 64;

/// The hand as the game draws it this frame.
#[derive(Clone, Debug, serde::Serialize)]
pub struct Hand {
    /// Index of its mesh (see [`crate::game::Entity::mesh`]), for its texture.
    pub mesh: i32,
    /// Guest address of the mesh: the triangles change only with it.
    pub mesh_ptr: u32,
    /// Each vertex in world space (game metres), and its normal.
    pub positions: Vec<[f32; 3]>,
    pub normals: Vec<[f32; 3]>,
    pub uvs: Vec<[f32; 2]>,
    /// Triangles as the game winds them (clockwise seen from the front).
    pub indices: Vec<u32>,
    /// The bones turn it inside out (a left hand drawn from the right): wound the
    /// other way round.
    pub mirrored: bool,
}

/// The hand's mesh, in its bones' spaces.
pub struct Skin {
    mesh_ptr: u32,
    bone_of: Vec<u16>,
    bones: usize,
    positions: Vec<[f32; 3]>,
    normals: Vec<[f32; 3]>,
    uvs: Vec<[f32; 2]>,
    indices: Vec<u32>,
}

impl Skin {
    /// The most detailed level of a boned mesh, every primitive in one list.
    pub fn new(mesh_ptr: u32, mesh: &l3d::Mesh) -> Option<Self> {
        let sub = mesh.submeshes.iter().find(|s| s.lod_mask() & 1 != 0).or(mesh.submeshes.first())?;
        if !sub.has_bones() || sub.bones.is_empty() {
            return None;
        }
        let mut skin = Skin { mesh_ptr, bone_of: Vec::new(), bones: sub.bones.len().min(MAX_BONES), positions: Vec::new(), normals: Vec::new(), uvs: Vec::new(), indices: Vec::new() };
        for prim in &sub.primitives {
            let first = skin.positions.len() as u32;
            let mut bone_of = Vec::with_capacity(prim.vertices.len());
            for &(count, bone) in &prim.groups {
                bone_of.extend(std::iter::repeat_n(bone, count as usize));
            }
            bone_of.resize(prim.vertices.len(), 0);
            if bone_of.iter().any(|&b| b as usize >= skin.bones) {
                return None;
            }
            skin.bone_of.extend(bone_of);
            skin.positions.extend(prim.vertices.iter().map(|v| v.position));
            skin.normals.extend(prim.vertices.iter().map(|v| v.normal));
            skin.uvs.extend(prim.vertices.iter().map(|v| v.uv));
            skin.indices.extend(prim.indices.iter().map(|&i| first + i as u32));
        }
        Some(skin)
    }

    /// Move every vertex with its bone. `bones` are 3×4 matrices as the game keeps
    /// them: `p' = m[0..3]*x + m[3..6]*y + m[6..9]*z + m[9..12]`.
    pub fn pose(&self, mesh: i32, bones: &[[f32; 12]]) -> Hand {
        let mut positions = Vec::with_capacity(self.positions.len());
        let mut normals = Vec::with_capacity(self.normals.len());
        for ((&p, &n), &b) in self.positions.iter().zip(&self.normals).zip(&self.bone_of) {
            let m = &bones[b as usize];
            positions.push(transform(m, p, 1.0));
            normals.push(normalize(transform(m, n, 0.0)));
        }
        Hand {
            mesh,
            mesh_ptr: self.mesh_ptr,
            positions,
            normals,
            uvs: self.uvs.clone(),
            indices: self.indices.clone(),
            mirrored: determinant(&bones[0]) < 0.0,
        }
    }
}

/// Where the local player's hand is drawn this frame, if it is.
///
/// `skin` keeps the hand's mesh between calls; `identify` names a mesh pointer's
/// index. The mesh is parsed from game memory again only when it changes.
pub fn read(dd: &mut Drydock, skin: &mut Option<Skin>, identify: impl FnOnce(&mut Drydock, u32) -> i32) -> Result<Option<Hand>> {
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
    let word = |at: usize| u32::from_le_bytes(h[at..at + 4].try_into().unwrap());
    if word(0) != HAND_VTABLE {
        return Ok(None);
    }
    // `CHand::Draw` leaves it out unless it is playing an animation of its own or is in
    // a state that shows it. It also asks the interface something we cannot, which so
    // far has never hidden it.
    let shown = word(HAND_OFF) != 1 && (word(HAND_PLAYING) != 0 || (word(HAND_STATE) != 0 && word(HAND_HIDDEN) == 0));
    if !shown || dd.read(NO_HAND, 1)?[0] != 0 {
        return Ok(None);
    }
    let complex = word(HAND_COMPLEX);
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

fn transform(m: &[f32; 12], p: [f32; 3], w: f32) -> [f32; 3] {
    [
        m[0] * p[0] + m[3] * p[1] + m[6] * p[2] + m[9] * w,
        m[1] * p[0] + m[4] * p[1] + m[7] * p[2] + m[10] * w,
        m[2] * p[0] + m[5] * p[1] + m[8] * p[2] + m[11] * w,
    ]
}

fn determinant(m: &[f32; 12]) -> f32 {
    m[0] * (m[4] * m[8] - m[7] * m[5]) - m[3] * (m[1] * m[8] - m[7] * m[2]) + m[6] * (m[1] * m[5] - m[4] * m[2])
}

fn normalize(a: [f32; 3]) -> [f32; 3] {
    let l = (a[0] * a[0] + a[1] * a[1] + a[2] * a[2]).sqrt().max(1e-12);
    [a[0] / l, a[1] / l, a[2] / l]
}

#[cfg(test)]
mod tests {
    use super::*;

    fn skin() -> Skin {
        // Two bones, a vertex on each, one triangle between them and the first again.
        Skin {
            mesh_ptr: 1,
            bone_of: vec![0, 1, 0],
            bones: 2,
            positions: vec![[1.0, 0.0, 0.0], [1.0, 0.0, 0.0], [0.0, 1.0, 0.0]],
            normals: vec![[0.0, 0.0, 1.0]; 3],
            uvs: vec![[0.0, 0.0]; 3],
            indices: vec![0, 1, 2],
        }
    }

    #[test]
    fn each_vertex_moves_with_its_own_bone() {
        let at = |x: f32, s: f32| [s, 0.0, 0.0, 0.0, s, 0.0, 0.0, 0.0, s, x, 0.0, 0.0];
        let hand = skin().pose(7, &[at(10.0, 2.0), at(20.0, 0.5)]);
        assert_eq!(hand.positions, vec![[12.0, 0.0, 0.0], [20.5, 0.0, 0.0], [10.0, 2.0, 0.0]]);
        // Normals keep their length whatever the bones' scale.
        assert_eq!(hand.normals[0], [0.0, 0.0, 1.0]);
        assert_eq!(hand.mesh, 7);
        assert!(!hand.mirrored);
    }

    #[test]
    fn a_mirroring_bone_says_so() {
        let mirror = [-1.0, 0.0, 0.0, 0.0, 1.0, 0.0, 0.0, 0.0, 1.0, 0.0, 0.0, 0.0];
        assert!(skin().pose(0, &[mirror, mirror]).mirrored);
    }
}
