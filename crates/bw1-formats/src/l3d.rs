//! L3D meshes (entries of the `MESHES` block of `AllMeshes.g3d`, or loose `.l3d`).

use crate::Rgba8Image;
use crate::reader::Reader;
use anyhow::{Context, Result, ensure};

const NONE: u32 = u32::MAX;

#[derive(Clone, Copy, Debug)]
pub struct Vertex {
    pub position: [f32; 3],
    pub uv: [f32; 2],
    pub normal: [f32; 3],
}

#[derive(Clone, Copy, Debug)]
pub struct Material {
    /// openblack `L3DMaterial::Type`: 0 smooth, 2 textured, 3/5/8 alpha, 9 chroma, …
    pub kind: u32,
    pub alpha_cutout_threshold: u8,
    pub cull_mode: u8,
    /// Texture id: one of the mesh's own skins, else a texture of the pack.
    pub skin_id: u32,
    /// BGRA colour for untextured materials.
    pub color: [u8; 4],
}

impl Material {
    /// Material types that draw with alpha (blended or chroma-keyed).
    pub fn is_translucent(&self) -> bool {
        matches!(self.kind, 1 | 3 | 4 | 5 | 6 | 7 | 8 | 0xa..=0x10 | 0x12)
    }
    pub fn is_textured(&self) -> bool {
        self.kind != 0 && self.kind != 1 && self.kind != 7 && self.skin_id != NONE
    }
}

#[derive(Clone, Debug)]
pub struct Primitive {
    pub material: Material,
    pub vertices: Vec<Vertex>,
    /// Triangle list, indices into `vertices`.
    pub indices: Vec<u16>,
    /// Runs of consecutive vertices bound to one bone: (vertex count, bone index).
    pub groups: Vec<(u16, u16)>,
}

#[derive(Clone, Copy, Debug)]
pub struct Bone {
    pub parent: u32,
    pub first_child: u32,
    pub right_sibling: u32,
    /// Row-major 3×3 rotation.
    pub orientation: [f32; 9],
    pub position: [f32; 3],
}

#[derive(Clone, Debug)]
pub struct Submesh {
    pub flags: u32,
    pub primitives: Vec<Primitive>,
    pub bones: Vec<Bone>,
}

impl Submesh {
    pub fn has_bones(&self) -> bool {
        self.flags & 1 != 0
    }
    pub fn lod_mask(&self) -> u32 {
        self.flags >> 29
    }
    /// Scaffolding / build state used by buildings under construction.
    pub fn status(&self) -> u32 {
        (self.flags >> 4) & 0x3f
    }
}

pub struct Skin {
    pub id: u32,
    pub image: Rgba8Image,
}

pub struct Mesh {
    pub flags: u32,
    pub submeshes: Vec<Submesh>,
    pub skins: Vec<Skin>,
    pub extra_points: Vec<[f32; 3]>,
}

impl Mesh {
    pub fn parse(data: &[u8]) -> Result<Self> {
        Self::parse_at(data, 0)
    }

    /// Identifies a mesh by its shape, so a mesh read from game memory can be matched
    /// to the file it was loaded from: per submesh its LOD mask and each primitive's
    /// vertex and index counts, then the first and last vertex positions (to tell
    /// apart variants with the same structure). The game fills in the header's
    /// bounding box on load, so the header bytes themselves do not match.
    pub fn signature(&self) -> String {
        let mut s = String::new();
        let mut verts = self.submeshes.iter().flat_map(|sm| sm.primitives.iter().flat_map(|p| p.vertices.iter()));
        for sm in &self.submeshes {
            s.push_str(&format!("{}:", sm.lod_mask()));
            for p in &sm.primitives {
                s.push_str(&format!("{}/{},", p.vertices.len(), p.indices.len()));
            }
            s.push(';');
        }
        let first = verts.next().map(|v| v.position);
        let last = verts.last().map(|v| v.position).or(first);
        for p in [first, last].into_iter().flatten() {
            s.push_str(&format!("{:.3},{:.3},{:.3};", p[0], p[1], p[2]));
        }
        s
    }

    /// Parse a mesh as the game holds it in memory: the file image loaded at guest
    /// address `base`, with every offset turned into a pointer. `data` must cover
    /// everything the pointers reach. Skins are skipped if they no longer parse.
    pub fn parse_at(data: &[u8], base: u32) -> Result<Self> {
        let rel = |v: u32| if v == NONE { NONE } else { v.wrapping_sub(base) };
        let mut r = Reader::new(data);
        ensure!(r.bytes(4)? == b"L3D0", "not an L3D mesh");
        let flags = r.u32()?;
        let _size = r.u32()?;
        let submesh_count = r.u32()? as usize;
        let submesh_offsets_offset = rel(r.u32()?);
        r.skip(32)?; // bounding box: zero in files, filled in by the game
        let _another = r.u32()?;
        let skin_count = r.u32()? as usize;
        let skin_offsets_offset = rel(r.u32()?);
        let extra_count = r.u32()? as usize;
        let extra_offset = rel(r.u32()?);
        let _footprint = r.u32()?;

        let offsets = |at: u32, n: usize| -> Result<Vec<u32>> {
            if n == 0 || at == NONE {
                return Ok(Vec::new());
            }
            let mut r = Reader::at(data, at as usize)?;
            (0..n).map(|_| r.u32().map(rel)).collect()
        };

        let mut extra_points = Vec::new();
        if extra_count > 0 && extra_offset != NONE {
            let mut r = Reader::at(data, extra_offset as usize)?;
            for _ in 0..extra_count {
                extra_points.push([r.f32()?, r.f32()?, r.f32()?]);
            }
        }

        let mut skins = Vec::new();
        for off in offsets(skin_offsets_offset, skin_count).or_else(|e| if base == 0 { Err(e) } else { Ok(Vec::new()) })? {
            if off as usize >= data.len() {
                continue; // 1.00 sometimes points at the end of the file
            }
            let skin = || -> Result<Skin> {
                let mut r = Reader::at(data, off as usize)?;
                let id = r.u32()?;
                let mut pixels = Vec::with_capacity(256 * 256 * 4);
                for _ in 0..256 * 256 {
                    let t = r.u16()?;
                    let n = |s: u16| (((t >> s) & 0xf) * 17) as u8;
                    pixels.extend_from_slice(&[n(8), n(4), n(0), n(12)]);
                }
                Ok(Skin { id, image: Rgba8Image { width: 256, height: 256, pixels } })
            };
            match skin() {
                Ok(s) => skins.push(s),
                Err(_) if base != 0 => {}
                Err(e) => return Err(e),
            }
        }

        let mut submeshes = Vec::with_capacity(submesh_count);
        for (si, off) in offsets(submesh_offsets_offset, submesh_count)?.into_iter().enumerate() {
            let mut r = Reader::at(data, off as usize).with_context(|| format!("submesh {si}"))?;
            let sflags = r.u32()?;
            let num_prims = r.u32()? as usize;
            let prims_offset = rel(r.u32()?);
            let num_bones = r.u32()? as usize;
            let bones_offset = rel(r.u32()?);

            let mut primitives = Vec::with_capacity(num_prims);
            for poff in offsets(prims_offset, num_prims)? {
                primitives.push(parse_primitive(data, poff as usize, &rel)?);
            }
            let mut bones = Vec::with_capacity(num_bones);
            if num_bones > 0 && bones_offset != NONE {
                let mut r = Reader::at(data, bones_offset as usize)?;
                for _ in 0..num_bones {
                    let parent = r.u32()?;
                    let first_child = r.u32()?;
                    let right_sibling = r.u32()?;
                    let mut orientation = [0f32; 9];
                    for o in &mut orientation {
                        *o = r.f32()?;
                    }
                    let position = [r.f32()?, r.f32()?, r.f32()?];
                    bones.push(Bone { parent, first_child, right_sibling, orientation, position });
                }
            }
            submeshes.push(Submesh { flags: sflags, primitives, bones });
        }

        Ok(Self { flags, submeshes, skins, extra_points })
    }
}

fn parse_primitive(data: &[u8], off: usize, rel: &dyn Fn(u32) -> u32) -> Result<Primitive> {
    let mut r = Reader::at(data, off)?;
    let kind = r.u32()?;
    let alpha_cutout_threshold = r.u8()?;
    let cull_mode = r.u8()?;
    r.skip(2)?;
    let skin_id = r.u32()?;
    let c = r.bytes(4)?;
    let material = Material { kind, alpha_cutout_threshold, cull_mode, skin_id, color: [c[0], c[1], c[2], c[3]] };
    let num_vertices = r.u32()? as usize;
    let vertices_offset = rel(r.u32()?);
    let num_triangles = r.u32()? as usize;
    let triangles_offset = rel(r.u32()?);
    let num_groups = r.u32()? as usize;
    let groups_offset = rel(r.u32()?);
    let _num_blends = r.u32()?;
    let _blends_offset = r.u32()?;

    let mut vertices = Vec::with_capacity(num_vertices);
    if num_vertices > 0 && vertices_offset != NONE {
        let mut r = Reader::at(data, vertices_offset as usize)?;
        for _ in 0..num_vertices {
            let position = [r.f32()?, r.f32()?, r.f32()?];
            let uv = [r.f32()?, r.f32()?];
            let normal = [r.f32()?, r.f32()?, r.f32()?];
            vertices.push(Vertex { position, uv, normal });
        }
    }
    let mut indices = Vec::with_capacity(num_triangles * 3);
    if num_triangles > 0 && triangles_offset != NONE {
        let mut r = Reader::at(data, triangles_offset as usize)?;
        for _ in 0..num_triangles * 3 {
            indices.push(r.u16()?);
        }
    }
    let mut groups = Vec::with_capacity(num_groups);
    if num_groups > 0 && groups_offset != NONE {
        let mut r = Reader::at(data, groups_offset as usize)?;
        for _ in 0..num_groups {
            groups.push((r.u16()?, r.u16()?));
        }
    }
    Ok(Primitive { material, vertices, indices, groups })
}
