# GCGlue

GCGlue is a GameCube-focused SDK/runtime/tooling layer for recompilation workflows. It mirrors the practical ReXGlue packaging shape while targeting GameCube executables: config-driven inspection, validation, code generation, generated app structure, imports/runtime services, and an iteration command that builds and runs a local probe.

The first-class input is a GameCube DOL. Raw GCM/ISO support can locate `sys/main.dol` from disc metadata, but the tool does not edit original binaries or disc images in place.

The GitHub Pages site lives in `docs/index.html` and is ready to publish from the repository `docs/` folder.

## What It Provides

- `gcglue inspect`: reads DOL layout or raw disc header metadata.
- `gcglue init`: creates a generated app project with `gcglue.toml`, CMake files, source hooks, and optional sample DOL.
- `gcglue validate`: checks DOL alignment, MEM1 ranges, section overlap, entrypoint coverage, and input paths.
- `gcglue codegen`: emits generated C++ image data, import hooks, `generated/gcglue.cmake`, and `manifest.json`.
- `gcglue build`: builds with the local Apple clang fallback.
- `gcglue iterate`: runs codegen, build, and the runtime probe.
- `gcglue execute`: runs codegen, build, and the experimental native PowerPC execution mode.
  During native bring-up, it also exposes diagnostic flags such as `--event-log`,
  `--trace-mmio`, `--dump-gx-fifo`, `--dump-gx-wireframe`, `--gx-fifo-limit`,
  `--gx-dump-all`, `--dump-gx-frames`, `--dump-gx-frame-fifos`,
  `--dump-gx-frame-memory`, `--dump-gx-textures`, `--gx-frame-limit`,
  `--pad0-buttons`, and
  `--pad0-script=start:end:mask`.
- `gcglue replay-gx`: renders a captured `.gxfifo.bin` frame sidecar through
  the generated host for quick GX state/geometry diagnostics. Use `--memory`
  for texture-backed replay, `--dump-gx-textures` for replay texture-source
  previews, and `--wire` when a forced wire overlay is useful.
- `gcglue play`: runs the generated native host behind a local frame viewer and
  live pad0 input. `--max-steps 0` means run until the guest/runtime stops; this
  is the default for play sessions.
- `runtime/`: C++20 runtime with MEM1/ARAM memory, GameCube MMIO registrations, image loading, and app lifecycle hooks.

Function discovery defaults to `strict`, which records the entrypoint, direct branch-link targets, and obvious prologue candidates. Set `[codegen].function_discovery = "broad"` to also include non-link branch targets during exploratory analysis.

## Quick Start

```sh
python3 -m gcglue init examples/sample-app --name "Sample App" --sample --codegen
python3 -m gcglue validate examples/sample-app/gcglue.toml
python3 -m gcglue iterate examples/sample-app/gcglue.toml
python3 -m gcglue execute examples/sample-app/gcglue.toml --max-steps 16
```

Expected probe signature:

```text
GCGlue runtime probe succeeded: guest image loaded; entrypoint 0x80003100; sections 2; functions 1
```

## Project Shape

```text
app/
  gcglue.toml
  CMakeLists.txt
  CMakePresets.json
  assets/
  generated/
    gc_image.cpp
    gc_image.hpp
    imports.hpp
    gcglue.cmake
    manifest.json
  src/main.cpp
```

## Notes

- On this Mac, CMake and Ninja are not installed, so the SDK includes a Release-optimized direct Apple clang builder used by `gcglue build` and `gcglue iterate`.
- The runtime probe is not a full PowerPC execution engine. It is the packaging/runtime validation layer around a recompilation pipeline: generated image metadata, memory loading, imports/MMIO setup, and executable app lifecycle.
- The `execute` command is an active bring-up path for native guest-code execution. It currently executes a growing subset of Gekko/PowerPC, routes core GameCube MMIO, supports ISO-backed DVD reads, scripted pad0 input, and diagnostic GX FIFO previews. It reports the exact PC/opcode when a game reaches an unsupported CPU or runtime feature.
- For the checked-in Strikers scaffold, the current native execution command is:

```sh
python3 -m gcglue execute "Super Mario Strikers/gcglue-strikers/gcglue.toml" --no-codegen --max-steps 1000000
```

- To run the current native live viewer/control surface for Strikers, use:

```sh
python3 -m gcglue play "Super Mario Strikers/gcglue-strikers/gcglue.toml" --no-codegen
```

Open the printed local URL. Arrow keys drive the D-pad/left stick, Enter/Space/Z
press A, X presses B, A presses X, S presses Y, and P presses Start. A standard
browser gamepad is also polled and mapped to pad0 buttons, left stick, C-stick,
shoulders, and Start. The viewer also serves `/status.json`, which reports the
native runner PID/exit state, current pad state, runtime log size, and latest
frame size/age/SHA-256 for quick live-session verification. It also reports an
observed frame count and fresh-frame rate for visual changes, plus write
count/rate for repeated redraws, so stale native sessions are visible.
Strikers' generated defaults now carry the required ARAM, Slot A memory card,
GX FIFO capture, and latest-frame stride settings. Branch history recording is
off by default for speed; add `--branch-trace` only when debugging a stop path.

- A current Strikers active-match probe using generated defaults is:

```sh
SCRIPT=$(cat "Super Mario Strikers/gcglue-strikers/build/memcard-match-1600m/pad0-script.txt")
python3 -m gcglue execute "Super Mario Strikers/gcglue-strikers/gcglue.toml" --no-codegen --max-steps 1600000000 --event-log --pad0-script "$SCRIPT" --dump-gx-latest "Super Mario Strikers/gcglue-strikers/build/current-active-match/latest.ppm"
```

- To reproduce the known native health-and-safety preview artifact, use whole-stream GX capture:

```sh
python3 -m gcglue execute "Super Mario Strikers/gcglue-strikers/gcglue.toml" --no-codegen --max-steps 300000000 --event-log --gx-dump-all --dump-gx-wireframe "Super Mario Strikers/gcglue-strikers/build/clang/strikers-health-preview.ppm"
```

- For expensive match-scene renderer debugging, `--dump-gx-frame-fifos DIR` writes bounded per-frame GX FIFO sidecars next to frame previews so the exact captured packet stream can be inspected or replayed without treating a full boot path as the only artifact. `--dump-gx-frame-memory DIR` writes matching MEM1/ARAM snapshots as `frame_000000.gcmem.bin`, and `--dump-gx-textures DIR` writes decoded previews for the brightest texture sources in each preview frame:

```sh
python3 -m gcglue execute "Super Mario Strikers/gcglue-strikers/gcglue.toml" --no-codegen --max-steps 1700000000 --event-log --gx-frame-start 1680000000 --gx-frame-limit 4 --dump-gx-frames "Super Mario Strikers/gcglue-strikers/build/match-debug/frames" --dump-gx-frame-fifos "Super Mario Strikers/gcglue-strikers/build/match-debug/fifos" --dump-gx-frame-memory "Super Mario Strikers/gcglue-strikers/build/match-debug/memory" --dump-gx-textures "Super Mario Strikers/gcglue-strikers/build/match-debug/textures"
```

- A captured GX sidecar can be replayed through the generated host without
  re-running the full boot path. Pass the matching `.gcmem.bin` snapshot when
  texture memory from runtime ISO/DVD loads is needed. `--background` can seed
  the replay from a previous 640x480 P6 preview frame when debugging carried
  framebuffer state. `--dump-gx-textures DIR` writes the same bright-source
  texture previews from replay, and `--wire` intentionally overlays diagnostic
  geometry.

```sh
python3 -m gcglue replay-gx "Super Mario Strikers/gcglue-strikers/gcglue.toml" "Super Mario Strikers/gcglue-strikers/build/match-debug/fifos/frame_000001.gxfifo.bin" --memory "Super Mario Strikers/gcglue-strikers/build/match-debug/memory/frame_000001.gcmem.bin" --no-codegen --output "Super Mario Strikers/gcglue-strikers/build/match-debug/replay-frame_000001.ppm"
```

- Keep original DOL/GCM/ISO files unchanged. Generate app projects and output files in a separate working directory.
