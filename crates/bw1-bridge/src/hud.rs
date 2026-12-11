//! What the game shows on top of the 3D picture: the cinematic bars, subtitles, the
//! "Continue" prompt and the tooltip by the hand. We read what to show and where;
//! the renderer draws it in its own font. Positions are in the game's 800×600
//! screen.

use crate::drydock::Drydock;
use anyhow::Result;

/// `GGame*`, and its `HelpSystem`.
const GAME: u32 = 0x00D0_195C;
const GAME_HELP: u32 = 0x0025_005C;
/// How far the cinematic bars are in, 0 to 1, as `HelpSystem`'s per-frame update
/// leaves it (they slide in and out over two seconds).
const WIDESCREEN: u32 = 0x00EB_9950;
/// `HelpSystem`'s `HelpText`: the subtitle box (left, top, right, bottom), the
/// lines (a ring of six `{ wchar_t*, _, style, 0x00RRGGBB }`), how many have been
/// added, and how far the newest has faded in.
const HELP_TEXT: u32 = 0x14;
const TEXT_BOX: u32 = 0x24;
const TEXT_LINES: u32 = 0x34;
const TEXT_LINE_SIZE: u32 = 0x10;
const TEXT_RING: u32 = 6;
const TEXT_COUNT: u32 = 0x94;
const TEXT_FADE: u32 = 0xA8;
const TEXT_SIZE: usize = 0xAC;
/// The game shows at most this many subtitle lines, each smaller than the one above.
pub const MAX_LINES: usize = 4;
const LINE_SCALE: [f32; MAX_LINES] = [1.0, 0.86, 0.86 * 0.93, 0.86 * 0.93 * 0.93];
/// Head of the list of help prompts `CameraHelp::DrawKeyOrMouse` draws: the tooltip
/// by the hand and "Continue". Each is `0x140` bytes, the next at `+0x13C`.
const PROMPTS: u32 = 0x00C5_AFE0;
const PROMPT_SIZE: usize = 0x140;
const PROMPT_MODE: usize = 0x14;
const PROMPT_BUTTON: usize = 0x18;
const PROMPT_MOUSE: usize = 0x1C;
const PROMPT_TEXT: usize = 0x20;
const PROMPT_TEXT_LEN: usize = 0x80;
const PROMPT_X: usize = 0x120;
const PROMPT_Y: usize = 0x124;
const PROMPT_ICON: usize = 0x128;
const PROMPT_FLAGS: usize = 0x12C;
const PROMPT_COLOR: usize = 0x130;
const PROMPT_TINT: usize = 0x134;
const PROMPT_NEXT: usize = 0x13C;
/// Prompt flag: placed at the hand rather than at its own x and y.
pub const AT_HAND: u32 = 0x02;
/// A prompt for a key rather than a mouse button, the mode `DrawKeyOrMouse` tells
/// it by. The field of the mouse's picture then points to the key's name, and the
/// prompt gets this flag of ours, with the name as its text.
const KEY_MODE: u32 = u32::MAX;
pub const KEY: u32 = 0x1_0000;
/// More prompts than the game ever shows at once.
pub const MAX_PROMPTS: usize = 4;
/// Which side of the hand prompts go: set once the hand is in the right third of
/// the screen, cleared in the left third.
const PROMPT_LEFT: u32 = 0x00C5_AFE4;
/// The game's view projection (`LH3DTech::ProjectPoint`), and the hand's 3D object
/// position (see `hand.rs`).
const PROJECTION: u32 = 0x00EA_9E40;

#[derive(Clone, Debug, Default, serde::Serialize)]
pub struct Line {
    pub text: String,
    /// 0xAARRGGBB, faded as the game draws it.
    pub color: u32,
    /// Text height, in pixels of the 800×600 screen.
    pub size: f32,
}

#[derive(Clone, Debug, Default, serde::Serialize)]
pub struct Prompt {
    pub text: String,
    /// Where it is anchored: the hand on screen for [`AT_HAND`], else its own spot.
    pub x: f32,
    pub y: f32,
    pub flags: u32,
    /// 0 steady, 1 blinking, 2 blinking twice.
    pub mode: u32,
    /// The mouse button the picture shows: 1 left, 2 right, 3 both, 4 the middle.
    pub button: u32,
    /// The row of mouse pictures, 3 for none.
    pub mouse: u32,
    pub icon: u32,
    /// Text colour and the picture's tint, 0xAARRGGBB, faded.
    pub color: u32,
    pub tint: u32,
    /// Text goes left of the picture (the hand is in the right of the screen).
    pub left: bool,
}

/// The rings round each player's influence: `{ next, centre x y z, radius, ..,
/// player at 0x2C }`.
const RINGS: u32 = 0x00EB_9A14;
const RING_SIZE: usize = 0x30;
/// Whether each player's ring is shown at all: the game leaves the ring of a player
/// whose entry is 0 invisible, as it does in the intro. Indexed by player.
const RING_SHOWN: u32 = 0x00EB_9A1C;
const RING_PLAYER: usize = 0x2C;
const RING_PLAYERS: u32 = 4;
/// How high the camera is: the rings show from 100 up, fully from 200.
const CAMERA_HEIGHT: u32 = 0x00EA_1DBC;
pub const MAX_RINGS: usize = 4;
/// The ring's colour, 0xRRGGBB, and its opacity once fully shown.
const RING_RGB: u32 = 0x00FF_4646;
const RING_ALPHA: f32 = 120.0;

#[derive(Clone, Debug, Default, serde::Serialize)]
pub struct Ring {
    /// Game space, and its radius.
    pub centre: [f32; 3],
    pub radius: f32,
    /// 0xAARRGGBB.
    pub color: u32,
}

/// The game's queue of things drawn last, sorted by depth: `{ _, object, draw
/// function, _, depth, _ }`. The meteor of the intro is one, drawn by
/// `fn_00828300`, with its position at `+4`.
const LATE_COUNT: u32 = 0x00EE_9D34;
const LATE: u32 = 0x00ED_DD30;
const LATE_SIZE: usize = 24;
const LATE_MAX: usize = 1024;
const METEOR_DRAW: [u32; 2] = [0x0082_8300, 0x0082_83D0];
pub const MAX_GLOWS: usize = 4;

#[derive(Clone, Debug, Default, serde::Serialize)]
pub struct Hud {
    /// Glowing balls of fire (the intro's meteor), in game space.
    pub glows: Vec<[f32; 3]>,
    /// The rings round each player's influence.
    pub rings: Vec<Ring>,
    /// The cinematic bars, 0 (none) to 1 (in).
    pub bars: f32,
    /// The subtitle box (left, top, right, bottom); only shown with lines.
    pub text_box: [i32; 4],
    /// Newest first: the top line.
    pub lines: Vec<Line>,
    pub prompts: Vec<Prompt>,
}

pub fn read(dd: &mut Drydock, hand: Option<[f32; 3]>) -> Result<Hud> {
    let mut hud = Hud { bars: f32::from_bits(dd.read_u32(WIDESCREEN)?), ..Default::default() };
    if !hud.bars.is_finite() {
        hud.bars = 0.0;
    }
    hud.bars = hud.bars.clamp(0.0, 1.0);
    let game = dd.read_u32(GAME)?;
    if game != 0 {
        read_lines(dd, game, &mut hud)?;
    }
    read_prompts(dd, hand, &mut hud)?;
    read_rings(dd, &mut hud)?;
    read_glows(dd, &mut hud)?;
    Ok(hud)
}

fn read_glows(dd: &mut Drydock, hud: &mut Hud) -> Result<()> {
    let count = (dd.read_u32(LATE_COUNT)? as usize).min(LATE_MAX);
    if count == 0 {
        return Ok(());
    }
    let q = dd.read(LATE, count * LATE_SIZE)?;
    for e in q.chunks_exact(LATE_SIZE) {
        let word = |at: usize| u32::from_le_bytes(e[at..at + 4].try_into().unwrap());
        if !METEOR_DRAW.contains(&word(8)) || word(4) == 0 || hud.glows.len() >= MAX_GLOWS {
            continue;
        }
        let b = dd.read(word(4) + 4, 12)?;
        let p: [f32; 3] = std::array::from_fn(|i| f32::from_le_bytes(b[i * 4..i * 4 + 4].try_into().unwrap()));
        if p.iter().all(|v| v.is_finite()) && !hud.glows.contains(&p) {
            hud.glows.push(p);
        }
    }
    Ok(())
}

/// `fn_00826C90`: hidden low down, fading in as the camera rises.
fn read_rings(dd: &mut Drydock, hud: &mut Hud) -> Result<()> {
    let h = f32::from_bits(dd.read_u32(CAMERA_HEIGHT)?);
    if !(h > 100.0) {
        return Ok(());
    }
    let alpha = if h >= 200.0 { 255.0 } else { (h - 100.0) * 0.01 * RING_ALPHA };
    let mut node = dd.read_u32(RINGS)?;
    while node != 0 && hud.rings.len() < MAX_RINGS {
        let b = dd.read(node, RING_SIZE)?;
        let f = |at: usize| f32::from_le_bytes(b[at..at + 4].try_into().unwrap());
        let (centre, radius) = ([f(4), f(8), f(0xC)], f(0x10));
        let player = u32::from_le_bytes(b[RING_PLAYER..RING_PLAYER + 4].try_into().unwrap());
        let shown = player < RING_PLAYERS && dd.read_u32(RING_SHOWN + 4 * player)? != 0;
        if shown && centre.iter().all(|v| v.is_finite()) && radius > 0.0 && radius < 1e5 {
            hud.rings.push(Ring { centre, radius, color: RING_RGB | (alpha.min(255.0) as u32) << 24 });
        }
        node = u32::from_le_bytes(b[0..4].try_into().unwrap());
    }
    Ok(())
}

fn read_lines(dd: &mut Drydock, game: u32, hud: &mut Hud) -> Result<()> {
    let help = dd.read_u32(game + GAME_HELP)?;
    if help == 0 {
        return Ok(());
    }
    let text = dd.read_u32(help + HELP_TEXT)?;
    if text == 0 {
        return Ok(());
    }
    let t = dd.read(text, TEXT_SIZE)?;
    let word = |at: u32| u32::from_le_bytes(t[at as usize..at as usize + 4].try_into().unwrap());
    // Where the newest line is in the ring (0 is a place like another); a line the
    // game has taken down has no text.
    let count = word(TEXT_COUNT);
    hud.text_box = std::array::from_fn(|i| word(TEXT_BOX + 4 * i as u32) as i32);
    let fade = f32::from_bits(word(TEXT_FADE));
    let fade = if fade.is_finite() { fade.clamp(0.0, 1.0) } else { 1.0 };
    for (n, scale) in LINE_SCALE.iter().enumerate() {
        let slot = (count + TEXT_RING * 2 - n as u32) % TEXT_RING;
        let at = TEXT_LINES + TEXT_LINE_SIZE * slot;
        let ptr = word(at);
        if ptr == 0 {
            break;
        }
        let rgb = word(at + 0xC) & 0x00FF_FFFF;
        // The newest fades in; older ones are dimmer the further down they are.
        let alpha = if n == 0 { 255.0 * fade } else { 255.0 * scale - 20.0 };
        hud.lines.push(Line { text: without_codes(&wide(&dd.read(ptr, 512)?)), color: rgb | (alpha.clamp(0.0, 255.0) as u32) << 24, size: 20.0 * scale });
    }
    Ok(())
}

fn read_prompts(dd: &mut Drydock, hand: Option<[f32; 3]>, hud: &mut Hud) -> Result<()> {
    let mut next = dd.read_u32(PROMPTS)?;
    if next == 0 {
        return Ok(());
    }
    let left = dd.read_u32(PROMPT_LEFT)? != 0;
    let at_hand = match hand {
        Some(p) => project(dd, p)?,
        None => None,
    };
    while next != 0 && hud.prompts.len() < MAX_PROMPTS {
        let b = dd.read(next, PROMPT_SIZE)?;
        let word = |at: usize| u32::from_le_bytes(b[at..at + 4].try_into().unwrap());
        let flags = word(PROMPT_FLAGS);
        let (x, y) = if flags & AT_HAND != 0 {
            let Some(p) = at_hand else {
                next = word(PROMPT_NEXT);
                continue;
            };
            (p[0] + word(PROMPT_X) as i32 as f32, p[1] + word(PROMPT_Y) as i32 as f32)
        } else {
            (word(PROMPT_X) as i32 as f32, word(PROMPT_Y) as i32 as f32)
        };
        let key = word(PROMPT_MODE) == KEY_MODE;
        let (text, flags, mode, button, mouse) = if key {
            let name = dd.read(word(PROMPT_MOUSE), 2 * PROMPT_TEXT_LEN).map(|n| wide(&n)).unwrap_or_default();
            (name, flags | KEY, 0, 0, 3)
        } else {
            (wide(&b[PROMPT_TEXT..PROMPT_TEXT + 2 * PROMPT_TEXT_LEN]), flags, word(PROMPT_MODE), word(PROMPT_BUTTON), word(PROMPT_MOUSE))
        };
        hud.prompts.push(Prompt {
            text,
            x,
            y,
            flags,
            mode,
            button,
            mouse,
            icon: word(PROMPT_ICON),
            color: word(PROMPT_COLOR),
            tint: word(PROMPT_TINT),
            left,
        });
        next = word(PROMPT_NEXT);
    }
    Ok(())
}

/// `LH3DTech::ProjectPoint`: a game-space point to the 800×600 screen, whole pixels
/// as the game has them.
fn project(dd: &mut Drydock, p: [f32; 3]) -> Result<Option<[f32; 2]>> {
    let raw = dd.read(PROJECTION, 48)?;
    let m: [f32; 12] = std::array::from_fn(|i| f32::from_le_bytes(raw[i * 4..i * 4 + 4].try_into().unwrap()));
    let x = m[0] * p[0] + m[3] * p[1] + m[6] * p[2] + m[9];
    let y = m[1] * p[0] + m[4] * p[1] + m[7] * p[2] + m[10];
    let w = m[2] * p[0] + m[5] * p[1] + m[8] * p[2] + m[11];
    if !(w > 1e-6) || !x.is_finite() || !y.is_finite() {
        return Ok(None);
    }
    Ok(Some([(400.0 + 400.0 * x / w).trunc(), (300.0 - 300.0 * y / w).trunc()]))
}

/// A line of text without the codes the game puts in it for pictures of the mouse
/// (`$m6`), which it draws apart.
fn without_codes(text: &str) -> String {
    let mut out = String::new();
    let mut rest = text;
    while let Some(at) = rest.find("$m") {
        let digits = rest[at + 2..].bytes().take_while(u8::is_ascii_digit).count();
        if digits == 0 {
            out.push_str(&rest[..at + 2]);
            rest = &rest[at + 2..];
            continue;
        }
        out.push_str(&rest[..at]);
        rest = &rest[at + 2 + digits..];
    }
    out.push_str(rest);
    out.trim_end().to_string()
}

/// A NUL-terminated UTF-16 string.
fn wide(b: &[u8]) -> String {
    let units: Vec<u16> = b.chunks_exact(2).map(|c| u16::from_le_bytes([c[0], c[1]])).take_while(|&u| u != 0).collect();
    String::from_utf16_lossy(&units)
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn wide_stops_at_nul() {
        let b: Vec<u8> = "Move\0junk".encode_utf16().flat_map(|u| u.to_le_bytes()).collect();
        assert_eq!(wide(&b), "Move");
    }

    #[test]
    fn picture_codes_are_dropped() {
        assert_eq!(without_codes("Zoom. $m6 $m9 $m10"), "Zoom.");
        assert_eq!(without_codes("Pay $5 or $more"), "Pay $5 or $more");
    }
}
