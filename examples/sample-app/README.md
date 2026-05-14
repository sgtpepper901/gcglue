# Sample App

This is a generated gcglue GameCube recompilation workflow project.

Run these from the SDK checkout root:

```sh
python3 -m gcglue validate '/Users/nik/Documents/New project 9/examples/sample-app/gcglue.toml'
python3 -m gcglue codegen '/Users/nik/Documents/New project 9/examples/sample-app/gcglue.toml'
python3 -m gcglue iterate '/Users/nik/Documents/New project 9/examples/sample-app/gcglue.toml'
python3 -m gcglue execute '/Users/nik/Documents/New project 9/examples/sample-app/gcglue.toml' --no-codegen --max-steps 1000000
python3 -m gcglue play '/Users/nik/Documents/New project 9/examples/sample-app/gcglue.toml' --no-codegen
```

Branch history recording is off by default in native runs so live play is not
slowed by diagnostic bookkeeping. Add `--branch-trace` to `execute`, `play`, or
`replay-gx` when debugging a stop path that needs the compact branch summary.

`gcglue play` starts the native runner plus a local frame viewer and controller
surface at `http://127.0.0.1:8765` by default. Keyboard controls are arrow keys
for D-pad/stick, `Space`/`Enter`/`Z` for A, `X`/`Backspace` for B, `A` for X,
`S` for Y, `Q`/`E`/`C` for L/R/Z, `P` for Start, and `I`/`J`/`K`/`L` for the
C-stick; a standard browser gamepad is also mapped. The live status endpoint at
`/status.json` reports runner health plus latest-frame size, age, and SHA-256 so
play sessions can be verified without trusting the browser canvas alone. It also
reports observed frame count and fresh-frame rate for checking whether the native
session is visually changing, plus write count/rate for repeated redraws.

Runtime defaults in `[runtime]` are generated into
`generated/imports.hpp::DefaultRuntimeConfig()`, so rerun `codegen` after
changing `mem1_size`, `aram_size`, `headless`, `memory_card_slot_a`,
`gx_fifo_capture_limit`, or `gx_latest_frame_stride`.

Captured GX sidecars can be replayed without a full boot:

```sh
python3 -m gcglue replay-gx '/Users/nik/Documents/New project 9/examples/sample-app/gcglue.toml' path/to/frame.gxfifo.bin --memory path/to/frame.gcmem.bin --output build/replay.ppm --no-codegen
```

If CMake is installed, this project also has CMake presets. On this Mac,
`gcglue iterate` can build with Apple clang directly when CMake/Ninja are
unavailable. The direct clang fallback uses Release-style optimization
(`-O3`, `NDEBUG`) for native execution speed.
