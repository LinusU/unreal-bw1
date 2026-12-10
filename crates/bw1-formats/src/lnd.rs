//! `.lnd` landscape files (`Data/Landscape/Land*.lnd`).
//!
//! The island is a 32×32 grid of blocks; each block has 17×17 cells (16×16 plus a
//! shared edge). A 1024-byte lookup table maps block grid position `(bx << 5) | bz`
//! to a 1-based block index (0 = no block, i.e. open sea). Each cell is a vertex of
//! the height field: 10 world units apart, altitude in units of 0.67.

use crate::Rgba8Image;
use crate::reader::Reader;
use anyhow::{Context, Result, bail, ensure};

pub const CELL_SIZE: f32 = 10.0;
pub const HEIGHT_UNIT: f32 = 0.67;
/// Cells per side of the whole map.
pub const MAP_CELLS: usize = 512;
const BLOCK_SIZE: usize = 2520;
const COUNTRY_SIZE: usize = 3076;
const MATERIAL_SIZE: usize = 0x20002;

#[derive(Clone, Copy, Debug, Default)]
pub struct Cell {
    pub r: u8,
    pub g: u8,
    pub b: u8,
    pub luminosity: u8,
    pub altitude: u8,
    pub save_color: u8,
    /// Bits 0–3 country, 4 has water, 5 coastline, 6 full water, 7 split.
    pub properties: u8,
    pub flags: u8,
}

impl Cell {
    pub fn country(&self) -> usize {
        (self.properties & 0xf) as usize
    }
    pub fn has_water(&self) -> bool {
        self.properties & 0x10 != 0
    }
    pub fn coastline(&self) -> bool {
        self.properties & 0x20 != 0
    }
    pub fn full_water(&self) -> bool {
        self.properties & 0x40 != 0
    }
    /// The cell's quad is split along the other diagonal.
    pub fn split(&self) -> bool {
        self.properties & 0x80 != 0
    }
}

#[derive(Clone, Copy, Debug, Default)]
pub struct MapMaterial {
    pub indices: [u32; 2],
    pub coefficient: u32,
}

#[derive(Clone, Debug)]
pub struct Country {
    pub terrain_type: u32,
    /// Indexed by `(altitude + noise) % 256`.
    pub materials: Vec<MapMaterial>,
}

#[derive(Clone, Debug)]
pub struct Material {
    pub terrain_type: u16,
    /// 256×256 texels, B5G5R5A1.
    pub texels: Vec<u16>,
}

impl Material {
    pub fn to_rgba(&self) -> Rgba8Image {
        let mut pixels = Vec::with_capacity(256 * 256 * 4);
        for &t in &self.texels {
            let b = (t & 0x1f) as u32;
            let g = ((t >> 5) & 0x1f) as u32;
            let r = ((t >> 10) & 0x1f) as u32;
            pixels.extend_from_slice(&[(r * 255 / 31) as u8, (g * 255 / 31) as u8, (b * 255 / 31) as u8, 255]);
        }
        Rgba8Image { width: 256, height: 256, pixels }
    }
}

pub struct Land {
    pub lookup: [u8; 1024],
    /// Blocks in file order (block index 1 is `blocks[0]`).
    pub blocks: Vec<[Cell; 17 * 17]>,
    pub countries: Vec<Country>,
    pub materials: Vec<Material>,
    pub noise: Vec<u8>,
    pub bump: Vec<u8>,
}

impl Land {
    pub fn parse(data: &[u8]) -> Result<Self> {
        let mut r = Reader::new(data);
        let block_count = r.u32()? as usize;
        let lookup: [u8; 1024] = r.bytes(1024)?.try_into().unwrap();
        let material_count = r.u32()? as usize;
        let country_count = r.u32()? as usize;
        let block_size = r.u32()? as usize;
        let material_size = r.u32()? as usize;
        let country_size = r.u32()? as usize;
        let low_res_count = r.u32()? as usize;
        ensure!(block_size == BLOCK_SIZE, "unexpected block size {block_size}");
        ensure!(material_size == MATERIAL_SIZE, "unexpected material size {material_size}");
        ensure!(country_size == COUNTRY_SIZE, "unexpected country size {country_size}");
        ensure!(block_count >= 1, "no blocks");

        for i in 0..low_res_count {
            // texture, material, unknown, index, size; `size` counts itself.
            r.skip(16)?;
            let size = r.u32()? as usize;
            ensure!(size >= 4, "low-resolution texture {i} has size {size}");
            r.skip(size - 4)?;
        }

        let mut blocks = Vec::with_capacity(block_count - 1);
        for _ in 0..block_count - 1 {
            let raw = r.bytes(BLOCK_SIZE)?;
            let mut cells = [Cell::default(); 17 * 17];
            for (i, c) in cells.iter_mut().enumerate() {
                let b = &raw[i * 8..i * 8 + 8];
                *c = Cell {
                    r: b[0],
                    g: b[1],
                    b: b[2],
                    luminosity: b[3],
                    altitude: b[4],
                    save_color: b[5],
                    properties: b[6],
                    flags: b[7],
                };
            }
            blocks.push(cells);
        }

        let mut countries = Vec::with_capacity(country_count);
        for _ in 0..country_count {
            let terrain_type = r.u32()?;
            let mut materials = Vec::with_capacity(256);
            for _ in 0..256 {
                materials.push(MapMaterial { indices: [r.u32()?, r.u32()?], coefficient: r.u32()? });
            }
            countries.push(Country { terrain_type, materials });
        }

        let mut materials = Vec::with_capacity(material_count);
        for _ in 0..material_count {
            let terrain_type = r.u16()?;
            let mut texels = Vec::with_capacity(256 * 256);
            for _ in 0..256 * 256 {
                texels.push(r.u16()?);
            }
            materials.push(Material { terrain_type, texels });
        }

        let noise = r.bytes(0x10000).context("noise map")?.to_vec();
        let bump = r.bytes(0x10000).context("bump map")?.to_vec();
        if r.remaining() != 0 {
            // Some files carry trailing data that the game does not use.
            log_trailing(r.remaining());
        }
        if blocks.is_empty() {
            bail!("landscape has no blocks");
        }
        Ok(Self { lookup, blocks, countries, materials, noise, bump })
    }

    /// The cell at map coordinates (`x` east, `z` north), each 0..=512. Coordinates
    /// outside any block (open sea) return a zero cell.
    pub fn cell(&self, x: usize, z: usize) -> Cell {
        // The 17th row/column of a block duplicates the first of its neighbour,
        // so the last vertex of the map (512) is read from the 17th of block 31.
        let (bx, cx) = if x >= MAP_CELLS { (31, 16) } else { (x >> 4, x & 15) };
        let (bz, cz) = if z >= MAP_CELLS { (31, 16) } else { (z >> 4, z & 15) };
        let index = self.lookup[(bx << 5) | bz] as usize;
        if index == 0 || index > self.blocks.len() {
            return Cell::default();
        }
        self.blocks[index - 1][cx * 17 + cz]
    }

    /// World-space height of the vertex at map coordinates.
    pub fn height(&self, x: usize, z: usize) -> f32 {
        self.cell(x, z).altitude as f32 * HEIGHT_UNIT
    }

    /// The two land materials and their blend coefficient used at a vertex.
    pub fn map_material(&self, x: usize, z: usize) -> Option<MapMaterial> {
        let cell = self.cell(x, z);
        let country = self.countries.get(cell.country())?;
        let noise = self.noise[(x & 255) * 256 + (z & 255)] as usize;
        Some(country.materials[(cell.altitude as usize + noise) % 256])
    }
}

fn log_trailing(n: usize) {
    eprintln!("lnd: {n} trailing bytes ignored");
}
