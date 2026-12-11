//! Runs Black & White inside Drydock and exposes what an external renderer needs:
//! the game camera, the objects being drawn, and a way to deliver input.

pub mod drydock;
pub mod ffi;
pub mod game;
pub mod anim;
pub mod camera;
pub mod hand;
pub mod hud;
pub mod runner;
pub mod session;
pub mod skin;

pub use game::{Camera, Entity, Snapshot};
pub use session::{Config, Session};

/// Project a game-space point with the game's own camera (horizontal `fov`, fixed
/// 4:3 projection, Y up, left-handed) into pixel coordinates of a `w`×`h` screen.
/// Returns `None` behind the camera.
pub fn project(cam: &Camera, p: [f32; 3], w: f32, h: f32) -> Option<[f32; 2]> {
    let f = normalize(sub(cam.focus, cam.eye));
    let r = normalize(cross([0.0, 1.0, 0.0], f));
    let u = cross(f, r);
    let d = sub(p, cam.eye);
    let (xv, yv, zv) = (dot(d, r), dot(d, u), dot(d, f));
    if zv <= 1e-3 {
        return None;
    }
    let cot = 1.0 / (cam.fov * 0.5).tan();
    let xn = cot * xv / zv;
    let yn = cot * (4.0 / 3.0) * yv / zv;
    Some([(xn + 1.0) * 0.5 * w, (1.0 - yn) * 0.5 * h])
}

pub(crate) fn sub(a: [f32; 3], b: [f32; 3]) -> [f32; 3] {
    [a[0] - b[0], a[1] - b[1], a[2] - b[2]]
}
pub(crate) fn dot(a: [f32; 3], b: [f32; 3]) -> f32 {
    a[0] * b[0] + a[1] * b[1] + a[2] * b[2]
}
pub(crate) fn cross(a: [f32; 3], b: [f32; 3]) -> [f32; 3] {
    [a[1] * b[2] - a[2] * b[1], a[2] * b[0] - a[0] * b[2], a[0] * b[1] - a[1] * b[0]]
}
pub(crate) fn normalize(a: [f32; 3]) -> [f32; 3] {
    let l = dot(a, a).sqrt().max(1e-12);
    [a[0] / l, a[1] / l, a[2] / l]
}
