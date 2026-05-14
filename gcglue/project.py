import os
import re
import shlex
from pathlib import Path
from typing import Optional

from .config import render_config
from .dol import create_sample_dol


def _write(path: Path, text: str) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(text)


def _relpath(path: Path, root: Path) -> str:
    return os.path.relpath(str(path), str(root)).replace(os.sep, "/")


def _namespace_from_name(name: str) -> str:
    value = re.sub(r"[^0-9A-Za-z_]", "_", name.lower()).strip("_")
    if not value:
        value = "gcapp"
    if value[0].isdigit():
        value = "_" + value
    return value


def _readme_text(name: str, config_path: Path) -> str:
    config_arg = shlex.quote(str(config_path))
    return f"""# {name}

This is a generated gcglue GameCube recompilation workflow project.

Run these from the SDK checkout root:

```sh
python3 -m gcglue validate {config_arg}
python3 -m gcglue codegen {config_arg}
python3 -m gcglue iterate {config_arg}
python3 -m gcglue execute {config_arg} --no-codegen --max-steps 1000000
python3 -m gcglue play {config_arg} --no-codegen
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
python3 -m gcglue replay-gx {config_arg} path/to/frame.gxfifo.bin --memory path/to/frame.gcmem.bin --output build/replay.ppm --no-codegen
```

If CMake is installed, this project also has CMake presets. On this Mac,
`gcglue iterate` can build with Apple clang directly when CMake/Ninja are
unavailable. The direct clang fallback uses Release-style optimization
(`-O3`, `NDEBUG`) for native execution speed.
"""


def create_project(app_root: Path, name: str, input_file: Optional[Path], sample: bool = False) -> Path:
    app_root.mkdir(parents=True, exist_ok=True)
    assets_dir = app_root / "assets"
    source_dir = app_root / "src"
    generated_dir = app_root / "generated"
    build_dir = app_root / "build"
    for directory in (assets_dir, source_dir, generated_dir, build_dir):
        directory.mkdir(parents=True, exist_ok=True)

    if sample:
        input_path = assets_dir / "sample.dol"
        input_path.write_bytes(create_sample_dol())
    elif input_file is not None:
        input_path = input_file.resolve()
    else:
        input_path = assets_dir / "main.dol"

    namespace = _namespace_from_name(name)
    config_path = app_root / "gcglue.toml"
    _write(config_path, render_config(name=name, input_rel=_relpath(input_path, app_root), namespace=namespace))
    _write(
        app_root / "CMakeLists.txt",
        f"""cmake_minimum_required(VERSION 3.22)
project({namespace}_runtime LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

if(NOT DEFINED GCGLUE_SDK_ROOT)
  get_filename_component(GCGLUE_SDK_ROOT "${{CMAKE_CURRENT_SOURCE_DIR}}/.." ABSOLUTE)
endif()

add_subdirectory("${{GCGLUE_SDK_ROOT}}/runtime" gcglue-runtime)
include(generated/gcglue.cmake)

add_executable({namespace}
  src/main.cpp
)
target_link_libraries({namespace} PRIVATE gcglue_runtime ${{PROJECT_NAME}}_generated)
target_include_directories({namespace} PRIVATE
  ${{CMAKE_CURRENT_SOURCE_DIR}}
  ${{CMAKE_CURRENT_SOURCE_DIR}}/generated
)
""",
    )
    _write(
        app_root / "CMakePresets.json",
        """{
  "version": 6,
  "configurePresets": [
    {
      "name": "default",
      "displayName": "Default",
      "generator": "Ninja",
      "binaryDir": "${sourceDir}/build/cmake",
      "cacheVariables": {
        "CMAKE_BUILD_TYPE": "Release"
      }
    }
  ],
  "buildPresets": [
    {
      "name": "default",
      "configurePreset": "default"
    }
  ]
}
""",
    )
    _write(
        source_dir / "main.cpp",
        f"""#include <gcglue/app.hpp>

#include "generated/gc_image.hpp"
#include "generated/imports.hpp"

namespace {{

class {namespace.capitalize()}App final : public gcglue::GCApp {{
 public:
  {namespace.capitalize()}App()
      : gcglue::GCApp("{name}", {namespace}::GetImageDefinition(),
                      {namespace}::DefaultRuntimeConfig()) {{}}

 protected:
  void OnPreLaunch(gcglue::Runtime& runtime) override {{
    {namespace}::RegisterImports(runtime);
  }}
}};

}} // namespace

int main(int argc, char** argv) {{
  {namespace.capitalize()}App app;
  return app.Run(argc, argv);
}}
""",
    )
    _write(app_root / "README.md", _readme_text(name, config_path))
    return config_path
