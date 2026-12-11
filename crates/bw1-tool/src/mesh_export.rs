//! Converts `AllMeshes.g3d` into files the Unreal plugin imports.
//!
//! Output (in the output directory):
//! - `meshes.json`: one entry per mesh index with its name and sections.
//! - `mesh_NNN.bwm`: geometry, already in Unreal space (see `land_export.rs`).
//! - `tex_XXXX.png`: textures referenced by sections.
//!
//! `.bwm` layout (little-endian): b"BWM1", u32 section count, then per section:
//! u32 material index (into the mesh's `materials` list in `meshes.json`),
//! u32 vertex count V, u32 index count I, f32[3]×V positions (cm), f32[3]×V
//! normals, f32[2]×V UVs, u32×I indices (counter-clockwise front faces, as
//! Unreal's mesh builder expects; L3D stores them clockwise, so each triangle's
//! order is reversed).

use crate::write_png;
use anyhow::Result;
use bw1_formats::{l3d, pack};
use serde::Serialize;
use std::collections::{BTreeMap, BTreeSet};
use std::io::Read;
use std::path::Path;

/// A mesh section in game space (metres, Y up).
pub struct Section {
    pub material: l3d::Material,
    pub positions: Vec<[f32; 3]>,
    pub normals: Vec<[f32; 3]>,
    pub uvs: Vec<[f32; 2]>,
    pub indices: Vec<u32>,
}

/// Game space → Unreal space (cm), see `land_export.rs`.
pub fn to_unreal(p: [f32; 3], scale: f32) -> [f32; 3] {
    [p[2] * scale, p[0] * scale, p[1] * scale]
}

/// Flatten a mesh into sections in its rest pose: boned vertices are moved by
/// their bone's model matrix; submeshes of the most detailed LOD are used.
/// Submeshes with a build status (scaffolding) are left out: they belong to a
/// building only while it is being built.
pub fn bake(mesh: &l3d::Mesh) -> Vec<Section> {
    bake_status(mesh, 0)
}

/// Like [`bake`], but of the parts shown in one state of a building: 0 is the
/// building itself, 1 the scaffolding while it is built.
pub fn bake_status(mesh: &l3d::Mesh, status: u32) -> Vec<Section> {
    let mut out = Vec::new();
    // Bit 0 of the LOD mask is the closest range. Meshes with levels of detail
    // (bushes) list the coarsest, a flat card, first.
    let closest: Vec<&l3d::Submesh> = mesh.submeshes.iter().filter(|s| s.lod_mask() & 1 != 0 && s.status() == status).collect();
    let chosen: Vec<&l3d::Submesh> = match (closest.is_empty(), status) {
        (false, _) => closest,
        (true, 0) => mesh.submeshes.iter().take(1).collect(),
        (true, _) => return out,
    };
    for sub in chosen {
        let bone_mats = bone_matrices(&sub.bones);
        for prim in &sub.primitives {
            let mut positions = Vec::with_capacity(prim.vertices.len());
            let mut normals = Vec::with_capacity(prim.vertices.len());
            let mut bone_of = vec![u16::MAX; prim.vertices.len()];
            let mut v = 0usize;
            for &(count, bone) in &prim.groups {
                for _ in 0..count {
                    if v < bone_of.len() {
                        bone_of[v] = bone;
                    }
                    v += 1;
                }
            }
            for (i, vert) in prim.vertices.iter().enumerate() {
                match bone_mats.get(bone_of[i] as usize) {
                    Some(m) if sub.has_bones() => {
                        positions.push(transform(m, vert.position, true));
                        normals.push(normalize(transform(m, vert.normal, false)));
                    }
                    _ => {
                        positions.push(vert.position);
                        normals.push(vert.normal);
                    }
                }
            }
            out.push(Section {
                material: prim.material,
                positions,
                normals,
                uvs: prim.vertices.iter().map(|v| v.uv).collect(),
                // Unreal treats the reverse winding as front-facing; as stored, every
                // mesh rendered inside out.
                indices: prim.indices.chunks_exact(3).flat_map(|t| [t[0] as u32, t[2] as u32, t[1] as u32]).collect(),
            });
        }
    }
    out
}

/// Column-major 3×4 (`[c0, c1, c2, t]`), model space of each bone.
fn bone_matrices(bones: &[l3d::Bone]) -> Vec<[f32; 12]> {
    let mut mats: Vec<[f32; 12]> = Vec::with_capacity(bones.len());
    for b in bones {
        let mut local = [0f32; 12];
        local[..9].copy_from_slice(&b.orientation);
        local[9..].copy_from_slice(&b.position);
        let m = match mats.get(b.parent as usize) {
            Some(parent) if (b.parent as usize) < mats.len() => mul(parent, &local),
            _ => local,
        };
        mats.push(m);
    }
    mats
}

pub fn transform(m: &[f32; 12], p: [f32; 3], point: bool) -> [f32; 3] {
    let w = if point { 1.0 } else { 0.0 };
    [
        m[0] * p[0] + m[3] * p[1] + m[6] * p[2] + m[9] * w,
        m[1] * p[0] + m[4] * p[1] + m[7] * p[2] + m[10] * w,
        m[2] * p[0] + m[5] * p[1] + m[8] * p[2] + m[11] * w,
    ]
}

fn mul(a: &[f32; 12], b: &[f32; 12]) -> [f32; 12] {
    let c0 = transform(a, [b[0], b[1], b[2]], false);
    let c1 = transform(a, [b[3], b[4], b[5]], false);
    let c2 = transform(a, [b[6], b[7], b[8]], false);
    let t = transform(a, [b[9], b[10], b[11]], true);
    [c0[0], c0[1], c0[2], c1[0], c1[1], c1[2], c2[0], c2[1], c2[2], t[0], t[1], t[2]]
}

fn normalize(a: [f32; 3]) -> [f32; 3] {
    let l = (a[0] * a[0] + a[1] * a[1] + a[2] * a[2]).sqrt().max(1e-12);
    [a[0] / l, a[1] / l, a[2] / l]
}

#[derive(Serialize)]
pub struct MeshEntry {
    pub index: usize,
    pub name: String,
    pub file: String,
    pub materials: Vec<MaterialEntry>,
    /// Bounds in Unreal space (cm).
    pub min: [f32; 3],
    pub max: [f32; 3],
    pub boned: bool,
    /// [`l3d::Mesh::signature`]: how the bridge recognises meshes outside the pack.
    pub signature: String,
    /// The index of its scaffolding, for a building that has some.
    #[serde(skip_serializing_if = "Option::is_none")]
    pub scaffold: Option<usize>,
}

#[derive(Serialize, PartialEq, Clone)]
pub struct MaterialEntry {
    pub texture: Option<String>,
    /// Linear-ish sRGB colour for untextured materials (RGBA).
    pub color: [u8; 4],
    /// "opaque", "masked", "translucent" or "additive".
    pub blend: &'static str,
    pub two_sided: bool,
}

fn material_entry(m: &l3d::Material, texture: Option<String>) -> MaterialEntry {
    let blend = match m.kind {
        0xa..=0xd => "additive",
        9 | 0xf | 0x10 | 0x12 | 4 | 6 => "masked",
        1 | 3 | 5 | 7 | 8 => "translucent",
        _ => "opaque",
    };
    MaterialEntry {
        texture,
        color: [m.color[2], m.color[1], m.color[0], m.color[3]],
        blend,
        two_sided: m.cull_mode == 0 || m.cull_mode == 1,
    }
}

/// Parse `AllMeshes.h` for the `MSH_*` names.
pub fn mesh_names(header: &str) -> BTreeMap<usize, String> {
    let mut names = BTreeMap::new();
    for line in header.lines() {
        let line = line.trim();
        let Some(rest) = line.strip_prefix("MSH_") else { continue };
        let mut parts = rest.split('=');
        let (Some(name), Some(num)) = (parts.next(), parts.next()) else { continue };
        let num = num.trim().trim_end_matches(|c: char| !c.is_ascii_digit()).trim();
        let num = num.split(',').next().unwrap_or("").trim();
        if let Ok(n) = num.parse::<usize>() {
            names.insert(n, name.trim().to_string());
        }
    }
    names
}

/// Index of the first standalone mesh (files outside `AllMeshes.g3d`).
pub const FIRST_FILE_MESH: usize = 1000;
/// A building's scaffolding is this much after the building.
pub const FIRST_SCAFFOLD: usize = 10000;

pub fn export(g3d: &Path, header: Option<&Path>, out: &Path) -> Result<Vec<MeshEntry>> {
    let p = pack::Pack::parse(&std::fs::read(g3d)?)?;
    let names = match header {
        Some(h) => mesh_names(&std::fs::read_to_string(h)?),
        None => BTreeMap::new(),
    };
    std::fs::create_dir_all(out)?;
    let mut x = Exporter {
        out,
        pack: &p,
        pack_textures: p.texture_ids()?.into_iter().collect(),
        written: BTreeSet::new(),
        entries: Vec::new(),
        shared_skins: BTreeMap::new(),
    };
    for (i, raw) in p.meshes()?.iter().enumerate() {
        match l3d::Mesh::parse(raw) {
            Ok(mesh) => x.add(i, names.get(&i).cloned().unwrap_or_else(|| format!("MESH_{i}")), &mesh)?,
            Err(e) => eprintln!("mesh {i}: {e:#}"),
        }
    }
    // Meshes the game loads from their own files: the temple (Citadel), creatures,
    // the intro family and others. They get indices from FIRST_FILE_MESH on.
    let data = g3d.parent().unwrap_or(Path::new("."));
    let standalone = standalone_meshes(data)?;
    // Some files name a skin without embedding it (the temple variants all use the
    // one in b_first_temple), so skins are shared by id across files.
    for (k, (_, mesh)) in standalone.iter().enumerate() {
        for skin in &mesh.skins {
            x.shared_skins.entry(skin.id).or_insert((FIRST_FILE_MESH + k, skin.image.clone()));
        }
    }
    for (k, (name, mesh)) in standalone.into_iter().enumerate() {
        x.add(FIRST_FILE_MESH + k, name, &mesh)?;
    }
    std::fs::write(out.join("meshes.json"), serde_json::to_string_pretty(&x.entries)?)?;
    Ok(x.entries)
}

/// Every L3D file under `data` (plain or `.zzz`: a u32 length, then zlib), sorted by
/// path so indices are stable, named after the path.
fn standalone_meshes(data: &Path) -> Result<Vec<(String, l3d::Mesh)>> {
    let mut files = Vec::new();
    let mut dirs = vec![data.to_path_buf()];
    while let Some(d) = dirs.pop() {
        for e in std::fs::read_dir(&d)? {
            let p = e?.path();
            if p.is_dir() {
                dirs.push(p);
            } else {
                files.push(p);
            }
        }
    }
    files.sort();
    let mut out = Vec::new();
    // Meshes inside other files (the advisors, in their help sprites) go after the
    // rest, so the indices before them stay as they were.
    let mut embedded = Vec::new();
    for f in files {
        let mut bytes = std::fs::read(&f)?;
        if f.extension().is_some_and(|e| e.eq_ignore_ascii_case("zzz")) && bytes.len() > 4 {
            let mut dec = Vec::new();
            if flate2::read::ZlibDecoder::new(&bytes[4..]).read_to_end(&mut dec).is_err() {
                continue;
            }
            bytes = dec;
        }
        let rel = f.strip_prefix(data).unwrap_or(&f).with_extension("");
        let name: String = rel
            .to_string_lossy()
            .chars()
            .map(|c| if c.is_ascii_alphanumeric() { c } else { '_' })
            .collect();
        if !bytes.starts_with(b"L3D0") {
            if f.extension().is_some_and(|e| e.eq_ignore_ascii_case("hd")) {
                if let Some(at) = bytes.windows(4).position(|w| w == b"L3D0") {
                    match l3d::Mesh::parse(&bytes[at..]) {
                        Ok(m) => embedded.push((name, m)),
                        Err(e) => eprintln!("{} at {at}: {e:#}", f.display()),
                    }
                }
            }
            continue;
        }
        match l3d::Mesh::parse(&bytes) {
            Ok(m) => out.push((name, m)),
            Err(e) => eprintln!("{}: {e:#}", f.display()),
        }
    }
    out.extend(embedded);
    Ok(out)
}

struct Exporter<'a> {
    out: &'a Path,
    pack: &'a pack::Pack,
    pack_textures: BTreeSet<u32>,
    written: BTreeSet<String>,
    entries: Vec<MeshEntry>,
    /// Skin id → (first mesh embedding it, image), for files that only reference it.
    shared_skins: BTreeMap<u32, (usize, bw1_formats::Rgba8Image)>,
}

impl Exporter<'_> {
    /// The PNG for a material's texture: the mesh's own skin if it has one (named
    /// per mesh, since files reuse skin ids), else the pack texture of that id.
    fn texture(&mut self, index: usize, mesh: &l3d::Mesh, id: u32) -> Result<Option<String>> {
        let own = mesh.skins.iter().find(|k| k.id == id);
        let shared = if own.is_none() && !self.pack_textures.contains(&id) { self.shared_skins.get(&id) } else { None };
        let file = match (own, shared) {
            (Some(_), _) => format!("tex_m{index:04}_{id:x}.png"),
            (None, Some((owner, _))) => format!("tex_m{owner:04}_{id:x}.png"),
            (None, None) => format!("tex_{id:04x}.png"),
        };
        if !self.written.contains(&file) {
            let img = match (own, shared) {
                (Some(skin), _) => Some(skin.image.clone()),
                (None, Some((_, img))) => Some(img.clone()),
                (None, None) if self.pack_textures.contains(&id) => self.pack.texture(id).ok(),
                (None, None) => None,
            };
            let Some(img) = img else {
                eprintln!("mesh {index}: texture {id:x} not found");
                return Ok(None);
            };
            write_png(&self.out.join(&file), &img)?;
            self.written.insert(file.clone());
        }
        Ok(Some(file))
    }

    fn add(&mut self, i: usize, name: String, mesh: &l3d::Mesh) -> Result<()> {
        let scaffold = bake_status(mesh, 1);
        let at = self.entries.len();
        self.add_sections(i, name.clone(), mesh, bake(mesh), mesh.signature())?;
        if !scaffold.is_empty() {
            self.add_sections(FIRST_SCAFFOLD + i, format!("{name}_SCAFFOLD"), mesh, scaffold, String::new())?;
            self.entries[at].scaffold = Some(FIRST_SCAFFOLD + i);
        }
        Ok(())
    }

    fn add_sections(&mut self, i: usize, name: String, mesh: &l3d::Mesh, sections: Vec<Section>, signature: String) -> Result<()> {
        let mut materials: Vec<MaterialEntry> = Vec::new();
        let mut buf = Vec::new();
        buf.extend_from_slice(b"BWM1");
        buf.extend_from_slice(&(sections.len() as u32).to_le_bytes());
        let (mut lo, mut hi) = ([f32::MAX; 3], [f32::MIN; 3]);
        for s in &sections {
            let texture = if s.material.is_textured() { self.texture(i, mesh, s.material.skin_id)? } else { None };
            let entry = material_entry(&s.material, texture);
            let mi = materials.iter().position(|m| *m == entry).unwrap_or_else(|| {
                materials.push(entry.clone());
                materials.len() - 1
            });
            buf.extend_from_slice(&(mi as u32).to_le_bytes());
            buf.extend_from_slice(&(s.positions.len() as u32).to_le_bytes());
            buf.extend_from_slice(&(s.indices.len() as u32).to_le_bytes());
            for &p in &s.positions {
                let u = to_unreal(p, 100.0);
                for k in 0..3 {
                    lo[k] = lo[k].min(u[k]);
                    hi[k] = hi[k].max(u[k]);
                    buf.extend_from_slice(&u[k].to_le_bytes());
                }
            }
            for &n in &s.normals {
                for c in to_unreal(n, 1.0) {
                    buf.extend_from_slice(&c.to_le_bytes());
                }
            }
            for &uv in &s.uvs {
                buf.extend_from_slice(&uv[0].to_le_bytes());
                buf.extend_from_slice(&uv[1].to_le_bytes());
            }
            for &ix in &s.indices {
                buf.extend_from_slice(&ix.to_le_bytes());
            }
        }
        let file = format!("mesh_{i:04}.bwm");
        std::fs::write(self.out.join(&file), &buf)?;
        self.entries.push(MeshEntry {
            index: i,
            name,
            file,
            materials,
            min: lo,
            max: hi,
            boned: mesh.submeshes.iter().any(|s| s.has_bones()),
            signature,
            scaffold: None,
        });
        Ok(())
    }
}
