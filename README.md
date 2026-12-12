# unreal-bw1

A modern renderer for Black & White (2001). The original game runs headless in
[Drydock](../drydock86), or translated to native code by [Theseus](../theseus)
(see [Running on Theseus](#running-on-theseus)); every frame we read the camera and the visible objects
out of its memory and draw them in Unreal Engine 5 with Lumen, Nanite, a
Landscape for the island and a single-layer-water sea. Mouse, wheel and keyboard
input in the Unreal window is forwarded to the game.

Nothing from the game is committed: all assets are converted from your own install.
The ground materials in `assets/terrain` are generated, not the game's.

## Layout

- `crates/bw1-formats`: parsers for `.lnd` (land), LiOnHeAd packs (`.g3d`) and L3D meshes.
- `crates/bw1-tool`: the `bw1` CLI that exports land and meshes, readies textures for an upscaler, and `probe` for checking memory reads against a screenshot.
- `crates/bw1-bridge`: runs the game in Drydock or Theseus on a background thread, reads game state, and exposes a C ABI (`libbw1_bridge.dylib`) that Unreal loads.
- `unreal/BW1`: the UE 5.9 project. `BW1` (runtime) mirrors the game; `BW1Editor` has the `BW1Import` commandlet that builds the map.
- `assets/terrain`: the ground materials the island is drawn with. See [Terrain](#terrain).
- `game/`: the DirectX registry key the game checks for, and an example config.
- `local/` (ignored): your config, checkpoint, exports.

## Setup

1. Build Drydock (needs `../d3d9-wgpu` next to it):

   ```bash
   (cd ../drydock86 && cargo build --release)
   ```

2. Build the tool and the bridge:

   ```bash
   cargo build --release
   ```

3. Write `local/bw1.json` from `game/config.example.json`. Use absolute paths. The renderer expects the v1.20 decrypted exe (memory addresses come from bw1-decomp). The game boots normally. `"restore": "local/checkpoints/<name>.ddck"` starts from a checkpoint instead, which is quicker, but the checkpoint brings its own copy of the saved files, so later saves drop out of the list. `overlay` is where the game's writes go, saves included. Drydock writes each file there when the game closes it. Boot it with `cpu_mips`/`cpu_mhz` 300 so the game runs faster than realtime. `refresh_hz` (20 in the example) sets the display rate Drydock reports, and the game draws one frame per refresh. B&W transforms every vertex in emulated x87 code, so at 60 Hz it falls below realtime next to Unreal. At 20 Hz it keeps up, and the renderer interpolates between frames. This needs a Drydock with `--refresh-hz`. `meshes` points at the `meshes.json` from step 4, so the bridge can recognise meshes that are not in `AllMeshes.g3d`.

4. Export the assets:

   ```bash
   cargo run --release -p bw1-tool -- export-land /path/to/black-and-white/Data/Landscape/Land1.lnd local/export/land1
   ```

   ```bash
   cargo run --release -p bw1-tool -- export-meshes /path/to/black-and-white/Data/AllMeshes.g3d local/export/meshes /path/to/black-and-white/Data/AllMeshes.h
   ```

5. Build the Unreal project and import (first run compiles shaders and takes a while):

   ```bash
   "/Users/Shared/Epic Games/UE_5.9/Engine/Build/BatchFiles/Mac/Build.sh" BW1Editor Mac Development -Project="$PWD/unreal/BW1/BW1.uproject" -WaitMutex
   ```

   ```bash
   "/Users/Shared/Epic Games/UE_5.9/Engine/Binaries/Mac/UnrealEditor.app/Contents/MacOS/UnrealEditor" "$PWD/unreal/BW1/BW1.uproject" -run=BW1Import -AllowCommandletRendering -unattended -nopause
   ```

6. Open `unreal/BW1/BW1.uproject` and press Play, or run it with `-game`. It starts on the original game's own frames, so the menus, new game, loading and saving all work. Press Tab to switch to this renderer and back. `-BW1Modern` starts on this renderer instead.

## Comparing with the original

Press Cmd+P to save the game's own frame and our render of the same frame to
`local/compare/<time>/`: `original.png`, `renderer.png`, `side-by-side.png`, and
`info.json` with the camera, the cursor position and every object drawn, and
`checkpoint.ddck`, a Drydock checkpoint of the game at that frame (about 50 MB;
not under Theseus, which has no checkpoints).
The game is paused while the lighting settles, up to about two seconds.

Add `-BW1Replay=<that folder> -RenderOffscreen` to the `-game` command line to
draw the recorded camera and objects again without running the game. It waits for
the shaders and textures in view, lets the lighting settle, writes `replay.png`
to the folder, then quits.

Add `-BW1Restore=<that folder>` (or just its name, like `20261211-160758`) instead
to run the game on from that moment, from its `checkpoint.ddck`. With
`-BW1Capture=<seconds>` as well, it saves a new comparison that long after the
game is in a land, as Cmd+P would, and quits: a check of a fix that needs the
running game, in about ten seconds.

## Running on Theseus

Theseus translates the game and the DLLs it loads into Rust, so it runs natively
instead of emulated: much faster than Drydock, but with no checkpoints, so
`restore` and `-BW1Restore` are Drydock's alone. It needs the `lu-bw1` branch of
Theseus or later.

1. Translate the v1.20 exe, with the DLLs from your install, and build it (the
   build is large, and takes a while):

   ```bash
   (cd ../theseus && out/bw1/translate.sh /path/to/runblack-decrypted.exe /path/to/black-and-white)
   ```

   ```bash
   (cd ../theseus && cargo build --release --manifest-path out/bw1/Cargo.toml)
   ```

2. In `local/bw1.json`, put `"theseus": "/path/to/theseus/out/bw1/target/release/bw1"` in
   place of `drydock`, and give it an `overlay` of its own, since it keeps the
   game's writes as plain files: `local/theseus-overlay`. Saves made under
   Drydock are not seen there. `exe` and `refresh_hz` are not used: the exe is
   built in, and the game draws as often as it can. A new profile starts with
   the name prompt, so the first boot needs a name typed in.

The game runs headless, held at each frame it presents until the bridge has read
it, with its clock stopped meanwhile, as under Drydock. `-BW1NativeCamera` works
too: `translate.sh` builds in the stop in `GCamera::Update` that the camera is
driven from (see The camera).

## How it maps

- B&W units are metres, Y up. Unreal (X, Y, Z) = game (z, x, y) × 100. That is a rotation, so nothing is mirrored.
- Camera: `LH3DCamera` at `0xEA1DB8` (position, focus, horizontal FOV). Unreal uses the same horizontal FOV.
- Objects: the draw list that `GLandscape::PreDraw` fills each frame. Each one has a 3×4 matrix and a mesh pointer, and the pointer's index in the mesh pack is the `AllMeshes.g3d` index. Meshes the game loads from their own files (the temple, the intro family, creatures) are exported too, from index 1000. The bridge parses those from game memory once per pointer and matches them by shape, since the game fills in their bounding boxes on load.
- Input: the cursor position is normalised to the game's 4:3 view. The vertical position is scaled so a point under the cursor in Unreal is the same point in the game, even with a wider window.
- Time: the game's visual hour at `0xBF3380`, its day and night thresholds at `0xFA2694` and the moon's phase at `0xFA2724`. See [Time of day](#time-of-day).
- Mist: the list of `Mist` things at `0x205C24` in `GGame` (`0xD0195C`), each with its `LH3DMist` for where it is and how it is drawn now. See [Mist](#mist).
- Hand: the local player's `CHand`, through `GGame::MyInterface`, and the bones of the object it is drawn as. See [The hand](#the-hand).
- Terrain: a 2017² heightmap of the island and the sea around it (eight samples per game cell), and two paint maps that say what the game's land textures stand for at each point. See [Terrain](#terrain).

## Terrain

The game's land is 10 m cells, each with one of a handful of small textures. The
renderer keeps where things are and replaces how they look.

- `bw1 export-land` sorts each land texture by its average colour into a ground
  cover: grass, wild grass, forest floor, earth, rock or sand. It writes how much
  of each lies where as `paint0.png` and `paint1.png`, with white drawings such as
  the chalk giant kept texel for texel. The heightmap covers only the island, at
  1.25 m a sample. Steep ground gets crags and ledges added, since a 10 m cell
  holds the shape of a mountain and nothing finer. Level ground, where things
  stand, is left as the game has it.
- The landscape material (`M_Terrain`, written by `BW1Import`) draws each cover
  with a material from `assets/terrain`. The lie of the land decides the rest:
  bare cliff where it is too steep for soil, scree under the cliffs, slabs where
  the game paints rock on gentler ground, shingle at the waterline, sand only on
  beaches, and earth where the turf has worn through. Cliffs are textured from
  three sides so that nothing stretches, and flat covers are laid without a
  visible repeat.
- The landscape scatters grass tufts and boulders over itself with Unreal's
  landscape grass. The material says how thickly, from the same covers: tufts on
  turf above the waterline, boulders on scree and slabs and a few in the meadows.
  Both meshes are built by `BW1Import`. They are placed while the game runs
  (`grass.GrassMap.UseRuntimeGeneration` in `DefaultEngine.ini`), since the
  import commandlet cannot bake them into the map.
- `assets/terrain/<name>_{basecolor,normal,roughness,height}.jpg` are seamless
  2048² materials generated from text prompts with fal.ai's PATINA
  (`fal-ai/patina/material`). To replace one, overwrite its four files and import
  again. Normal maps are green-up, as OpenGL has them.

`BW1Import -SkipMeshes` builds the map again with the meshes of an earlier
import, and plants the forests again. `-TerrainOnly` writes only the terrain
material and what it scatters, and keeps the ground textures already imported: a
minute, to try a change to the shader. `-Terrain=<dir>` reads the ground materials
from elsewhere.

## Trees

The game draws a tree as a few flat cards: upright ones crossed in its trunk, with
the tree painted from the side, and some lying in its crown, with the crown
painted from above. The renderer keeps the cards and what is painted on them, and
changes how they are lit and filled out.

- `M_Tree` (written by `BW1Import`) lights a card as the crown it stands for, not
  as the flat thing it is. A point's normal is that of a ball around the crown,
  bulging towards whoever looks at the card, so the light falls off across the
  tree as a whole. The import finds each tree's crown from what its cards show:
  where the tree first widens, and how far its leaves reach from there up.
- A tree casts its shadow from under its crown. While a shadow is drawn,
  everything above the crown's underside slides down the light to a fifth of its
  height. The ground and the trunk get the shadow they would have had; the leaves
  do not get each other's, which on crossed cards is a hard-edged mess. The sky
  tells the material where the light is (`MPC_Sky`): the sun while it is up, then
  the moon.
- A card seen edge-on is a line, so it thins out to nothing before that. Leaves
  let light through, the underside of a crown is in its own shade, and each tree
  has its own green.
- Broadleaf trees and bushes get tufts of leaves around the crown: a score of
  small cards that turn to face the camera, drawn with the crown as painted from
  above. They give the crown a surface that is in front of the cards from
  wherever it is seen. Conifers, palms and hedges keep to their cards, whose
  tiers and fronds tufts would blur.
- A forest is, in the game, a few sheets of canopy laid over the hill. The import
  plants trees under them instead, one for every few paces and as tall as the
  canopy is there, and the renderer stands each on the ground where the game puts
  the forest. None stand on ground steeper than `ForestSteepest` degrees
  (`[/Script/BW1.BW1World]` in `DefaultGame.ini`), where the terrain is bare rock.

The game's tree textures are 256² for a whole atlas of trees. The import uses a
texture in `local/export/meshes/hd/` in place of the one of the same name next to
it, at whatever size it is, so an upscaler can sharpen them:

```bash
cargo run --release -p bw1-tool -- textures-out local/export/meshes local/upscale/in T_
```

writes the textures that the meshes named `T_…` are cut out of, on a backdrop of
sky blue: an upscaler knows nothing of alpha, but it has seen trees against the
sky. Upscale each file to the same name in another directory. Ours went eight
times up with SeedVR2 on fal.ai (`fal-ai/seedvr/upscale/image`), under half a
cent each. Then

```bash
cargo run --release -p bw1-tool -- textures-back local/upscale/out local/export/meshes
```

cuts the backdrop away again, leaving a gap wherever the upscaler drew one between
two twigs, and writes the result to `hd`. Like everything else that comes from the
game's files, these stay out of the repository.

`BW1Import -Meshes=T_` imports only the meshes whose names start with `T_`, the
trees, and keeps the rest of an earlier import: enough after changing how trees
are built or after upscaling their textures. A project imported before the trees
had their own material needs that once, and the Unreal module built.

## Time of day

The game keeps a clock: `GGameInfo::GetVisualTime` is an hour from 0 to 24, and a
whole day takes about seventeen minutes of play. `LH3DSky::SetDayNightTimes` holds
the four hours, counted from midnight in either direction, at which its sky is
fully night, starts and ends its dusk, and is fully day (0.79, 1.21, 1.63 and 2.05
on Land 1). The bridge reads those, the hour and the moon's phase every frame.

`ABW1Sky`, one actor in the imported map, turns them into light:

- The sun is on the horizon during the game's dusk, well below it at the game's
  night and at `NoonElevation` at noon. Its bearing turns by `BearingSwing`
  degrees either side of `NoonBearing`, so it rises over one shore and sets over
  the other, and the shadows swing round over the day.
- Unreal's sky atmosphere, volumetric clouds and height fog take their colour from
  the sun, which gives the blue of the day, the orange of a low sun and the
  afterglow once it has set. The sky light is captured again as the sky changes.
- The moon is a second directional light, up while the sun is down. The sky dome's
  material (`M_Sky`) draws its disc with the game's phase, and the stars.
- Exposure opens as the light goes, the way an eye does, so dusk and night stay
  readable without being as bright as the day.

The numbers are settings of `[/Script/BW1.BW1Sky]` in
`unreal/BW1/Config/DefaultGame.ini`: `NoonElevation`, `NoonBearing`,
`BearingSwing`, `SunLight`, `MoonLight`, `SkyLightScale`, `DuskFill`, `NightFill`,
`GoldenExposure`, `DuskExposure`, `TwilightExposure`, `NightExposure`, `DayHaze`
and `DuskHaze`. They replace `SunScale` and `SkyScale` of `BW1World`.

`-BW1Hour=22.5` on the `-game` command line holds the sky at that hour whatever
the game says, to look at a sunset. A comparison's `info.json` records the sky it
was taken under, and a replay draws it again; one saved before this has no `sky`
and is drawn at noon.

A map imported before this has no sky actor: run `BW1Import -SkipMeshes` once. The
bridge library and the Unreal module share the layout of what is sent each frame,
so build both.

## Mist

A level script puts patches of mist on the land with `CREATE_MIST`, and can fade
them in and out; Land 1 has seventeen, most of them in the valley. Each is a
`Mist` in a list the game keeps, drawn as a flat-coloured dome that reaches 20 m times
its scale. The bridge reads the list every frame: where each patch is, how far it
reaches, its colour, and the opacity it has just then.

Unreal draws each one as a volume instead. `M_FxMist`, on a ball around the patch,
steps along the line of sight through it and adds up what mist is there:

- The mist is a layer that lies on the ground, read from the land's height map,
  and on the water. It thins out upwards and towards the edge of the patch, and
  drifting noise cuts billows and wisps out of it.
- The sun and the moon light it with the colour the air leaves them, more strongly
  seen against the light, and not where the land shades it: the height map says
  that too. The sky's own light does the rest. So it turns gold at dusk and blue
  under the moon along with everything else.
- It ends softly at whatever stands in it, since it is only counted up to the
  nearest surface.

The game adds a patch's colour to the picture, so a dark one hardly shows. Here
that sets how thick the patch is, and its hue tints it a little. `MistDensity`
under `[/Script/BW1.BW1World]` in `unreal/BW1/Config/DefaultGame.ini` scales all
of them. A comparison's `info.json` records the mists, and a replay draws them.

The material and its noise texture are made by the `BW1Import` commandlet, so a
project imported before this needs importing again (`-SkipMeshes -MaterialsOnly`
is enough). The bridge library and the Unreal module pass the mists in a struct
they both know: build both.

## The hand

The hand is how you play: it stands on the land under the cursor, and it points,
grabs and throws. The game draws it as a boned mesh (`Hand_Boned_*.l3d`) with a
matrix per bone, which `CHand` animates every frame. Each vertex follows one bone.

- The bridge reads those matrices from the hand's `LH3DComplexObject`, in world
  space with the hand's size in them, and moves each vertex of the mesh with its
  bone. It leaves the hand out whenever `CHand::Draw` would.
- Unreal draws the result as a dynamic mesh with `M_Hand`, a skin material with the
  game's texture on it. Light goes a little way into it, so it is not lit like the
  game's objects, whose material lets light all the way through, as leaves do. The
  hand moves from one game frame to the next over the same time as the camera, so
  it keeps up with the view between the game's 20 frames a second. With
  `-BW1NativeCamera` it is put under the cursor here instead (see The camera).
- A comparison records the posed hand in `info.json`, and a replay draws it.

`M_Hand` is made by the `BW1Import` commandlet, so a project imported before this
needs `-SkipMeshes -MaterialsOnly` once. The bridge library and the Unreal module
pass the hand in a struct they both know: build both.

## The camera

The game moves its camera once a game frame, 20 times a second, and we draw the
steps in between. That is smooth but late: a turn of the wheel shows about 100 ms
after it, and the land a hand drags trails the cursor by metres.

With `-BW1NativeCamera` the player's camera is moved here instead, every frame we
draw, and the game is told where it is:

- `GCamera::Update` ends by handing the camera's position and focus to
  `LH3DTech::UpdateCamera`, which makes every matrix the game draws and picks
  with. The bridge stops the game at that call (a Drydock breakpoint at
  `0x442622`; the game on disk is as it was) and writes our latest pose over the
  two arguments and over the camera's own position and focus. The game then draws
  that pose, picks with it and carries on from it. Poses go the way mouse and keys
  go: sent without waiting, the newest wins.
- The game still gets every mouse move and key, and still runs its own camera
  code. What that code wants each frame is how we know whose camera it is. In a
  script, a cutscene, a fight, a flight to a bookmark or a temple's rooms the
  camera is not the player's to move, and the game's is shown. Elsewhere, when the
  game's camera wants to go somewhere that we did not move it to (Shift, a double
  click on the land, a key we do not handle), it is let go, and taken back when it
  has come to rest. The picture blends over a quarter of a second each way.
- Our camera does what the game's does, with its measures: the wheel and the up
  and down keys zoom on what is in the middle of the picture, the middle button and
  the left and right keys turn and tilt round it, and the left button takes hold of
  the land, which then stays under the cursor. It keeps above the land and the sea,
  and no higher than the game lets a camera be. Nothing in the game says how high
  that is, so we go by where the game brings the camera back to after a zoom out.
- A mouse button ends the input the game gets for a frame, so that a click is
  judged with the camera and cursor it was made with.
- The hand is put under the cursor here too, every frame we draw, the way the game
  puts its own. The game puts the hand on the line of sight through its mouse in
  the same frame (`HandStateNormal::Update` and the like), and only eases how far
  along that line it is: over the land it hovers 3.2 m short of it at its usual
  size, going nearer at once and further slowly. It stands upright, turned the way
  that line goes over the ground, and is as large as its distance asks
  (`CHand::SetDistanceFromView`). A hand that holds something is held straight up
  from the line, by the same much wherever it is. So when the game's hand is under
  its mouse, the bridge says where on that line it is (`hand::place`), and Unreal
  keeps the hand as the game posed it but puts it on the line through the cursor
  as it is now, in the camera as it is shown now, with the game's distance. What
  it holds goes with it, and so do the words the game writes by it. A hand that is
  somewhere for another reason (an animation, a script) is drawn where the game
  has it. This does not depend on whose camera it is.
- The game moves its cursor itself at times. While the middle button turns the
  camera its hand stays where the button went down, and when the button is let go
  the game puts the cursor back there (`LHMouse::SetPosition`, from
  `CameraModeNew3::Update`). Ours does the same: the hand stays, and the mouse is
  put back at once. Drydock counts the game's `SetCursorPos` calls and gives the
  count and the cursor with every `run`. When the game moves its cursor for
  another reason, Unreal moves the mouse there when it hears of it, and the
  bridge leaves out the mouse positions sent before Unreal knew, which would move
  the game's cursor back. The mouse follows the game's cursor in this way without
  `-BW1NativeCamera` as well.
- The game lists the objects in its own view, which is a frame or two behind ours.
  With the camera here the bridge takes the objects of every square of the map
  within the game's draw distance that is in or near the view, or close by in any
  direction, and Unreal culls them. Those out of the game's view are read every
  fourth frame. A comparison's `info.json` lists them all.

Tab, Cmd+P, `-BW1Restore`, `-BW1Capture` and `-BW1Replay` work as without it; a
comparison is taken with the game's own camera.

`-BW1CameraBench` runs the same wheel, drags and keys either way and writes each
frame's camera, and where the hand is in the picture, to
`local/camera-bench/<game|native>.csv`. From a checkpoint high over the sea, at 60
frames a second, milliseconds from the input to the first move and to half of the
move (the hand's rows are from a checkpoint in a village):

| | the game's camera | ours |
|---|---|---|
| wheel | 83–100, 200–217 | 0, 50 |
| turn with the middle button | 83, 467 | 0, 283 |
| drag the land | 133, 467 | 0, 267 |
| turn with a key | 150, 500 | 0, 267 |
| the land under the cursor in a drag | 16 m off, 26 m at worst | 0 m |
| the hand off a moving cursor, or one the camera moves under | 6 px, 100 px at worst | 0 px |
| the hand at rest, against the game's own | | 0.02 px, and 1 cm anywhere on it |
| the mouse back where the middle button went down, after it is let go | | the next frame drawn |

## Tools

- `bw1 camera-test [config] [checkpoint]` moves the game's camera from outside for 60 frames and checks that the game draws each pose it was given and wants no other, then looks at something the hand names from another side and checks that the hand there names it again.

- `bw1 probe --advance 2` runs the game, reads the snapshot, and draws terrain and object positions over the game's own screenshot in `local/probe/overlay.png`. Use it to check memory reads.
- `bw1 bench [config] [seconds]` runs the game the way the renderer does and prints guest speed and the cost of each snapshot.
- `bw1 input-test [config] [outdir]` sends wheel, drag and arrow-key events and prints the game camera after each, with the game's own frames saved next to them. The bundled checkpoint is in the Land 1 tutorial, which only allows moving and turning, so the wheel does nothing there.
