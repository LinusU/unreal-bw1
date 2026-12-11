//! Reads Black & White v1.20 (`runblack.exe` as decrypted for bw1-decomp,
//! BW1W120) state out of guest memory.
//!
//! Addresses and offsets come from the bw1-decomp symbols and disassembly of that
//! executable (image base 0x400000, not relocated). World space is the game's:
//! metres, Y up, left-handed.

use crate::drydock::Drydock;
use anyhow::Result;
use std::collections::HashMap;

/// `LH3DCamera` static: pos f32[3], foc f32[3], fov (horizontal, radians).
const CAMERA: u32 = 0x00EA_1DB8;
/// Camera near plane (dynamic).
const CAMERA_NEAR: u32 = 0x00E8_39E0;
/// `LH3DMesh::MeshPack` → { s32 count, LH3DMesh* meshes[] }.
const MESH_PACK: u32 = 0x00E9_FE34;
const MESH_PACK_MAX: usize = 704;
/// Per-frame draw list built by `GLandscape::PreDraw`.
const DRAW_OBJECTS: u32 = 0x00D1_D28C;
const DRAW_OBJECT_ACTIVE: u32 = 0x00D1_A3AC;
const DRAW_OBJECT_COUNT: u32 = 0x00D2_0198;
const DRAW_OBJECT_MAX: usize = 3000;
/// The objects of each 160 m square of the map, in view or not: `[32 * x + z]` points
/// at `{ count, _, objects }`. The draw list is filled from the squares in view.
const CELL_OBJECTS: u32 = 0x00D1_89D8;
const CELLS: usize = 32;
const CELL_SIZE: f32 = 160.0;
/// The objects that are in no square, which the draw list takes too: how many, and
/// (eight bytes on) where they are listed.
const LOOSE_OBJECTS: u32 = 0x00D1_99E0;
/// How far from the camera a square may be for its objects to be drawn.
const DRAW_DISTANCE: u32 = 0x00C3_7200;
/// Set once a thing is gone from the game, in the byte at this offset.
const OBJ_GONE: usize = 0x0A;
/// Squares this near the camera are taken whichever way it looks, in metres.
const WIDE_NEAR: f32 = 2.0 * CELL_SIZE;
/// How far outside the game's own view objects are still taken, in degrees: what a
/// camera turning fast sweeps before the game has drawn its next frame.
const WIDE_MARGIN: f32 = 30.0;
/// The objects outside the game's view are read once in this many snapshots. Nobody
/// sees them until the camera turns, and reading them all cost a quarter of a frame.
const WIDE_EVERY: u32 = 4;
/// `GGame*`.
const GAME: u32 = 0x00D0_195C;
/// `GLandscape::Filename`.
const LAND_FILENAME: u32 = 0x00D9_9580;

/// `GGameInfo::GetVisualTime`: the hour the game's sky shows, 0 to 24. It trails the
/// game's clock, so a script that sets the time turns the sky there smoothly.
/// Objects the landscape draws itself, such as the intro's family: `{ _, 3D object,
/// next, .., owner Object at 0x18 }`.
const SPECIAL_NODES: u32 = 0x00EB_9A08;
const SPECIAL_NODE_SIZE: usize = 0x1C;
const SPECIAL_NODE_3D: usize = 0x04;
const SPECIAL_NODE_NEXT: usize = 0x08;
const SPECIAL_NODE_OWNER: usize = 0x18;
/// `GGame`'s list of `Whale`s (the sharks): `{ next, Object* }`.
const GAME_WHALES: u32 = 0x0020_5CD4;
/// The god's hand of the intro, while it is shown (an animated 3D object).
const INTRO_HAND: u32 = 0x00D1_9C98;
/// Every 3D object, linked through `G3D_NEXT`.
const ALL_3D: u32 = 0x00EA_1AE4;
const G3D_NEXT: u32 = 0x70;
/// More than there are 3D objects on a land.
const ALL_3D_MAX: usize = 20_000;
/// The advisors' host: `{ _, good, evil, good shown, evil shown }`, each advisor's
/// skinned 3D object at `0x1C`.
const ADVISORS: u32 = 0x00EC_80F0;
const ADVISORS_SIZE: usize = 0x14;
const ADVISOR_3D: u32 = 0x1C;
/// More than any of these lists hold.
const LIST_MAX: usize = 64;
const VISUAL_TIME: u32 = 0x00BF_3380;
/// The colours the game gives the sky and the light at this time of day (ARGB).
const SKY_COLOUR: u32 = 0x00FA_26A4;
const LIGHT_COLOUR: u32 = 0x00FA_26C8;
/// What they are by day, on the first land.
const DAY_SKY_COLOUR: u32 = 0xBFD3C5;
const DAY_LIGHT_COLOUR: u32 = 0xFCF5E4;
/// What `LH3DSky::SetDayNightTimes` stored, as hours from midnight on either side of
/// it: full day from, dusk until, dusk from, night until.
const SKY_TIMES: u32 = 0x00FA_2694;
/// The moon's phase in radians: full at 0, new at π.
const MOON_PHASE: u32 = 0x00FA_2724;

/// Offset in `GGame` of the list of `Mist` things: its first one, then how many.
const GAME_MISTS: u32 = 0x0020_5C24;
const MIST_MAX: usize = 256;
/// `Mist` members: its `LH3DMist`, its colour (0xAARRGGBB) and the next in the list.
const MIST_3D: u32 = 0x28;
const MIST_COLOR: u32 = 0x30;
const MIST_NEXT: u32 = 0x50;
const MIST_SIZE: usize = 0x54;
/// `LH3DMist` members after its `LH3DObject`: flags (bit 1: a height scale is set),
/// how many times its dome is scaled, the height scale and the opacity (0 to 255).
/// `Mist::SetFade` animates the scale and the opacity.
const MIST_3D_FLAGS: u32 = 0x80;
const MIST_3D_SCALE: u32 = 0x88;
const MIST_3D_HEIGHT: u32 = 0x8C;
const MIST_3D_ALPHA: u32 = 0x90;
const MIST_3D_SIZE: usize = 0x94;
/// The game's mist dome reaches this far in each direction before it is scaled.
pub const MIST_RADIUS_M: f32 = 20.0;

/// Vtable of `Field`: its `Draw` leaves an empty field out and sinks a young crop into
/// the ground, putting the matrix back before we can read it.
const FIELD_VTABLE: u32 = 0x008D_9B7C;
/// Global compared with a field's growth: below it nothing shows.
const FIELD_MIN_GROWTH: u32 = 0x00D4_D6C0;
/// `Field` members: food, growth, the animated sink (0 grown, -1 none), type info.
const FIELD_FOOD: u32 = 0xD0;
const FIELD_GROWTH: u32 = 0xDC;
const FIELD_SINK: u32 = 0xE8;
const FIELD_INFO: u32 = 0x120;
const FIELD_SIZE: usize = 0x124;
/// `GFieldTypeInfo`: the food a field needs for its crop, a quarter of which shows.
const FIELD_INFO_FOOD: u32 = 0x120;
/// The deepest `Field::Draw` lowers a crop, as a fraction of its height.
const FIELD_MAX_SINK: f32 = -0.8;

/// Vtable of `TotemStatue` (the raised hand), and its second 3D object: the drum it
/// stands on, which it draws by lending it the object's own 3D slot for a moment.
const TOTEM_STATUE_VTABLE: u32 = 0x008E_029C;
const TOTEM_STATUE_BASE: u32 = 0x8C;

/// Vtable of `TownDesireFlags`: its `Draw` only raises a flag once the town has a
/// storage pit to fly it from and the desire is strong enough.
const FLAG_VTABLE: u32 = 0x008E_9B6C;
/// Flag members: desire index, town, how far the flag is raised.
const FLAG_DESIRE: u32 = 0x5C;
const FLAG_TOWN: u32 = 0x64;
const FLAG_LEVEL: u32 = 0x68;
const FLAG_SIZE: usize = 0x6C;
const TOWN_STORAGE_PIT: u32 = 0x30;
/// Bit 0 of this `GameThing` byte is set once it is no longer available.
const THING_GONE: u32 = 0xA;
/// Per-desire info records and the level a flag first shows at.
const DESIRE_INFO: u32 = 0x00DA_2930;
const DESIRE_INFO_SIZE: u32 = 0x90;
const DESIRE_INFO_THRESHOLD: u32 = 0x14;

// Object
const OBJ_INFO: usize = 0x28;
const OBJ_SERIAL: usize = 0x3C;
const OBJ_3D: usize = 0x40;
const OBJ_SIZE: usize = 0x60;
/// How far a building is built, 0 to 1 (`MultiMapFixed::GetPercentBuilt`).
const OBJ_BUILT: usize = 0x5C;
/// From this far built the game lowers the scaffolding, until it is gone at 1.
const SCAFFOLD_FROM: f32 = 0.8;
// GObjectInfo
const INFO_TYPE: usize = 0x10;
const INFO_NAME: usize = 0x18;
// Game3DObject / LH3DObject
const G3D_FLAGS2: usize = 0x08;
const G3D_MATRIX: usize = 0x14;
const G3D_MESH: usize = 0x7C;
/// The colour some objects are drawn in, the family's eyes for one.
const G3D_COLOUR: usize = 0x4C;
const G3D_SIZE: usize = 0x88;
/// Vtables of the `LH3DObject` classes whose `IsMorphWithLand` is true: the game
/// moves their vertices up and down to follow the ground (forests, town centres…).
const MORPH_VTABLES: [u32; 2] = [0x009A_2E34, 0x009A_2BFC];

#[derive(Clone, Copy, Debug, Default, serde::Serialize)]
pub struct Camera {
    pub eye: [f32; 3],
    pub focus: [f32; 3],
    /// Horizontal field of view, radians. The game's projection is fixed at 4:3.
    pub fov: f32,
    pub near: f32,
}

/// The game's time of day, as its sky uses it.
#[derive(Clone, Copy, Debug, PartialEq, serde::Serialize)]
pub struct Sky {
    /// Hour of the day, 0 to 24.
    pub hour: f32,
    /// Hours from midnight, before it or after: the night lasts until `night`, dusk
    /// (or dawn) is from `dusk_start` until `dusk_end`, and it is full day from `day`.
    pub night: f32,
    pub dusk_start: f32,
    pub dusk_end: f32,
    pub day: f32,
    /// How much of the moon is lit, 0 to 1.
    pub moon: f32,
    /// The hue of the game's sky and of its light now, against theirs by day (each
    /// as bright as white): reddened at sunset, for one.
    pub sky_tint: [f32; 3],
    pub light_tint: [f32; 3],
}

impl Default for Sky {
    /// Noon, with the times the game starts from.
    fn default() -> Self {
        Self { hour: 12.0, night: 3.5, dusk_start: 7.5, dusk_end: 8.0, day: 8.5, moon: 1.0, sky_tint: [1.0; 3], light_tint: [1.0; 3] }
    }
}

/// The hue of an RGB colour against another's, in linear light, scaled to be as
/// bright as white. White when either is black.
fn tint(colour: u32, against: u32) -> [f32; 3] {
    let linear = |c: u32, shift: u32| ((c >> shift & 0xFF) as f32 / 255.0).powf(2.2);
    let mut t = [0.0; 3];
    for (i, shift) in [16, 8, 0].into_iter().enumerate() {
        let base = linear(against, shift);
        t[i] = if base > 0.0 { linear(colour, shift) / base } else { 0.0 };
    }
    let luminance = 0.2126 * t[0] + 0.7152 * t[1] + 0.0722 * t[2];
    if colour & 0xFF_FFFF == 0 || luminance <= 0.0 {
        return [1.0; 3];
    }
    t.map(|c| c / luminance)
}

impl Sky {
    /// `LH3DSky::Time2SkyType`: 0 by day, 1 at dusk and dawn, 2 at night, and between
    /// them on the way from one to the next.
    pub fn darkness(&self) -> f32 {
        let t = if self.hour > 12.0 { 24.0 - self.hour } else { self.hour };
        if t < self.night {
            2.0
        } else if t < self.dusk_start {
            2.0 - (t - self.night) / (self.dusk_start - self.night)
        } else if t < self.dusk_end {
            1.0
        } else if t < self.day {
            1.0 - (t - self.dusk_end) / (self.day - self.dusk_end)
        } else {
            0.0
        }
    }
}

#[derive(Clone, Debug, serde::Serialize)]
pub struct Entity {
    /// Guest address of the `Object` (stable while it lives).
    pub id: u32,
    pub serial: u32,
    /// Index into `AllMeshes.g3d`, or -1 if the mesh is not one of the pack's.
    pub mesh: i32,
    /// Guest address of the object's `LH3DMesh`.
    pub mesh_ptr: u32,
    /// `p' = m[0..3]*x + m[3..6]*y + m[6..9]*z + m[9..12]` (game space).
    pub matrix: [f32; 12],
    pub object_type: u32,
    /// Draped over the terrain (see [`MORPH_VTABLES`]).
    pub morph: bool,
    /// How far to lower the object, as a (negative) fraction of its mesh's height.
    pub sink: f32,
    /// Drawn as a posed mesh in [`Snapshot::posed`] instead.
    pub posed: bool,
    /// How much of its height is drawn, from the ground up: a building being built
    /// and its scaffolding are cut off at the top. 1 for everything else.
    pub cut: f32,
    /// The colour (ARGB) it is drawn in instead of its mesh's, if any.
    pub colour: Option<u32>,
}

/// A patch of mist lying on the land, as a level script's `CREATE_MIST` puts down.
#[derive(Clone, Debug, PartialEq, serde::Serialize)]
pub struct Mist {
    /// Guest address of the `Mist` (stable while it lives).
    pub id: u32,
    /// Its middle, on the ground (game space).
    pub position: [f32; 3],
    /// How far it reaches along the ground, in metres.
    pub radius: f32,
    /// How tall it is, as a multiple of what a patch that wide usually is.
    pub height: f32,
    /// Red, green, blue and opacity, 0 to 1.
    pub color: [f32; 4],
}

#[derive(Clone, Debug, Default, serde::Serialize)]
pub struct Snapshot {
    pub virtual_s: f64,
    pub frame: u64,
    pub land: String,
    pub camera: Camera,
    pub sky: Sky,
    pub entities: Vec<Entity>,
    pub mists: Vec<Mist>,
    /// The player's hand, when the game draws it.
    pub hand: Option<crate::skin::Posed>,
    /// Where the game put that hand, when it put it under the mouse.
    pub hand_place: Option<crate::hand::Place>,
    /// Animated objects in their pose this frame, by entity id.
    pub posed: Vec<crate::skin::Posed>,
    /// What the game shows on top of the picture.
    pub hud: crate::hud::Hud,
    /// The camera as the game's own camera code wanted it and as it was driven from
    /// outside, while that is on (see [`crate::camera`]).
    pub link: Option<crate::camera::Link>,
    /// The last time the game put the cursor somewhere itself, if it has.
    pub cursor_set: Option<crate::session::CursorSet>,
}

/// State that only needs reading once per loaded level.
#[derive(Default)]
pub struct Reader {
    /// Mesh pointer → mesh index (the pack's, then any resolved by signature; -1 for
    /// meshes we could not identify, so each is only tried once).
    mesh_index: HashMap<u32, i32>,
    /// [`bw1_formats::l3d::Mesh::signature`] → mesh index, for meshes the game loads
    /// from their own files (temple, creatures, intro family).
    pub signatures: HashMap<String, i32>,
    /// A building's mesh → its scaffolding's, shown while it is built.
    pub scaffolds: HashMap<i32, i32>,
    /// The meshes of the intro family's eyes.
    pub eye_meshes: std::collections::HashSet<i32>,
    /// The 3D objects of their eyes, found for this family (its 3D objects).
    eyes: Vec<u32>,
    eyes_for: Vec<u32>,
    info_cache: HashMap<u32, (u32, String)>,
    pub names: HashMap<u32, String>,
    /// The hand's mesh in its bones' spaces.
    hand: Option<crate::skin::Skin>,
    animator: crate::anim::Animator,
    /// The good and evil advisors' meshes in their bones' spaces.
    advisor_skins: [Option<crate::skin::Skin>; 2],
    /// Snapshots taken of the objects all round the camera (see [`Self::around`]), and
    /// those out of the game's view as they were when last read.
    wide_count: u32,
    unseen: (Vec<Entity>, Vec<crate::skin::Posed>),
}

impl Reader {
    pub fn camera(dd: &mut Drydock) -> Result<Camera> {
        let b = dd.read(CAMERA, 0x1C)?;
        let f = |i: usize| f32::from_le_bytes(b[i * 4..i * 4 + 4].try_into().unwrap());
        let near = f32::from_le_bytes(dd.read(CAMERA_NEAR, 4)?[..4].try_into().unwrap());
        Ok(Camera { eye: [f(0), f(1), f(2)], focus: [f(3), f(4), f(5)], fov: f(6), near })
    }

    pub fn sky(dd: &mut Drydock) -> Result<Sky> {
        let f = |b: &[u8], i: usize| f32::from_le_bytes(b[i * 4..i * 4 + 4].try_into().unwrap());
        let hour = f(&dd.read(VISUAL_TIME, 4)?, 0);
        let times = dd.read(SKY_TIMES, 16)?;
        let phase = f(&dd.read(MOON_PHASE, 4)?, 0);
        let (day, dusk_end, dusk_start, night) = (f(&times, 0), f(&times, 1), f(&times, 2), f(&times, 3));
        // Before the game has set its times they are all zero.
        let set = 0.0 <= night && night < dusk_start && dusk_start <= dusk_end && dusk_end < day && day <= 12.0;
        let colour = |dd: &mut Drydock, at| dd.read(at, 4).map(|b| u32::from_le_bytes(b[..4].try_into().unwrap()));
        let sky_tint = tint(colour(dd, SKY_COLOUR)?, DAY_SKY_COLOUR);
        let light_tint = tint(colour(dd, LIGHT_COLOUR)?, DAY_LIGHT_COLOUR);
        let sky = Sky { hour: hour.rem_euclid(24.0), night, dusk_start, dusk_end, day, moon: Self::moon_lit(phase), sky_tint, light_tint };
        Ok(if set && hour.is_finite() { sky } else { Sky { moon: sky.moon, ..Sky::default() } })
    }

    /// Every mist on the land. Unlike the draw list this is not only what is in view.
    pub fn mists(dd: &mut Drydock) -> Result<Vec<Mist>> {
        let game = dd.read_u32(GAME)?;
        if game == 0 {
            return Ok(Vec::new());
        }
        let mut things = Vec::new();
        let mut next = dd.read_u32(game + GAME_MISTS)?;
        while next != 0 && things.len() < MIST_MAX {
            let b = dd.read(next, MIST_SIZE)?;
            let word = |at: u32| u32::from_le_bytes(b[at as usize..at as usize + 4].try_into().unwrap());
            if b[THING_GONE as usize] & 1 == 0 && word(MIST_3D) != 0 {
                things.push((next, word(MIST_3D), word(MIST_COLOR)));
            }
            next = word(MIST_NEXT);
        }
        let mem = Gather::read(dd, things.iter().map(|&(_, g, _)| (g, MIST_3D_SIZE)))?;
        let mut out = Vec::with_capacity(things.len());
        for (id, g, color) in things {
            let float = |at: u32| mem.u32(g + at).map(f32::from_bits);
            let (Some(flags), Some(scale), Some(height), Some(alpha), Some(at)) = (
                mem.u32(g + MIST_3D_FLAGS),
                float(MIST_3D_SCALE),
                float(MIST_3D_HEIGHT),
                mem.u32(g + MIST_3D_ALPHA),
                mem.bytes(g + G3D_MATRIX as u32 + 36, 12),
            ) else {
                continue;
            };
            let position: [f32; 3] = std::array::from_fn(|i| f32::from_le_bytes(at[i * 4..i * 4 + 4].try_into().unwrap()));
            if !(scale.is_finite() && scale > 0.0) || position.iter().any(|p| !p.is_finite()) {
                continue;
            }
            out.push(Mist {
                id,
                position,
                radius: MIST_RADIUS_M * scale,
                height: if flags & 2 != 0 && height.is_finite() { height } else { 1.0 },
                color: mist_color(color, alpha),
            });
        }
        Ok(out)
    }

    /// `GScript::GetMoonPercentage`.
    fn moon_lit(phase: f32) -> f32 {
        use std::f32::consts::PI;
        if !phase.is_finite() {
            return 1.0;
        }
        (if phase < PI { 1.0 - phase / PI } else { (phase - PI) / PI }).clamp(0.0, 1.0)
    }

    pub fn in_game(dd: &mut Drydock) -> Result<bool> {
        Ok(dd.read_u32(GAME)? != 0 && dd.read_u32(MESH_PACK)? != 0)
    }

    pub fn land_filename(dd: &mut Drydock) -> Result<String> {
        let b = dd.read(LAND_FILENAME, 260)?;
        let end = b.iter().position(|&c| c == 0).unwrap_or(b.len());
        Ok(String::from_utf8_lossy(&b[..end]).into_owned())
    }

    fn load_mesh_pack(&mut self, dd: &mut Drydock) -> Result<()> {
        let pack = dd.read_u32(MESH_PACK)?;
        if pack == 0 {
            return Ok(());
        }
        let b = dd.read(pack, 4 + 4 * MESH_PACK_MAX)?;
        let count = (i32::from_le_bytes(b[..4].try_into().unwrap()).max(0) as usize).min(MESH_PACK_MAX);
        self.mesh_index.clear();
        for i in 0..count {
            let p = u32::from_le_bytes(b[4 + i * 4..8 + i * 4].try_into().unwrap());
            if p != 0 {
                self.mesh_index.entry(p).or_insert(i as i32);
            }
        }
        Ok(())
    }

    /// The objects in the map squares a camera could have in view before the game
    /// draws again: those near it, and those within [`WIDE_MARGIN`] of what it sees.
    /// The game's own draw list has only what its last frame had in view, which is
    /// too little for a camera that moves between the game's frames.
    /// Returns those in the squares the game's view touches, then the rest.
    fn around(dd: &mut Drydock, camera: &Camera) -> Result<(Vec<u32>, Vec<u32>)> {
        let reach = f32::from_bits(dd.read_u32(DRAW_DISTANCE)?);
        let grid = words(&dd.read(CELL_OBJECTS, CELLS * CELLS * 4)?);
        let forward = crate::normalize(crate::sub(camera.focus, camera.eye));
        // Half the view across its diagonal (the projection is 4:3).
        let half_view = ((camera.fov * 0.5).tan() * (1.0f32 + 0.75 * 0.75).sqrt()).atan();
        let mut lists = Vec::new();
        for (i, &list) in grid.iter().enumerate() {
            if list == 0 {
                continue;
            }
            let centre = [((i / CELLS) as f32 + 0.5) * CELL_SIZE, camera.focus[1], ((i % CELLS) as f32 + 0.5) * CELL_SIZE];
            let to = crate::sub(centre, camera.eye);
            let flat = to[0].hypot(to[2]);
            if flat > reach {
                continue;
            }
            let distance = crate::dot(to, to).sqrt().max(1.0);
            let angle = (crate::dot(to, forward) / distance).clamp(-1.0, 1.0).acos();
            // The square as a ball round its middle.
            let size = (CELL_SIZE * 0.71 / distance).min(1.0).asin();
            if flat < WIDE_NEAR || angle < half_view + WIDE_MARGIN.to_radians() + size {
                lists.push((list, angle < half_view + size));
            }
        }
        let heads = Gather::read(dd, lists.iter().map(|&(l, _)| (l, 12)))?;
        let arrays: Vec<(u32, usize, bool)> = lists
            .iter()
            .filter_map(|&(l, seen)| Some((heads.u32(l + 8)?, (heads.u32(l)? as usize).min(DRAW_OBJECT_MAX), seen)))
            .filter(|&(at, n, _)| at != 0 && n != 0)
            .collect();
        let mem = Gather::read(dd, arrays.iter().map(|&(at, n, _)| (at, n * 4)))?;
        let (mut seen, mut unseen) = (Vec::new(), Vec::new());
        for (at, n, in_view) in arrays {
            if let Some(b) = mem.bytes(at, n * 4) {
                (if in_view { &mut seen } else { &mut unseen }).extend(words(b).into_iter().filter(|p| *p != 0));
            }
        }
        let loose = words(&dd.read(LOOSE_OBJECTS, 12)?);
        if loose[0] != 0 && loose[2] != 0 {
            seen.extend(words(&dd.read(loose[2], (loose[0] as usize).min(DRAW_OBJECT_MAX) * 4)?).into_iter().filter(|p| *p != 0));
        }
        seen.truncate(DRAW_OBJECT_MAX);
        unseen.truncate(DRAW_OBJECT_MAX - seen.len());
        Ok((seen, unseen))
    }

    /// The objects to draw. With `wide`, the camera the frame was drawn with, they
    /// are all that a camera moving on from there may see (see [`Self::around`])
    /// instead of only what the game had in view.
    pub fn entities(&mut self, dd: &mut Drydock, wide: Option<&Camera>) -> Result<(Vec<Entity>, Vec<crate::skin::Posed>)> {
        if self.mesh_index.is_empty() {
            self.load_mesh_pack(dd)?;
        }
        let count = (dd.read_u32(DRAW_OBJECT_COUNT)? as usize).min(DRAW_OBJECT_MAX);
        let mut objects = Vec::new();
        // With `wide`: the objects out of the game's view, if they are read this time.
        let mut unseen: Option<std::collections::HashSet<u32>> = None;
        if let Some(camera) = wide {
            let (seen, rest) = Self::around(dd, camera)?;
            objects = seen;
            self.wide_count = self.wide_count.wrapping_add(1);
            if self.wide_count % WIDE_EVERY == 1 {
                objects.extend(&rest);
                unseen = Some(rest.into_iter().collect());
            }
        } else if count != 0 {
            let ptrs = words(&dd.read(DRAW_OBJECTS, count * 4)?);
            let active = words(&dd.read(DRAW_OBJECT_ACTIVE, count * 4)?);
            objects.extend(ptrs.iter().zip(&active).filter(|(p, a)| **p != 0 && **a != 0).map(|(p, _)| *p));
        }
        // What the hand holds is drawn off the map, so it is not in the list.
        if let Some(held) = crate::hand::held(dd)? {
            if !objects.contains(&held) {
                objects.push(held);
            }
        }
        // Others the game draws its own way, so they are not in the list either:
        // the intro's family (marked not to draw, which their own list overrides) and
        // the sharks.
        let mut forced = Vec::new();
        let mut node = dd.read_u32(SPECIAL_NODES)?;
        for _ in 0..LIST_MAX {
            if node == 0 {
                break;
            }
            let n = words(&dd.read(node, SPECIAL_NODE_SIZE)?);
            let (g3d, owner) = (n[SPECIAL_NODE_3D / 4], n[SPECIAL_NODE_OWNER / 4]);
            if owner != 0 && !objects.contains(&owner) {
                objects.push(owner);
            }
            forced.push(g3d);
            node = n[SPECIAL_NODE_NEXT / 4];
        }
        let game = dd.read_u32(GAME)?;
        let mut node = if game == 0 { 0 } else { dd.read_u32(game + GAME_WHALES)? };
        for _ in 0..LIST_MAX {
            if node == 0 {
                break;
            }
            let n = words(&dd.read(node, 8)?);
            if n[1] != 0 && !objects.contains(&n[1]) {
                objects.push(n[1]);
            }
            node = n[0];
        }
        // The family's eyes are 3D objects of their own too, kept on their heads.
        if forced != self.eyes_for {
            self.eyes = if forced.is_empty() { Vec::new() } else { self.find_eyes(dd)? };
            self.eyes_for = forced.clone();
        }
        // The god's hand in the intro is a 3D object of its own, with no game object.
        let intro_hand = dd.read_u32(INTRO_HAND)?;
        if objects.is_empty() && intro_hand == 0 {
            return Ok((Vec::new(), Vec::new()));
        }

        let obj_mem = Gather::read(dd, objects.iter().map(|&p| (p, OBJ_SIZE)))?;
        if wide.is_some() {
            // The draw list leaves these out itself.
            objects.retain(|&o| obj_mem.bytes(o + OBJ_GONE as u32, 1).is_some_and(|b| b[0] & 1 == 0));
        }
        let mut g3d_ptrs = Vec::with_capacity(objects.len());
        for &o in &objects {
            g3d_ptrs.push(obj_mem.u32(o + OBJ_3D as u32).unwrap_or(0));
        }
        // Further pieces some classes draw besides their own 3D object.
        let mut pieces: Vec<(u32, u32)> = objects.iter().copied().zip(g3d_ptrs.iter().copied()).collect();
        for &o in &objects {
            if obj_mem.u32(o) == Some(TOTEM_STATUE_VTABLE) {
                let base = dd.read_u32(o + TOTEM_STATUE_BASE)?;
                pieces.push((o, base));
                g3d_ptrs.push(base);
            }
        }
        if intro_hand != 0 {
            pieces.push((intro_hand, intro_hand));
            g3d_ptrs.push(intro_hand);
        }
        for &eye in &self.eyes {
            pieces.push((eye, eye));
            g3d_ptrs.push(eye);
        }
        let g3d_mem = Gather::read(dd, g3d_ptrs.iter().filter(|p| **p != 0).map(|&p| (p, G3D_SIZE)))?;

        // Object infos are static tables: read new ones only.
        let new_infos: Vec<u32> = objects
            .iter()
            .filter_map(|&o| obj_mem.u32(o + OBJ_INFO as u32))
            .filter(|i| *i != 0 && !self.info_cache.contains_key(i))
            .collect();
        if !new_infos.is_empty() {
            let info_mem = Gather::read(dd, new_infos.iter().map(|&p| (p, INFO_NAME + 0x30)))?;
            for i in new_infos {
                let ty = info_mem.u32(i + INFO_TYPE as u32).unwrap_or(u32::MAX);
                let name = info_mem
                    .bytes(i + INFO_NAME as u32, 0x30)
                    .map(|b| String::from_utf8_lossy(&b[..b.iter().position(|&c| c == 0).unwrap_or(b.len())]).into_owned())
                    .unwrap_or_default();
                self.info_cache.insert(i, (ty, name));
            }
        }

        let fields = self.fields(dd, &objects, &obj_mem)?;
        let flags = Self::flags(dd, &objects, &obj_mem)?;

        let mut out = Vec::with_capacity(pieces.len());
        let mut posed = Vec::new();
        for &(o, g) in &pieces {
            if g == 0 {
                continue;
            }
            let sink = match fields.get(&o) {
                Some(None) => continue,
                Some(&Some(sink)) => sink,
                None => 0.0,
            };
            let Some(flags2) = g3d_mem.u32(g + G3D_FLAGS2 as u32) else { continue };
            if (flags2 >> 4) & 1 != 0 && !forced.contains(&g) {
                continue; // DontDraw
            }
            let Some(mb) = g3d_mem.bytes(g + G3D_MATRIX as u32, 48) else { continue };
            let scale = match flags.get(&o) {
                Some(None) => continue,
                Some(&Some(scale)) => scale,
                None => 1.0,
            };
            let mut matrix = [0f32; 12];
            for (k, m) in matrix.iter_mut().enumerate() {
                *m = f32::from_le_bytes(mb[k * 4..k * 4 + 4].try_into().unwrap());
            }
            // The first nine are the axes; the rest is the position.
            matrix[..9].iter_mut().for_each(|m| *m *= scale);
            let morph = g3d_mem.u32(g).is_some_and(|v| MORPH_VTABLES.contains(&v));
            let mesh_ptr = g3d_mem.u32(g + G3D_MESH as u32).unwrap_or(0);
            let mesh = match self.mesh_index.get(&mesh_ptr) {
                Some(&m) => m,
                None => self.identify(dd, mesh_ptr),
            };
            let info = obj_mem.u32(o + OBJ_INFO as u32).unwrap_or(0);
            let (object_type, name) = self.info_cache.get(&info).cloned().unwrap_or((u32::MAX, String::new()));
            self.names.entry(object_type).or_insert(name);
            let mut is_posed = false;
            if g3d_mem.u32(g) == Some(crate::anim::ANIMATED_VTABLE) {
                let anim = g3d_mem.u32(g + crate::anim::G3D_ANIM).unwrap_or(0);
                let time = g3d_mem.u32(g + crate::anim::G3D_ANIM_TIME).unwrap_or(0) as i32;
                if let Some(mut p) = self.animator.pose(dd, mesh_ptr, mesh, anim, time, &matrix)? {
                    p.id = o;
                    posed.push(p);
                    is_posed = true;
                }
            }
            // The eyes are coloured to suit the face they are on.
            let colour = if self.eyes.contains(&g) { g3d_mem.u32(g + G3D_COLOUR as u32) } else { None };
            // A building being built rises to its height built, in its scaffolding
            // (`MultiMapFixed::DrawBuilding`).
            let mut cut = 1.0;
            if let Some(&scaffold) = self.scaffolds.get(&mesh) {
                let built = obj_mem.u32(o + OBJ_BUILT as u32).map_or(1.0, f32::from_bits);
                if (0.0..1.0).contains(&built) {
                    cut = built;
                    let shown = (1.0 - built) / (1.0 - SCAFFOLD_FROM);
                    // Its own id: objects are 4-aligned, so this is no other's.
                    out.push(Entity { id: o | 1, serial: 0, mesh: scaffold, mesh_ptr: 0, matrix, object_type, morph: false, sink, posed: false, cut: shown.min(1.0), colour: None });
                }
            }
            out.push(Entity { id: o, serial: obj_mem.u32(o + OBJ_SERIAL as u32).unwrap_or(0), mesh, mesh_ptr, matrix, object_type, morph, sink, posed: is_posed, cut, colour });
        }
        self.advisors(dd, &mut posed)?;
        if wide.is_some() {
            if let Some(unseen) = unseen {
                // A scaffolding's id is its building's with the lowest bit set.
                self.unseen = (
                    out.iter().filter(|e| unseen.contains(&(e.id & !1))).cloned().collect(),
                    posed.iter().filter(|p| unseen.contains(&p.id)).cloned().collect(),
                );
            } else {
                // As they were when last read, but for those that have come into view.
                let have: std::collections::HashSet<u32> = out.iter().map(|e| e.id).collect();
                out.extend(self.unseen.0.iter().filter(|e| !have.contains(&e.id)).cloned());
                posed.extend(self.unseen.1.iter().filter(|p| !have.contains(&p.id)).cloned());
            }
        }
        Ok((out, posed))
    }

    /// The good and evil advisors, while they are on screen.
    fn advisors(&mut self, dd: &mut Drydock, posed: &mut Vec<crate::skin::Posed>) -> Result<()> {
        let host = dd.read_u32(ADVISORS)?;
        if host == 0 {
            return Ok(());
        }
        let h = words(&dd.read(host, ADVISORS_SIZE)?);
        for (k, (advisor, state)) in [(h[1], h[3]), (h[2], h[4])].into_iter().enumerate() {
            if advisor == 0 || state == 0 {
                continue;
            }
            let complex = dd.read_u32(advisor + ADVISOR_3D)?;
            let mut skin = self.advisor_skins[k].take();
            let p = crate::hand::pose_complex(dd, complex, &mut skin, |dd, ptr| match self.mesh_index.get(&ptr) {
                Some(&m) => m,
                None => self.identify(dd, ptr),
            })?;
            self.advisor_skins[k] = skin;
            if let Some(mut p) = p {
                p.id = complex;
                posed.push(p);
            }
        }
        Ok(())
    }

    /// The player's hand, posed as the game draws it now.
    pub fn hand(&mut self, dd: &mut Drydock) -> Result<Option<crate::skin::Posed>> {
        if self.mesh_index.is_empty() {
            self.load_mesh_pack(dd)?;
        }
        let mut skin = self.hand.take();
        let hand = crate::hand::read(dd, &mut skin, |dd, ptr| match self.mesh_index.get(&ptr) {
            Some(&m) => m,
            None => self.identify(dd, ptr),
        });
        self.hand = skin;
        hand
    }

    /// For each drawn desire flag: `None` if it is not up, else its size while it grows.
    fn flags(dd: &mut Drydock, objects: &[u32], obj_mem: &Gather) -> Result<HashMap<u32, Option<f32>>> {
        let flags: Vec<u32> = objects.iter().copied().filter(|&o| obj_mem.u32(o) == Some(FLAG_VTABLE)).collect();
        let mem = Gather::read(dd, flags.iter().map(|&p| (p, FLAG_SIZE)))?;
        let mut pits: HashMap<u32, bool> = HashMap::new();
        let mut thresholds: HashMap<u32, f32> = HashMap::new();
        let mut out = HashMap::new();
        for f in flags {
            let (Some(desire), Some(town), Some(level)) =
                (mem.u32(f + FLAG_DESIRE), mem.u32(f + FLAG_TOWN), mem.u32(f + FLAG_LEVEL).map(f32::from_bits))
            else {
                continue;
            };
            let has_pit = match pits.get(&town) {
                Some(&v) => v,
                None => {
                    let pit = if town == 0 { 0 } else { dd.read_u32(town + TOWN_STORAGE_PIT)? };
                    let v = pit != 0 && dd.read(pit + THING_GONE, 1)?.first().is_some_and(|b| b & 1 == 0);
                    pits.insert(town, v);
                    v
                }
            };
            let threshold = match thresholds.get(&desire) {
                Some(&v) => v,
                None => {
                    let v = f32::from_bits(dd.read_u32(DESIRE_INFO + desire * DESIRE_INFO_SIZE + DESIRE_INFO_THRESHOLD)?);
                    thresholds.insert(desire, v);
                    v
                }
            };
            let full = (1.0 - threshold) * 0.2;
            let scale = if level < full { (level - threshold) / (full - threshold) } else { 1.0 };
            out.insert(f, (has_pit && level >= threshold).then_some(scale));
        }
        Ok(out)
    }

    /// For each drawn field: `None` if its crop is not shown, else how far it is sunk.
    fn fields(&mut self, dd: &mut Drydock, objects: &[u32], obj_mem: &Gather) -> Result<HashMap<u32, Option<f32>>> {
        let fields: Vec<u32> = objects.iter().copied().filter(|&o| obj_mem.u32(o) == Some(FIELD_VTABLE)).collect();
        let mut out = HashMap::new();
        if fields.is_empty() {
            return Ok(out);
        }
        let min_growth = dd.read_u32(FIELD_MIN_GROWTH)? as f32;
        let mem = Gather::read(dd, fields.iter().map(|&p| (p, FIELD_SIZE)))?;
        let float = |m: &Gather, a: u32| m.u32(a).map(f32::from_bits);
        let infos = fields.iter().filter_map(|&f| mem.u32(f + FIELD_INFO)).filter(|&i| i != 0);
        let info_mem = Gather::read(dd, infos.map(|i| (i + FIELD_INFO_FOOD, 4)))?;
        for f in fields {
            let (Some(food), Some(growth), Some(sink), Some(info)) = (
                float(&mem, f + FIELD_FOOD),
                float(&mem, f + FIELD_GROWTH),
                float(&mem, f + FIELD_SINK),
                mem.u32(f + FIELD_INFO),
            ) else {
                continue;
            };
            let Some(full) = float(&info_mem, info + FIELD_INFO_FOOD) else { continue };
            let shown = food >= full * 0.25 && growth >= min_growth;
            out.insert(f, shown.then(|| sink.clamp(FIELD_MAX_SINK, 0.0)));
        }
        Ok(out)
    }

    /// Forget per-level caches (call when the land changes).
    /// Parse a mesh that is not in the pack from game memory and look it up by its
    /// signature. The result is cached per pointer.
    /// The 3D objects showing any of [`Self::eye_meshes`], from the list of all.
    fn find_eyes(&mut self, dd: &mut Drydock) -> Result<Vec<u32>> {
        let mut found = Vec::new();
        if self.eye_meshes.is_empty() {
            return Ok(found);
        }
        let mut g = dd.read_u32(ALL_3D)?;
        for _ in 0..ALL_3D_MAX {
            if g == 0 {
                break;
            }
            let mesh_ptr = dd.read_u32(g + G3D_MESH as u32)?;
            let mesh = match self.mesh_index.get(&mesh_ptr) {
                Some(&m) => m,
                None => self.identify(dd, mesh_ptr),
            };
            if self.eye_meshes.contains(&mesh) {
                found.push(g);
            }
            g = dd.read_u32(g + G3D_NEXT)?;
        }
        Ok(found)
    }

    fn identify(&mut self, dd: &mut Drydock, ptr: u32) -> i32 {
        let mut found = -1;
        if ptr != 0 && !self.signatures.is_empty() {
            for len in [64 << 10, 256 << 10, 1 << 20] {
                let Ok(data) = dd.read(ptr, len) else { continue };
                if let Ok(m) = bw1_formats::l3d::Mesh::parse_at(&data, ptr) {
                    found = self.signatures.get(&m.signature()).copied().unwrap_or(-1);
                    break;
                }
            }
        }
        self.mesh_index.insert(ptr, found);
        found
    }

    pub fn reset(&mut self) {
        self.mesh_index.clear();
        self.hand = None;
        self.advisor_skins = Default::default();
        self.animator.reset();
        self.unseen = Default::default();
    }
}

/// A mist's 0xAARRGGBB colour with the opacity it is drawn at now.
fn mist_color(argb: u32, alpha: u32) -> [f32; 4] {
    let [_, r, g, b] = argb.to_be_bytes().map(|c| c as f32 / 255.0);
    [r, g, b, alpha.min(255) as f32 / 255.0]
}

fn words(b: &[u8]) -> Vec<u32> {
    b.chunks_exact(4).map(|c| u32::from_le_bytes(c.try_into().unwrap())).collect()
}

/// Reads many small scattered structs with few protocol round trips by merging
/// nearby ranges into chunks of at most 1 MiB.
struct Gather {
    chunks: Vec<(u32, Vec<u8>)>,
}

impl Gather {
    const MAX_GAP: u32 = 1024;
    const MAX_CHUNK: u32 = 1024 * 1024;

    fn read(dd: &mut Drydock, ranges: impl Iterator<Item = (u32, usize)>) -> Result<Self> {
        let mut rs: Vec<(u32, u32)> = ranges.map(|(a, l)| (a, a.saturating_add(l as u32))).collect();
        rs.sort_unstable();
        let mut merged: Vec<(u32, u32)> = Vec::new();
        for (s, e) in rs {
            if let Some(last) = merged.last_mut() {
                if s <= last.1.saturating_add(Self::MAX_GAP) && e - last.0 <= Self::MAX_CHUNK {
                    last.1 = last.1.max(e);
                    continue;
                }
            }
            merged.push((s, e));
        }
        let mut chunks = Vec::with_capacity(merged.len());
        for (s, e) in merged {
            if let Ok(b) = dd.read(s, (e - s) as usize) {
                chunks.push((s, b));
            }
        }
        Ok(Self { chunks })
    }

    fn bytes(&self, addr: u32, len: usize) -> Option<&[u8]> {
        let i = self.chunks.partition_point(|(s, _)| *s <= addr).checked_sub(1)?;
        let (s, b) = &self.chunks[i];
        let off = (addr - s) as usize;
        b.get(off..off + len)
    }

    fn u32(&self, addr: u32) -> Option<u32> {
        self.bytes(addr, 4).map(|b| u32::from_le_bytes(b.try_into().unwrap()))
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn darkness_follows_the_games_sky() {
        let at = |hour| Sky { hour, ..Sky::default() }.darkness();
        assert_eq!(at(12.0), 0.0);
        assert_eq!(at(0.0), 2.0);
        assert_eq!(at(23.0), 2.0);
        assert_eq!(at(7.75), 1.0);
        assert_eq!(at(16.25), 1.0);
        assert_eq!(at(5.5), 1.5);
        assert_eq!(at(8.25), 0.5);
        assert_eq!(at(15.75), 0.5);
    }

    #[test]
    fn mist_colour_takes_the_opacity_it_has_now() {
        // The grey most of Land 1's mists have, half faded out.
        assert_eq!(mist_color(0x8080_8080, 0x40), [128.0 / 255.0, 128.0 / 255.0, 128.0 / 255.0, 64.0 / 255.0]);
        assert_eq!(mist_color(0x535B_80A1, 0x53)[2], 161.0 / 255.0);
    }

    #[test]
    fn moon_is_full_at_zero_and_new_at_pi() {
        assert_eq!(Reader::moon_lit(0.0), 1.0);
        assert_eq!(Reader::moon_lit(std::f32::consts::PI), 0.0);
        assert!((Reader::moon_lit(1.5 * std::f32::consts::PI) - 0.5).abs() < 1e-6);
    }
}
