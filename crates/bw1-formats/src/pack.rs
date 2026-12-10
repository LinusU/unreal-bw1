//! `LiOnHeAd` pack files such as `Data/AllMeshes.g3d`: named blocks holding L3D
//! meshes (`MESHES`), a texture index (`INFO`) and one block per texture, named by
//! the texture id in lowercase hexadecimal.

use crate::Rgba8Image;
use crate::reader::Reader;
use anyhow::{Context, Result, bail, ensure};
use std::collections::BTreeMap;

pub struct Pack {
    pub blocks: BTreeMap<String, Vec<u8>>,
}

impl Pack {
    pub fn parse(data: &[u8]) -> Result<Self> {
        let mut r = Reader::new(data);
        ensure!(r.bytes(8)? == b"LiOnHeAd", "not a LiOnHeAd pack");
        let mut blocks = BTreeMap::new();
        while r.remaining() >= 36 {
            let name_raw = r.bytes(32)?;
            let end = name_raw.iter().position(|&b| b == 0).unwrap_or(32);
            let name = String::from_utf8_lossy(&name_raw[..end]).into_owned();
            let size = r.u32()? as usize;
            let body = r.bytes(size).with_context(|| format!("block {name}"))?.to_vec();
            blocks.insert(name, body);
        }
        Ok(Self { blocks })
    }

    /// Raw L3D files from the `MESHES` block, in mesh-index order.
    pub fn meshes(&self) -> Result<Vec<&[u8]>> {
        let data = self.blocks.get("MESHES").context("pack has no MESHES block")?;
        let mut r = Reader::new(data);
        ensure!(r.bytes(4)? == b"MKJC", "MESHES block has a bad magic");
        let count = r.u32()? as usize;
        let mut offsets = Vec::with_capacity(count);
        for _ in 0..count {
            offsets.push(r.u32()? as usize);
        }
        let mut out = Vec::with_capacity(count);
        for i in 0..count {
            let start = offsets[i];
            let end = if i + 1 < count { offsets[i + 1] } else { data.len() };
            ensure!(start <= end && end <= data.len(), "mesh {i} has bad bounds");
            out.push(&data[start..end]);
        }
        Ok(out)
    }

    /// Texture ids listed in the `INFO` block.
    pub fn texture_ids(&self) -> Result<Vec<u32>> {
        let Some(data) = self.blocks.get("INFO") else { return Ok(Vec::new()) };
        let mut r = Reader::new(data);
        let count = r.u32()? as usize;
        let mut ids = Vec::with_capacity(count);
        for _ in 0..count {
            ids.push(r.u32()?);
            r.u32()?;
        }
        Ok(ids)
    }

    /// Decode texture `id` (a G3D texture header followed by a headerless DDS).
    pub fn texture(&self, id: u32) -> Result<Rgba8Image> {
        let data = self.blocks.get(&format!("{id:x}")).with_context(|| format!("no texture block {id:x}"))?;
        let mut r = Reader::new(data);
        let _size = r.u32()?;
        let tex_id = r.u32()?;
        let _type = r.u32()?;
        let _dds_size = r.u32()?;
        ensure!(tex_id == id, "texture block {id:x} holds texture {tex_id:x}");
        decode_dds(&data[r.pos()..])
    }
}

/// Decode a DDS surface that starts at the 124-byte DDS header (no "DDS " magic).
pub fn decode_dds(data: &[u8]) -> Result<Rgba8Image> {
    let mut r = Reader::new(data);
    ensure!(r.u32()? == 124, "bad DDS header size");
    let _flags = r.u32()?;
    let height = r.u32()? as usize;
    let width = r.u32()? as usize;
    let _pitch = r.u32()?;
    r.skip(4 + 4 + 44)?; // depth, mip count, reserved
    ensure!(r.u32()? == 32, "bad DDS pixel format size");
    let pf_flags = r.u32()?;
    let fourcc: [u8; 4] = r.bytes(4)?.try_into().unwrap();
    let bit_count = r.u32()?;
    let masks = [r.u32()?, r.u32()?, r.u32()?, r.u32()?];
    r.skip(16 + 4)?; // caps, reserved
    let body = &data[r.pos()..];
    let mut pixels = vec![0u8; width * height * 4];

    if pf_flags & 0x4 != 0 {
        let format = match &fourcc {
            b"DXT1" => texpresso::Format::Bc1,
            b"DXT3" => texpresso::Format::Bc2,
            b"DXT5" => texpresso::Format::Bc3,
            other => bail!("unsupported DDS fourcc {:?}", String::from_utf8_lossy(other)),
        };
        let need = format.compressed_size(width, height);
        ensure!(body.len() >= need, "DDS body too short");
        format.decompress(&body[..need], width, height, &mut pixels);
    } else {
        let bpp = (bit_count / 8) as usize;
        ensure!(matches!(bpp, 2 | 3 | 4), "unsupported DDS bit count {bit_count}");
        ensure!(body.len() >= width * height * bpp, "DDS body too short");
        let has_alpha = pf_flags & 0x1 != 0;
        for i in 0..width * height {
            let mut v = 0u32;
            for k in 0..bpp {
                v |= (body[i * bpp + k] as u32) << (8 * k);
            }
            for (c, &m) in masks.iter().enumerate() {
                pixels[i * 4 + c] = if c == 3 && (!has_alpha || m == 0) { 255 } else { extract(v, m) };
            }
        }
    }
    Ok(Rgba8Image { width: width as u32, height: height as u32, pixels })
}

fn extract(v: u32, mask: u32) -> u8 {
    if mask == 0 {
        return 0;
    }
    let shift = mask.trailing_zeros();
    let max = mask >> shift;
    (((v & mask) >> shift) * 255 / max) as u8
}
