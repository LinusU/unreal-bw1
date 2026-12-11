//! C ABI used by the Unreal plugin (see `unreal/BW1/Source/BW1/Public/BW1Bridge.h`).
//!
//! All positions handed out are in Unreal space: centimetres, `(X, Y, Z) = (z, x, y)`
//! of the game's left-handed Y-up metres. That cyclic permutation keeps handedness,
//! so rotations carry over without mirroring.

use crate::runner::Runner;
use crate::session::Config;
use serde_json::json;
use std::ffi::{CStr, CString, c_char};
use std::sync::Mutex;

static LAST_ERROR: Mutex<Option<CString>> = Mutex::new(None);

fn set_error(e: impl std::fmt::Display) {
    *LAST_ERROR.lock().unwrap() = CString::new(e.to_string()).ok();
}

#[repr(C)]
#[derive(Default)]
pub struct Bw1Camera {
    pub eye: [f32; 3],
    pub focus: [f32; 3],
    /// Horizontal field of view in degrees (the game's projection is 4:3).
    pub fov_deg: f32,
    pub near_cm: f32,
}

#[repr(C)]
#[derive(Default, Clone, Copy)]
pub struct Bw1Entity {
    /// Guest address of the object: stable for its lifetime.
    pub id: u32,
    /// Index in `AllMeshes.g3d`, or -1.
    pub mesh: i32,
    pub object_type: u32,
    /// Bit 0: draped over the terrain.
    pub flags: u32,
    /// Lower the object by this (negative) fraction of its mesh's height.
    pub sink: f32,
    /// World-space images of the mesh's local Unreal X, Y and Z axes (scale
    /// included), and its origin in cm.
    pub axis_x: [f32; 3],
    pub axis_y: [f32; 3],
    pub axis_z: [f32; 3],
    pub origin: [f32; 3],
    /// How much of its height is drawn, from the bottom of its mesh up (1: all).
    pub cut: f32,
    /// The colour it is drawn in instead of its mesh's (sRGB), if alpha is not 0.
    pub colour: [f32; 4],
}

/// A patch of mist on the ground.
#[repr(C)]
#[derive(Default, Clone, Copy)]
pub struct Bw1Mist {
    pub id: u32,
    /// Its middle, in Unreal centimetres.
    pub origin: [f32; 3],
    pub radius_cm: f32,
    /// How tall it is, as a multiple of what a patch that wide usually is.
    pub height: f32,
    /// Red, green, blue and opacity, 0 to 1.
    pub color: [f32; 4],
}

/// A vertex of the hand, posed: in Unreal centimetres, world space.
#[repr(C)]
#[derive(Default, Clone, Copy)]
pub struct Bw1HandVertex {
    pub position: [f32; 3],
    pub normal: [f32; 3],
    pub uv: [f32; 2],
}

/// The game's time of day (see [`crate::game::Sky`]).
#[repr(C)]
#[derive(Default)]
pub struct Bw1Sky {
    /// Hour of the day, 0 to 24.
    pub hour: f32,
    /// Hours from midnight, on either side of it: night until, dusk from, dusk
    /// until, full day from.
    pub night: f32,
    pub dusk_start: f32,
    pub dusk_end: f32,
    pub day: f32,
    /// How much of the moon is lit, 0 to 1.
    pub moon: f32,
    /// The hue of the game's sky and of its light now, against theirs by day.
    pub sky_tint: [f32; 3],
    pub light_tint: [f32; 3],
}

#[repr(C)]
#[derive(Default)]
pub struct Bw1Status {
    pub frame: u64,
    pub virtual_s: f64,
    /// Guest seconds per wall second.
    pub speed: f64,
    pub entity_count: u32,
    pub in_game: u32,
    pub camera: Bw1Camera,
    pub sky: Bw1Sky,
    pub mist_count: u32,
    /// The player's hand: its mesh index (for its texture), how many vertices and
    /// indices [`bw1_hand_vertices`] and [`bw1_hand_indices`] give, none if the game
    /// draws no hand, and a number that changes only when its triangles do.
    pub hand_mesh: i32,
    pub hand_vertex_count: u32,
    pub hand_index_count: u32,
    pub hand_topology: u32,
    /// How many animated objects [`bw1_posed`] gives.
    pub posed_count: u32,
    /// Set once the game's camera can be driven (see [`bw1_camera_drive`]).
    pub linked: u32,
    pub link: Bw1CameraLink,
    /// Set when the game put the hand under its mouse (see [`crate::hand::Place`]):
    /// then `hand_at` is the point of the hand that is on the mouse's line of sight
    /// from the camera, `hand_mouse` where that mouse was (0 to 1 across and down the
    /// game's picture), and `hand_state` the state the hand is in. `hand_held` is
    /// the entity drawn in it, or 0.
    pub hand_placed: u32,
    pub hand_state: u32,
    pub hand_at: [f32; 3],
    pub hand_held: u32,
    pub hand_mouse: [f32; 2],
    /// How far straight up from that line of sight the hand is (Unreal
    /// centimetres): a hand that holds something is held up.
    pub hand_lift: f32,
    /// The game has put the cursor somewhere itself `cursor_sets` times since it was
    /// seen first (0: never), the last time at `cursor_at` (0 to 1 across and down
    /// its picture). See [`bw1_cursor_followed`].
    pub cursor_at: [f32; 2],
    pub cursor_sets: u64,
}

/// What the game's camera did in its last frame, once it can be driven (see
/// [`crate::camera::Link`]). Poses are in Unreal space.
#[repr(C)]
#[derive(Default)]
pub struct Bw1CameraLink {
    /// How many frames the game has set its camera in, and the last of them: the
    /// status is of that frame if its `frame` is the same.
    pub serial: u64,
    pub frame: u64,
    /// The camera that frame started from, and where the game's own camera code
    /// wanted it then.
    pub from_eye: [f32; 3],
    pub from_focus: [f32; 3],
    pub wanted_eye: [f32; 3],
    pub wanted_focus: [f32; 3],
    /// The camera is the player's to move: no script, flight or fight has it.
    pub drivable: u32,
    /// The sample (see [`bw1_camera_drive`]) the frame was drawn with, or 0 if it
    /// was drawn with the game's own camera.
    pub applied: u32,
    /// The camera moves the game allows the player (`CameraHelp::EnabledFeatures`):
    /// 1 pitch, 2 turn, 4 zoom, 8 drag the land, 0x20 the middle button.
    pub features: u32,
    /// What the hand is doing to the game's camera (`HandStatus`: 1 zooming, 2 the
    /// middle button is down, 3 it holds the land), and the buttons the camera sees
    /// held (1 left, 2 middle).
    pub hand: u32,
    pub buttons: u32,
    pub reserved: u32,
}

/// An animated object as the game poses it this frame (see [`bw1_posed`]).
#[repr(C)]
pub struct Bw1Posed {
    /// The entity it is: drawn this way instead (bit 1 of its flags).
    pub id: u32,
    /// Its mesh index (for its material), and a number that changes only when its
    /// triangles do.
    pub mesh: i32,
    pub topology: u32,
    pub vertex_count: u32,
    pub index_count: u32,
    /// Valid until the next [`bw1_poll`].
    pub vertices: *const Bw1HandVertex,
    pub indices: *const u32,
}

/// A subtitle line (see [`Bw1Hud`]).
#[repr(C)]
pub struct Bw1Line {
    /// UTF-16, NUL-terminated.
    pub text: [u16; 256],
    /// 0xAARRGGBB.
    pub color: u32,
    /// Height in pixels of the game's 800×600 screen.
    pub size: f32,
}

/// A help prompt: the tooltip by the hand, or "Continue" (see `hud.rs`).
#[repr(C)]
pub struct Bw1Prompt {
    pub text: [u16; 128],
    pub x: f32,
    pub y: f32,
    pub flags: u32,
    pub mode: u32,
    pub button: u32,
    pub mouse: u32,
    pub icon: u32,
    pub color: u32,
    pub tint: u32,
    pub left: u32,
}

/// A ring round a player's influence, in Unreal space (cm).
#[repr(C)]
pub struct Bw1Ring {
    pub centre: [f32; 3],
    pub radius: f32,
    /// 0xAARRGGBB.
    pub color: u32,
}

/// What the game shows over the picture, in its 800×600 screen.
#[repr(C)]
pub struct Bw1Hud {
    /// The cinematic bars, 0 to 1.
    pub bars: f32,
    pub text_box: [i32; 4],
    /// Newest (top) first.
    pub line_count: u32,
    pub lines: [Bw1Line; crate::hud::MAX_LINES],
    pub prompt_count: u32,
    pub prompts: [Bw1Prompt; crate::hud::MAX_PROMPTS],
    pub ring_count: u32,
    pub rings: [Bw1Ring; crate::hud::MAX_RINGS],
    /// Balls of fire, in Unreal space (cm).
    pub glow_count: u32,
    pub glows: [[f32; 3]; crate::hud::MAX_GLOWS],
}

fn utf16<const N: usize>(s: &str) -> [u16; N] {
    let mut out = [0u16; N];
    for (o, u) in out.iter_mut().take(N - 1).zip(s.encode_utf16()) {
        *o = u;
    }
    out
}

pub struct Handle {
    runner: Runner,
    entities: Vec<Bw1Entity>,
    mists: Vec<Bw1Mist>,
    hand_vertices: Vec<Bw1HandVertex>,
    hand_indices: Vec<u32>,
    /// Each posed object's id, mesh, topology and where its vertices and indices
    /// start in the two lists after it.
    posed: Vec<(u32, i32, u32, usize, usize)>,
    posed_vertices: Vec<Bw1HandVertex>,
    posed_indices: Vec<u32>,
    frame: Option<std::sync::Arc<crate::session::Frame>>,
    hud: crate::hud::Hud,
}

fn ue(v: [f32; 3], s: f32) -> [f32; 3] {
    [v[2] * s, v[0] * s, v[1] * s]
}

/// Start the game. `config_json` is a [`Config`] as JSON. Returns null on failure
/// (see [`bw1_last_error`]).
///
/// # Safety
/// `config_json` must be a valid NUL-terminated string.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn bw1_start(config_json: *const c_char) -> *mut Handle {
    let text = unsafe { CStr::from_ptr(config_json) }.to_string_lossy();
    match serde_json::from_str::<Config>(&text) {
        Ok(cfg) => Box::into_raw(Box::new(Handle {
            runner: Runner::start(cfg),
            entities: Vec::new(),
            mists: Vec::new(),
            hand_vertices: Vec::new(),
            hand_indices: Vec::new(),
            posed: Vec::new(),
            posed_vertices: Vec::new(),
            posed_indices: Vec::new(),
            frame: None,
            hud: Default::default(),
        })),
        Err(e) => {
            set_error(format!("bad config: {e}"));
            std::ptr::null_mut()
        }
    }
}

/// # Safety
/// `h` must come from [`bw1_start`] and not be used afterwards.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn bw1_stop(h: *mut Handle) {
    if !h.is_null() {
        drop(unsafe { Box::from_raw(h) });
    }
}

/// The last error (start failure or the bridge thread's fatal error), or null.
/// The pointer stays valid until the next call into this library.
#[unsafe(no_mangle)]
pub extern "C" fn bw1_last_error() -> *const c_char {
    LAST_ERROR.lock().unwrap().as_ref().map_or(std::ptr::null(), |s| s.as_ptr())
}

/// Copy the newest snapshot. Entities are then available through
/// [`bw1_entities`] until the next poll. Returns 0 if the bridge thread failed, 2
/// once the game has exited (by itself, e.g. from its Quit menu), else 1.
///
/// # Safety
/// `h` from [`bw1_start`]; `out` valid for writes.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn bw1_poll(h: *mut Handle, out: *mut Bw1Status) -> i32 {
    let h = unsafe { &mut *h };
    let out = unsafe { &mut *out };
    let sh = h.runner.shared();
    if let Some(e) = &sh.error {
        set_error(e);
        return 0;
    }
    out.speed = sh.speed;
    if let Some(ended) = sh.ended {
        if ended.is_none() {
            set_error(sh.error.as_deref().unwrap_or("the game halted"));
            return 0;
        }
        return 2;
    }
    let Some(snap) = sh.snapshot.clone() else {
        out.in_game = 0;
        return 1;
    };
    drop(sh);
    out.frame = snap.frame;
    out.virtual_s = snap.virtual_s;
    out.linked = snap.link.is_some() as u32;
    if let Some(l) = &snap.link {
        out.link = Bw1CameraLink {
            serial: l.serial,
            frame: l.frame,
            from_eye: ue(l.from.eye, 100.0),
            from_focus: ue(l.from.focus, 100.0),
            wanted_eye: ue(l.wanted.eye, 100.0),
            wanted_focus: ue(l.wanted.focus, 100.0),
            drivable: l.drivable as u32,
            applied: l.applied.unwrap_or(0),
            features: l.features,
            hand: l.hand,
            buttons: l.buttons,
            reserved: 0,
        };
    }
    out.in_game = (!snap.land.is_empty()) as u32;
    out.camera = Bw1Camera {
        eye: ue(snap.camera.eye, 100.0),
        focus: ue(snap.camera.focus, 100.0),
        fov_deg: snap.camera.fov.to_degrees(),
        near_cm: snap.camera.near * 100.0,
    };
    let sky = &snap.sky;
    out.sky = Bw1Sky {
        hour: sky.hour,
        night: sky.night,
        dusk_start: sky.dusk_start,
        dusk_end: sky.dusk_end,
        day: sky.day,
        moon: sky.moon,
        sky_tint: sky.sky_tint,
        light_tint: sky.light_tint,
    };
    h.entities.clear();
    for e in &snap.entities {
        let m = &e.matrix;
        // Game local axis images: c0 (x), c1 (y), c2 (z). Unreal local X is game z,
        // Y is game x, Z is game y.
        let c0 = [m[0], m[1], m[2]];
        let c1 = [m[3], m[4], m[5]];
        let c2 = [m[6], m[7], m[8]];
        h.entities.push(Bw1Entity {
            id: e.id,
            mesh: e.mesh,
            object_type: e.object_type,
            flags: e.morph as u32 | (e.posed as u32) << 1,
            sink: e.sink,
            axis_x: ue(c2, 1.0),
            axis_y: ue(c0, 1.0),
            axis_z: ue(c1, 1.0),
            origin: ue([m[9], m[10], m[11]], 100.0),
            cut: e.cut,
            colour: e.colour.map_or([0.0; 4], |c| {
                let [_, r, g, b] = c.to_be_bytes().map(|v| v as f32 / 255.0);
                [r, g, b, 1.0]
            }),
        });
    }
    out.entity_count = h.entities.len() as u32;
    h.mists.clear();
    h.mists.extend(snap.mists.iter().map(|m| Bw1Mist {
        id: m.id,
        origin: ue(m.position, 100.0),
        radius_cm: m.radius * 100.0,
        height: m.height,
        color: m.color,
    }));
    out.mist_count = h.mists.len() as u32;
    h.posed.clear();
    h.posed_vertices.clear();
    h.posed_indices.clear();
    for p in &snap.posed {
        let (v, i) = (h.posed_vertices.len(), h.posed_indices.len());
        hand_to_unreal(p, &mut h.posed_vertices, &mut h.posed_indices);
        h.posed.push((p.id, p.mesh, p.mesh_ptr, v, i));
    }
    out.posed_count = h.posed.len() as u32;
    h.hud = snap.hud.clone();
    h.hand_vertices.clear();
    h.hand_indices.clear();
    if let Some(hand) = &snap.hand {
        hand_to_unreal(hand, &mut h.hand_vertices, &mut h.hand_indices);
    }
    out.hand_mesh = snap.hand.as_ref().map_or(-1, |hand| hand.mesh);
    out.hand_vertex_count = h.hand_vertices.len() as u32;
    out.hand_index_count = h.hand_indices.len() as u32;
    out.hand_topology = snap.hand.as_ref().map_or(0, |hand| hand.mesh_ptr);
    out.cursor_sets = snap.cursor_set.map_or(0, |c| c.sets);
    if let Some(c) = &snap.cursor_set {
        let (w, hgt) = h.runner.shared().screen;
        out.cursor_at = [c.x as f32 / w.max(1) as f32, c.y as f32 / hgt.max(1) as f32];
    }
    out.hand_placed = snap.hand_place.is_some() as u32;
    if let Some(p) = &snap.hand_place {
        out.hand_state = p.state;
        out.hand_at = ue(p.at, 100.0);
        out.hand_held = p.held.unwrap_or(0);
        out.hand_mouse = p.mouse;
        out.hand_lift = p.lift * 100.0;
    }
    1
}

/// The hand in Unreal space, wound the way Unreal draws front faces.
fn hand_to_unreal(hand: &crate::skin::Posed, vertices: &mut Vec<Bw1HandVertex>, indices: &mut Vec<u32>) {
    vertices.extend(hand.positions.iter().zip(&hand.normals).zip(&hand.uvs).map(|((&p, &n), &uv)| Bw1HandVertex {
        position: ue(p, 100.0),
        normal: ue(n, 1.0),
        uv,
    }));
    // L3D winds its front faces clockwise and Unreal counter-clockwise (see
    // `mesh_export.rs`), unless the bones mirror the hand, which turns them over.
    for t in hand.indices.chunks_exact(3) {
        indices.extend(if hand.mirrored { [t[0], t[1], t[2]] } else { [t[0], t[2], t[1]] });
    }
}

/// The mists of the last poll: `mist_count` of them.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn bw1_mists(h: *mut Handle) -> *const Bw1Mist {
    unsafe { &*h }.mists.as_ptr()
}

/// The hand's vertices as of the last [`bw1_poll`]: `hand_vertex_count` of them.
///
/// # Safety
/// `h` from [`bw1_start`].
#[unsafe(no_mangle)]
pub unsafe extern "C" fn bw1_hand_vertices(h: *mut Handle) -> *const Bw1HandVertex {
    unsafe { &*h }.hand_vertices.as_ptr()
}

/// The hand's triangles as of the last [`bw1_poll`]: `hand_index_count` indices.
///
/// # Safety
/// `h` from [`bw1_start`].
#[unsafe(no_mangle)]
pub unsafe extern "C" fn bw1_hand_indices(h: *mut Handle) -> *const u32 {
    unsafe { &*h }.hand_indices.as_ptr()
}

/// What the game showed over its picture as of the last [`bw1_poll`].
///
/// # Safety
/// `h` from [`bw1_start`]; `out` valid for writes.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn bw1_hud(h: *mut Handle, out: *mut Bw1Hud) {
    let hud = &unsafe { &*h }.hud;
    let out = unsafe { &mut *out };
    out.bars = hud.bars;
    out.text_box = hud.text_box;
    out.line_count = hud.lines.len().min(crate::hud::MAX_LINES) as u32;
    for (o, l) in out.lines.iter_mut().zip(&hud.lines) {
        *o = Bw1Line { text: utf16(&l.text), color: l.color, size: l.size };
    }
    out.glow_count = hud.glows.len().min(crate::hud::MAX_GLOWS) as u32;
    for (o, g) in out.glows.iter_mut().zip(&hud.glows) {
        *o = ue(*g, 100.0);
    }
    out.ring_count = hud.rings.len().min(crate::hud::MAX_RINGS) as u32;
    for (o, r) in out.rings.iter_mut().zip(&hud.rings) {
        *o = Bw1Ring { centre: ue(r.centre, 100.0), radius: r.radius * 100.0, color: r.color };
    }
    out.prompt_count = hud.prompts.len().min(crate::hud::MAX_PROMPTS) as u32;
    for (o, p) in out.prompts.iter_mut().zip(&hud.prompts) {
        *o = Bw1Prompt {
            text: utf16(&p.text),
            x: p.x,
            y: p.y,
            flags: p.flags,
            mode: p.mode,
            button: p.button,
            mouse: p.mouse,
            icon: p.icon,
            color: p.color,
            tint: p.tint,
            left: p.left as u32,
        };
    }
}

/// The `i`th animated object of the last [`bw1_poll`]. Returns 0 past the end.
///
/// # Safety
/// `h` from [`bw1_start`]; `out` valid for writes.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn bw1_posed(h: *mut Handle, i: u32, out: *mut Bw1Posed) -> i32 {
    let h = unsafe { &*h };
    let Some(&(id, mesh, topology, v, ix)) = h.posed.get(i as usize) else { return 0 };
    let (v_end, i_end) = h.posed.get(i as usize + 1).map_or((h.posed_vertices.len(), h.posed_indices.len()), |n| (n.3, n.4));
    unsafe {
        *out = Bw1Posed {
            id,
            mesh,
            topology,
            vertex_count: (v_end - v) as u32,
            index_count: (i_end - ix) as u32,
            vertices: h.posed_vertices.as_ptr().add(v),
            indices: h.posed_indices.as_ptr().add(ix),
        };
    }
    1
}

/// Pointer to the entities copied by the last [`bw1_poll`].
///
/// # Safety
/// `h` from [`bw1_start`].
#[unsafe(no_mangle)]
pub unsafe extern "C" fn bw1_entities(h: *mut Handle) -> *const Bw1Entity {
    unsafe { &*h }.entities.as_ptr()
}

/// Turn capturing the game's own frames on or off (see [`bw1_frame`]).
///
/// # Safety
/// `h` from [`bw1_start`].
#[unsafe(no_mangle)]
pub unsafe extern "C" fn bw1_set_original(h: *mut Handle, on: i32) {
    unsafe { &*h }.runner.set_original(on != 0);
}

/// Stop the guest after its next frame (see [`bw1_held`]), or let it run again.
///
/// # Safety
/// `h` from [`bw1_start`].
#[unsafe(no_mangle)]
pub unsafe extern "C" fn bw1_set_hold(h: *mut Handle, on: i32) {
    unsafe { &*h }.runner.set_hold(on != 0);
}

/// 1 once the guest is stopped: [`bw1_poll`] and [`bw1_frame`] then give the same
/// guest frame.
///
/// # Safety
/// `h` from [`bw1_start`].
#[unsafe(no_mangle)]
pub unsafe extern "C" fn bw1_held(h: *mut Handle) -> i32 {
    unsafe { &*h }.runner.shared().held as i32
}

/// Save a Drydock checkpoint of the guest to `path` (UTF-8) before it runs any
/// further; asked while held, it is of the held frame. See [`bw1_checkpoint_state`].
///
/// # Safety
/// `h` from [`bw1_start`]; `path` a valid NUL-terminated string.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn bw1_checkpoint(h: *mut Handle, path: *const c_char) {
    let path = unsafe { CStr::from_ptr(path) }.to_string_lossy().into_owned();
    unsafe { &*h }.runner.checkpoint(path.into());
}

/// 1 while the checkpoint asked for last is being written, -1 if it could not be
/// (see [`bw1_last_error`]), else 0.
///
/// # Safety
/// `h` from [`bw1_start`].
#[unsafe(no_mangle)]
pub unsafe extern "C" fn bw1_checkpoint_state(h: *mut Handle) -> i32 {
    let sh = unsafe { &*h }.runner.shared();
    if sh.checkpoint_pending {
        1
    } else if let Some(e) = &sh.checkpoint_error {
        set_error(e);
        -1
    } else {
        0
    }
}

/// The game's newest own frame as tightly packed RGBA8, or null if there is none
/// yet. Writes its size and a serial that changes with every new frame. The pixels
/// stay valid until the next call.
///
/// # Safety
/// `h` from [`bw1_start`]; the out pointers valid for writes.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn bw1_frame(h: *mut Handle, width: *mut u32, height: *mut u32, serial: *mut u64) -> *const u8 {
    let h = unsafe { &mut *h };
    let sh = h.runner.shared();
    h.frame = sh.frame.clone();
    unsafe { *serial = sh.frame_serial };
    drop(sh);
    match &h.frame {
        Some(f) => {
            unsafe {
                *width = f.width;
                *height = f.height;
            }
            f.rgba.as_ptr()
        }
        None => std::ptr::null(),
    }
}

/// Move the game's mouse to the point under a viewport position. `u`, `v` are in
/// 0..1 from the top left of a viewport with aspect ratio `aspect` (width/height)
/// that renders with the same horizontal FOV as the game.
///
/// # Safety
/// `h` from [`bw1_start`].
#[unsafe(no_mangle)]
pub unsafe extern "C" fn bw1_mouse_move(h: *mut Handle, u: f32, v: f32, aspect: f32) {
    let h = unsafe { &*h };
    let (w, hh) = h.runner.shared().screen;
    let (x, y) = viewport_to_game(u, v, aspect, w as f32, hh as f32);
    h.runner.send(json!({ "type": "mouse_move", "x": x, "y": y }));
}

pub fn viewport_to_game(u: f32, v: f32, aspect: f32, w: f32, h: f32) -> (i32, i32) {
    // Same horizontal extent; vertical NDC scales by (4/3) / aspect.
    let y_ndc = (1.0 - 2.0 * v) * (4.0 / 3.0) / aspect.max(0.1);
    let x = (u.clamp(0.0, 1.0) * w).round() as i32;
    let y = ((1.0 - y_ndc) * 0.5 * h).round().clamp(0.0, h - 1.0) as i32;
    (x.min(w as i32 - 1), y)
}

/// Unreal centimetres to the game's metres (the inverse of [`ue`]).
fn game(v: [f32; 3]) -> [f32; 3] {
    [v[1] / 100.0, v[2] / 100.0, v[0] / 100.0]
}

/// Give the game this camera (Unreal space) from its next frame on, until the next
/// call or [`bw1_camera_release`]. It applies in order with the mouse and keys sent
/// before and after it, without waiting for the game: a frame takes the last pose
/// sent before it, and [`Bw1CameraLink::applied`] then names it by `sample`, which
/// must not be 0. The game only takes it while the camera is the player's to move
/// ([`Bw1CameraLink::drivable`]).
///
/// The first call of this or of [`bw1_camera_release`] makes the game's camera
/// drivable: from then on [`Bw1Status::link`] is filled in, and the entities are all
/// those round the camera rather than only those the game had in view.
///
/// # Safety
/// `h` from [`bw1_start`]; `eye` and `focus` point at three floats each.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn bw1_camera_drive(h: *mut Handle, eye: *const f32, focus: *const f32, sample: u32) {
    let (eye, focus) = unsafe { (*(eye as *const [f32; 3]), *(focus as *const [f32; 3])) };
    let drive = crate::camera::Drive { pose: crate::camera::Pose { eye: game(eye), focus: game(focus) }, sample };
    unsafe { &*h }.runner.send(json!({ "type": "camera", "drive": drive }));
}

/// Leave the game's camera to the game again (see [`bw1_camera_drive`]).
///
/// # Safety
/// `h` from [`bw1_start`].
#[unsafe(no_mangle)]
pub unsafe extern "C" fn bw1_camera_release(h: *mut Handle) {
    unsafe { &*h }.runner.send(json!({ "type": "camera" }));
}

/// Say that the mouse positions sent from now on are of a mouse that has gone where
/// the game put its cursor the `sets`th time ([`Bw1Status::cursor_sets`]; 0 before
/// it has put it anywhere). From the first call on, positions sent before the
/// caller has followed the game's latest move of the cursor do not reach the game,
/// where they would move the cursor back.
///
/// # Safety
/// `h` from [`bw1_start`].
#[unsafe(no_mangle)]
pub unsafe extern "C" fn bw1_cursor_followed(h: *mut Handle, sets: u64) {
    unsafe { &*h }.runner.send(json!({ "type": "cursor_followed", "sets": sets }));
}

/// `button`: 0 left, 1 right, 2 middle.
///
/// # Safety
/// `h` from [`bw1_start`].
#[unsafe(no_mangle)]
pub unsafe extern "C" fn bw1_mouse_button(h: *mut Handle, button: u32, down: i32) {
    unsafe { &*h }.runner.send(json!({ "type": "mouse_button", "button": button, "down": down != 0 }));
}

/// Wheel movement in Windows units (120 per notch, positive away from the user).
///
/// # Safety
/// `h` from [`bw1_start`].
#[unsafe(no_mangle)]
pub unsafe extern "C" fn bw1_wheel(h: *mut Handle, delta: i32) {
    unsafe { &*h }.runner.send(json!({ "type": "wheel", "delta": delta }));
}

/// A Windows virtual-key code going down or up.
///
/// # Safety
/// `h` from [`bw1_start`].
#[unsafe(no_mangle)]
pub unsafe extern "C" fn bw1_key(h: *mut Handle, vk: u32, down: i32) {
    let (scan, extended) = scan_code(vk);
    unsafe { &*h }.runner.send(json!({ "type": "key", "vk": vk, "scan": scan, "extended": extended, "down": down != 0 }));
}

/// Set-1 scan code for a virtual key (DirectInput keyboards report these).
fn scan_code(vk: u32) -> (u32, bool) {
    const LETTERS: [u32; 26] = [
        0x1e, 0x30, 0x2e, 0x20, 0x12, 0x21, 0x22, 0x23, 0x17, 0x24, 0x25, 0x26, 0x32, 0x31, 0x18, 0x19, 0x10, 0x13, 0x1f,
        0x14, 0x16, 0x2f, 0x11, 0x2d, 0x15, 0x2c,
    ];
    match vk {
        0x41..=0x5a => (LETTERS[(vk - 0x41) as usize], false),
        0x31..=0x39 => (vk - 0x31 + 2, false),
        0x30 => (0x0b, false),
        0x70..=0x79 => (vk - 0x70 + 0x3b, false), // F1–F10
        0x7a => (0x57, false),
        0x7b => (0x58, false),
        0x1b => (0x01, false),
        0x0d => (0x1c, false),
        0x20 => (0x39, false),
        0x09 => (0x0f, false),
        0x08 => (0x0e, false),
        0x10 | 0xa0 => (0x2a, false),
        0xa1 => (0x36, false),
        0x11 | 0xa2 => (0x1d, false),
        0xa3 => (0x1d, true),
        0x12 | 0xa4 => (0x38, false),
        0xa5 => (0x38, true),
        0x25 => (0x4b, true),
        0x26 => (0x48, true),
        0x27 => (0x4d, true),
        0x28 => (0x50, true),
        0x24 => (0x47, true),
        0x23 => (0x4f, true),
        0x21 => (0x49, true),
        0x22 => (0x51, true),
        0x2d => (0x52, true),
        0x2e => (0x53, true),
        0x60..=0x69 => ([0x52, 0x4f, 0x50, 0x51, 0x4b, 0x4c, 0x4d, 0x47, 0x48, 0x49][(vk - 0x60) as usize], false),
        0xbb => (0x0d, false), // =+
        0xbd => (0x0c, false), // -_
        0xbc => (0x33, false),
        0xbe => (0x34, false),
        _ => (0, false),
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn game_space_is_the_inverse_of_unreal_space() {
        assert_eq!(game(ue([1.0, 2.0, 3.0], 100.0)), [1.0, 2.0, 3.0]);
    }

    #[test]
    fn viewport_mapping_matches_game_at_4_3() {
        assert_eq!(viewport_to_game(0.5, 0.5, 4.0 / 3.0, 800.0, 600.0), (400, 300));
        assert_eq!(viewport_to_game(0.0, 0.0, 4.0 / 3.0, 800.0, 600.0), (0, 0));
    }

    #[test]
    fn widescreen_viewport_is_a_vertical_crop_of_the_game() {
        // A 16:9 view with the same horizontal FOV sees 3/4 of the game's height.
        let (_, top) = viewport_to_game(0.5, 0.0, 16.0 / 9.0, 800.0, 600.0);
        assert_eq!(top, 75);
    }
}
