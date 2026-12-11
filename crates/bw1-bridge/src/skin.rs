//! Skinning: a boned mesh's vertices are kept in their bones' spaces, and go where
//! their bone's world matrix takes them. The hand and animated villagers both use it.

use bw1_formats::l3d;

/// More bones than any mesh of the game has.
const MAX_BONES: usize = 256;

/// A boned mesh as the game poses it this frame, in world space.
#[derive(Clone, Debug, serde::Serialize)]
pub struct Posed {
    /// The game object it belongs to (0 for the hand).
    pub id: u32,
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
    /// Its triangles, posed, turn their backs to where its normals point: wound the
    /// other way round. Bones that mirror a mesh do so (a left hand drawn from the
    /// right), unless the mesh is stored mirrored, as the advisors and the intro's
    /// family are, and they only put it right.
    pub mirrored: bool,
}

/// A boned mesh, in its bones' spaces.
pub struct Skin {
    pub mesh_ptr: u32,
    bone_of: Vec<u16>,
    pub bones: usize,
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
    pub fn pose(&self, mesh: i32, bones: &[[f32; 12]]) -> Posed {
        let mut positions = Vec::with_capacity(self.positions.len());
        let mut normals = Vec::with_capacity(self.normals.len());
        for ((&p, &n), &b) in self.positions.iter().zip(&self.normals).zip(&self.bone_of) {
            let m = &bones[b as usize];
            positions.push(transform(m, p, 1.0));
            normals.push(normalize(transform(m, n, 0.0)));
        }
        let mirrored = turned_away(&positions, &normals, &self.indices);
        Posed { id: 0, mesh, mesh_ptr: self.mesh_ptr, positions, normals, uvs: self.uvs.clone(), indices: self.indices.clone(), mirrored }
    }
}

pub fn transform(m: &[f32; 12], p: [f32; 3], w: f32) -> [f32; 3] {
    [
        m[0] * p[0] + m[3] * p[1] + m[6] * p[2] + m[9] * w,
        m[1] * p[0] + m[4] * p[1] + m[7] * p[2] + m[10] * w,
        m[2] * p[0] + m[5] * p[1] + m[8] * p[2] + m[11] * w,
    ]
}

/// Whether most triangles, as wound, face away from their corners' normals.
fn turned_away(positions: &[[f32; 3]], normals: &[[f32; 3]], indices: &[u32]) -> bool {
    let mut away = 0i64;
    for t in indices.chunks_exact(3) {
        let [a, b, c] = [t[0], t[1], t[2]].map(|i| i as usize);
        let (Some(&pa), Some(&pb), Some(&pc)) = (positions.get(a), positions.get(b), positions.get(c)) else { continue };
        let (u, v) = ([pb[0] - pa[0], pb[1] - pa[1], pb[2] - pa[2]], [pc[0] - pa[0], pc[1] - pa[1], pc[2] - pa[2]]);
        let face = [u[1] * v[2] - u[2] * v[1], u[2] * v[0] - u[0] * v[2], u[0] * v[1] - u[1] * v[0]];
        let n = [a, b, c].iter().filter_map(|&i| normals.get(i)).fold([0.0; 3], |s, n| [s[0] + n[0], s[1] + n[1], s[2] + n[2]]);
        let dot = face[0] * n[0] + face[1] * n[1] + face[2] * n[2];
        away += if dot < 0.0 { 1 } else if dot > 0.0 { -1 } else { 0 };
    }
    away > 0
}

pub fn determinant(m: &[f32; 12]) -> f32 {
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

    /// One triangle on one bone, facing +z.
    fn triangle(normal: f32) -> Skin {
        Skin {
            mesh_ptr: 1,
            bone_of: vec![0; 3],
            bones: 1,
            positions: vec![[0.0, 0.0, 0.0], [1.0, 0.0, 0.0], [0.0, 1.0, 0.0]],
            normals: vec![[0.0, 0.0, normal]; 3],
            uvs: vec![[0.0, 0.0]; 3],
            indices: vec![0, 1, 2],
        }
    }

    const MIRROR: [f32; 12] = [-1.0, 0.0, 0.0, 0.0, 1.0, 0.0, 0.0, 0.0, 1.0, 0.0, 0.0, 0.0];

    #[test]
    fn a_mirroring_bone_says_so() {
        assert!(!triangle(1.0).pose(0, &[[1.0, 0.0, 0.0, 0.0, 1.0, 0.0, 0.0, 0.0, 1.0, 0.0, 0.0, 0.0]]).mirrored);
        assert!(triangle(1.0).pose(0, &[MIRROR]).mirrored);
    }

    #[test]
    fn a_mesh_stored_mirrored_is_put_right_by_mirroring_bones() {
        // Its winding and its normals disagree until the bone mirrors it.
        let mut stored = triangle(1.0);
        stored.indices = vec![0, 2, 1];
        stored.normals = vec![[0.0, 0.0, 1.0]; 3];
        assert!(stored.pose(0, &[[1.0, 0.0, 0.0, 0.0, 1.0, 0.0, 0.0, 0.0, 1.0, 0.0, 0.0, 0.0]]).mirrored);
        assert!(!stored.pose(0, &[MIRROR]).mirrored);
    }
}
