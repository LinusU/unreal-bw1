# unreal-bw1

A modern renderer for Black & White (2001). The original game runs headless in
[Drydock](../drydock86); every frame we read the camera and the visible objects
out of its memory and draw them in Unreal Engine 5 with Lumen, Nanite, a
Landscape for the island and a single-layer-water sea. Mouse, wheel and keyboard
input in the Unreal window is forwarded to the game.

Nothing from the game is committed: all assets are converted from your own install.

## Layout

- `crates/bw1-formats`: parsers for `.lnd` (land), LiOnHeAd packs (`.g3d`) and L3D meshes.
- `crates/bw1-tool`: the `bw1` CLI that exports land and meshes, and `probe` for checking memory reads against a screenshot.
- `crates/bw1-bridge`: runs Drydock on a background thread, reads game state, and exposes a C ABI (`libbw1_bridge.dylib`) that Unreal loads.
- `unreal/BW1`: the UE 5.9 project. `BW1` (runtime) mirrors the game; `BW1Editor` has the `BW1Import` commandlet that builds the map.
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
   "/Users/Shared/Epic Games/UE_5.9/Engine/Binaries/Mac/UnrealEditor.app/Contents/MacOS/UnrealEditor" "$PWD/unreal/BW1/BW1.uproject" -run=BW1Import -unattended -nopause
   ```

6. Open `unreal/BW1/BW1.uproject` and press Play, or run it with `-game`. It starts on the original game's own frames, so the menus, new game, loading and saving all work. Press Tab to switch to this renderer and back. `-BW1Modern` starts on this renderer instead.

## Comparing with the original

Press Cmd+P to save the game's own frame and our render of the same frame to
`local/compare/<time>/`: `original.png`, `renderer.png`, `side-by-side.png`, and
`info.json` with the camera, the cursor position and every object drawn. The game
is paused while the lighting settles, up to about two seconds.

Add `-BW1Replay=<that folder> -RenderOffscreen` to the `-game` command line to
draw the recorded camera and objects again without running the game. It writes
`replay.png` to the folder, then quits.

## How it maps

- B&W units are metres, Y up. Unreal (X, Y, Z) = game (z, x, y) × 100. That is a rotation, so nothing is mirrored.
- Camera: `LH3DCamera` at `0xEA1DB8` (position, focus, horizontal FOV). Unreal uses the same horizontal FOV.
- Objects: the draw list that `GLandscape::PreDraw` fills each frame. Each one has a 3×4 matrix and a mesh pointer, and the pointer's index in the mesh pack is the `AllMeshes.g3d` index. Meshes the game loads from their own files (the temple, the intro family, creatures) are exported too, from index 1000. The bridge parses those from game memory once per pointer and matches them by shape, since the game fills in their bounding boxes on load.
- Input: the cursor position is normalised to the game's 4:3 view. The vertical position is scaled so a point under the cursor in Unreal is the same point in the game, even with a wider window.
- Terrain: a 2017² heightmap (four samples per game cell), four paint layers from the game's country types, a 4K colour map baked from the game's own land textures, and the game's textures as tiled close-up detail.

## Tools

- `bw1 probe --advance 2` runs the game, reads the snapshot, and draws terrain and object positions over the game's own screenshot in `local/probe/overlay.png`. Use it to check memory reads.
- `bw1 bench [config] [seconds]` runs the game the way the renderer does and prints guest speed and the cost of each snapshot.
- `bw1 input-test [config] [outdir]` sends wheel, drag and arrow-key events and prints the game camera after each, with the game's own frames saved next to them. The bundled checkpoint is in the Land 1 tutorial, which only allows moving and turning, so the wheel does nothing there.
