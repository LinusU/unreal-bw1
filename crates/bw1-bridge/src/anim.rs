//! Animated objects: villagers, seagulls, the gate. The game keeps no pose for them:
//! their 3D object (an `LH3DAnimatedObject`, vtable [`ANIMATED_VTABLE`]) has an
//! animation and a time in it, and its draw function poses the mesh's bones from
//! those every frame (`fn_00839980`). We do the same.
//!
//! An `LH3DAnim` is shared by everything playing it. Its frames hold each bone's
//! matrix relative to its parent bone; the pose of a bone is its matrix in the
//! frame (between two frames, a mix of both) followed by its parent's pose, and the
//! root's parent is the object's own matrix. That puts the bones in world space,
//! which is how [`Skin`] wants them.

use crate::drydock::Drydock;
use crate::skin::{Posed, Skin};
use anyhow::Result;
use bw1_formats::l3d;
use std::collections::HashMap;

/// Vtable of the 3D objects that play an animation.
pub const ANIMATED_VTABLE: u32 = 0x009A_32A0;
/// `LH3DAnimatedObject` members: its current animation and the time into it (ms).
pub const G3D_ANIM: u32 = 0x80;
pub const G3D_ANIM_TIME: u32 = 0x84;
/// `LH3DAnim` members: how long it lasts (ms), how many frames, the frame list
/// (loaded on first use and dropped when unused for a while), and its flags.
const ANIM_DURATION: usize = 0x20;
const ANIM_FRAMES: usize = 0x38;
const ANIM_LIST: usize = 0x4C;
const ANIM_FLAGS: usize = 0x50;
const ANIM_SIZE: usize = 0x54;
const ANIM_LOOPS: u32 = 0x100;
/// More frames than any animation of the game has.
const MAX_FRAMES: usize = 4096;

/// An animation's frames: per frame, a matrix per bone relative to its parent.
struct Anim {
    list: u32,
    duration: i32,
    looping: bool,
    frames: Vec<Vec<[f32; 12]>>,
}

/// A boned mesh: its skin and each bone's parent.
struct Rig {
    skin: Skin,
    parents: Vec<i32>,
}

#[derive(Default)]
pub struct Animator {
    /// By `LH3DAnim` address; `None` for ones that could not be read.
    anims: HashMap<u32, Option<Anim>>,
    /// By mesh address.
    rigs: HashMap<u32, Option<Rig>>,
}

impl Animator {
    pub fn reset(&mut self) {
        self.anims.clear();
        self.rigs.clear();
    }

    /// The mesh posed as the game draws it, or `None` if the animation's frames are
    /// not loaded (the game has not drawn it lately) or anything is out of place.
    /// `matrix` is the object's own matrix (game space, scale included).
    pub fn pose(&mut self, dd: &mut Drydock, mesh_ptr: u32, mesh: i32, anim_ptr: u32, time: i32, matrix: &[f32; 12]) -> Result<Option<Posed>> {
        if anim_ptr == 0 || mesh_ptr == 0 {
            return Ok(None);
        }
        if !self.rigs.contains_key(&mesh_ptr) {
            let rig = read_rig(dd, mesh_ptr);
            self.rigs.insert(mesh_ptr, rig);
        }
        let Some(Some(rig)) = self.rigs.get(&mesh_ptr) else { return Ok(None) };
        // The frame list moves when the game drops and reloads it.
        let header = dd.read(anim_ptr, ANIM_SIZE)?;
        let word = |at: usize| u32::from_le_bytes(header[at..at + 4].try_into().unwrap());
        let list = word(ANIM_LIST);
        if list == 0 {
            return Ok(None);
        }
        if self.anims.get(&anim_ptr).is_none_or(|a| a.as_ref().is_none_or(|a| a.list != list)) {
            let anim = read_anim(dd, &header, rig.parents.len());
            self.anims.insert(anim_ptr, anim);
        }
        let Some(Some(anim)) = self.anims.get(&anim_ptr) else { return Ok(None) };
        let Some(bones) = pose_bones(anim, &rig.parents, time, matrix) else { return Ok(None) };
        if bones.iter().flatten().any(|v| !v.is_finite()) {
            return Ok(None);
        }
        Ok(Some(rig.skin.pose(mesh, &bones)))
    }
}

fn read_rig(dd: &mut Drydock, mesh_ptr: u32) -> Option<Rig> {
    for len in [64 << 10, 256 << 10, 1 << 20] {
        let Ok(data) = dd.read(mesh_ptr, len) else { continue };
        let Ok(mesh) = l3d::Mesh::parse_at(&data, mesh_ptr) else { continue };
        let skin = Skin::new(mesh_ptr, &mesh)?;
        // The game poses with the first submesh's bones.
        let parents: Vec<i32> = mesh.submeshes.first()?.bones.iter().map(|b| b.parent as i32).collect();
        if parents.len() < skin.bones || parents.iter().enumerate().any(|(i, &p)| p >= i as i32) {
            return None;
        }
        return Some(Rig { skin, parents });
    }
    None
}

/// Every frame of an animation: list → frame → its per-submesh data → the first
/// submesh's `{ count, matrices }`.
fn read_anim(dd: &mut Drydock, header: &[u8], bones: usize) -> Option<Anim> {
    let word = |at: usize| u32::from_le_bytes(header[at..at + 4].try_into().unwrap());
    let (list, count) = (word(ANIM_LIST), word(ANIM_FRAMES) as usize);
    let duration = word(ANIM_DURATION) as i32;
    if count == 0 || count > MAX_FRAMES || duration <= 0 {
        return None;
    }
    let frame_ptrs = words(&dd.read(list, count * 4).ok()?);
    let mut frames = Vec::with_capacity(count);
    for f in frame_ptrs {
        let per_submesh = dd.read_u32(f).ok()?;
        let data = dd.read_u32(per_submesh).ok()?;
        let head = words(&dd.read(data, 8).ok()?);
        if (head[0] as usize) < bones {
            return None;
        }
        let raw = dd.read(head[1], bones * 48).ok()?;
        frames.push(raw.chunks_exact(48).map(|b| std::array::from_fn(|k| f32::from_le_bytes(b[k * 4..k * 4 + 4].try_into().unwrap()))).collect());
    }
    Some(Anim { list, duration, looping: word(ANIM_FLAGS) & ANIM_LOOPS != 0, frames })
}

/// `fn_00839980`: the frame the time falls in and the next, mixed, each bone then
/// put after its parent.
fn pose_bones(anim: &Anim, parents: &[i32], time: i32, root: &[f32; 12]) -> Option<Vec<[f32; 12]>> {
    let n = anim.frames.len() as i64;
    let (d, mut t) = (anim.duration as i64, time as i64);
    let mut i = n * t / d;
    if i >= n || i < 0 {
        i = 0;
        t = 0;
    }
    let f = (n * t) as f32 / d as f32 - i as f32;
    let next = if i + 1 == n { if anim.looping { 0 } else { n - 1 } } else { i + 1 };
    let (a, b) = (&anim.frames[i as usize], &anim.frames[next as usize]);
    let mut out: Vec<[f32; 12]> = Vec::with_capacity(parents.len());
    for (bone, &parent) in parents.iter().enumerate() {
        let local: [f32; 12] = std::array::from_fn(|k| a.get(bone).map_or(0.0, |m| m[k]) + (b.get(bone).map_or(0.0, |m| m[k]) - a.get(bone).map_or(0.0, |m| m[k])) * f);
        let parent = if parent < 0 { root } else { out.get(parent as usize)? };
        out.push(then(&local, parent));
    }
    Some(out)
}

/// `c` followed by `p`, both 3×4 as the game keeps them (rows, translation last).
fn then(c: &[f32; 12], p: &[f32; 12]) -> [f32; 12] {
    let mut r = [0f32; 12];
    for i in 0..3 {
        for j in 0..3 {
            r[i * 3 + j] = (0..3).map(|k| c[i * 3 + k] * p[k * 3 + j]).sum();
        }
    }
    for j in 0..3 {
        r[9 + j] = (0..3).map(|k| c[9 + k] * p[k * 3 + j]).sum::<f32>() + p[9 + j];
    }
    r
}

fn words(b: &[u8]) -> Vec<u32> {
    b.chunks_exact(4).map(|c| u32::from_le_bytes(c.try_into().unwrap())).collect()
}

#[cfg(test)]
mod tests {
    use super::*;

    const ID: [f32; 12] = [1.0, 0.0, 0.0, 0.0, 1.0, 0.0, 0.0, 0.0, 1.0, 0.0, 0.0, 0.0];

    fn at(x: f32) -> [f32; 12] {
        let mut m = ID;
        m[9] = x;
        m
    }

    #[test]
    fn bones_follow_their_parents_and_frames_mix() {
        // Two bones, the second a child of the first; two frames, 1000 ms.
        let anim = Anim { list: 1, duration: 1000, looping: true, frames: vec![vec![at(1.0), at(10.0)], vec![at(3.0), at(10.0)]] };
        let bones = pose_bones(&anim, &[-1, 0], 250, &at(100.0)).unwrap();
        // Halfway into the first frame's span: 1 → 3 is 2.
        assert_eq!(bones[0][9], 102.0);
        assert_eq!(bones[1][9], 112.0);
    }

    #[test]
    fn the_last_frame_runs_into_the_first_when_it_loops() {
        let anim = Anim { list: 1, duration: 1000, looping: true, frames: vec![vec![at(0.0)], vec![at(4.0)]] };
        assert_eq!(pose_bones(&anim, &[-1], 750, &ID).unwrap()[0][9], 2.0);
        let once = Anim { looping: false, ..anim };
        assert_eq!(pose_bones(&once, &[-1], 750, &ID).unwrap()[0][9], 4.0);
    }

    #[test]
    fn then_applies_the_child_first() {
        // A quarter turn about y after a move along x moves along -z.
        let turn = [0.0, 0.0, -1.0, 0.0, 1.0, 0.0, 1.0, 0.0, 0.0, 0.0, 0.0, 0.0];
        let r = then(&at(2.0), &turn);
        assert_eq!(&r[9..], &[0.0, 0.0, -2.0]);
    }
}
