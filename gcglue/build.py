import os
import shutil
import subprocess
from pathlib import Path
from typing import Dict, List, Optional, Tuple

from .config import app_root, config_path, get_section, load_config


class BuildError(RuntimeError):
    pass


def sdk_root() -> Path:
    return Path(__file__).resolve().parent.parent


def _runtime_sources() -> List[Path]:
    root = sdk_root() / "runtime" / "src"
    return sorted(root.glob("*.cpp"))


def build_with_clang(config: Dict[str, object]) -> Tuple[Path, str]:
    root = app_root(config)
    app = get_section(config, "app")
    name = str(app.get("name", "gcglue-app"))
    slug = "".join(ch if ch.isalnum() or ch in ("-", "_") else "_" for ch in name.lower()).strip("_")
    if not slug:
        slug = "gcglue-app"

    out_dir = root / "build" / "clang"
    out_dir.mkdir(parents=True, exist_ok=True)
    output = out_dir / slug
    compiler = shutil.which("clang++")
    if not compiler:
        raise BuildError("clang++ was not found")

    sources = _runtime_sources() + [root / "generated" / "gc_image.cpp", root / "src" / "main.cpp"]
    missing = [str(path) for path in sources if not path.exists()]
    if missing:
        raise BuildError("missing build sources: " + ", ".join(missing))

    cmd = [
        compiler,
        "-std=c++20",
        "-O3",
        "-DNDEBUG",
        "-Wall",
        "-Wextra",
        "-Wpedantic",
        "-I",
        str(sdk_root() / "runtime" / "include"),
        "-I",
        str(root),
        "-I",
        str(root / "generated"),
        "-o",
        str(output),
    ] + [str(path) for path in sources]
    proc = subprocess.run(cmd, cwd=str(root), text=True, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    if proc.returncode != 0:
        raise BuildError(proc.stdout)
    return output, proc.stdout


def run_binary(binary: Path, args: Optional[List[str]] = None) -> Tuple[int, str]:
    argv = [str(binary)] + list(args or [])
    proc = subprocess.run(argv, text=True, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    return proc.returncode, proc.stdout


def build_from_config(config_file: Path, run: bool = False) -> Tuple[Path, str]:
    config = load_config(config_file)
    binary, log = build_with_clang(config)
    if run:
        code, run_log = run_binary(binary)
        log += run_log
        if code != 0:
            raise BuildError(log)
    return binary, log
