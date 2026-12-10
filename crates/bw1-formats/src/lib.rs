//! Readers for the Black & White (2001) data formats needed by the renderer.
//!
//! Layouts follow openblack's documented readers (`components/lnd`, `components/l3d`,
//! `components/pack`). All files are little-endian.

pub mod l3d;
pub mod lnd;
pub mod pack;

mod reader;

/// Decoded RGBA8 image.
#[derive(Clone, Debug)]
pub struct Rgba8Image {
    pub width: u32,
    pub height: u32,
    pub pixels: Vec<u8>,
}
