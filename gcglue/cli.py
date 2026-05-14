import argparse
import hashlib
import http.server
import json
import subprocess
import sys
import threading
import time
import urllib.parse
from pathlib import Path
from typing import Optional

from .build import BuildError, build_from_config, build_with_clang, run_binary
from .codegen import generate
from .config import app_root, load_config
from .diagnostics import Report
from .disc import load_disc_metadata
from .dol import DolError, load_dol
from .inputs import load_executable
from .project import create_project
from .validate import validate_config


def _print_report(report: Report, as_json: bool = False) -> None:
    if as_json:
        print(json.dumps(report.to_dict(), indent=2, sort_keys=True))
        return
    for issue in report.issues:
        detail = f" ({issue.detail})" if issue.detail else ""
        print(f"{issue.level.upper()}: {issue.code}: {issue.message}{detail}")


def cmd_inspect(args: argparse.Namespace) -> int:
    path = Path(args.input).resolve()
    if args.disc:
        meta = load_disc_metadata(path)
        print(meta.to_json() if args.json else meta.to_dict())
        return 0
    image, _ = load_executable(path, args.format)
    if args.json:
        print(image.to_json())
    else:
        print(f"Input: {image.source}")
        print(f"SHA256: {image.sha256}")
        print(f"Entry: 0x{image.entrypoint:08X}")
        print(f"BSS: 0x{image.bss_address:08X} + 0x{image.bss_size:X}")
        for section in image.sections:
            print(
                f"{section.name:6} {section.kind:4} "
                f"file=0x{section.file_offset:08X} addr=0x{section.address:08X} size=0x{section.size:X}"
            )
    return 0


def cmd_init(args: argparse.Namespace) -> int:
    input_file: Optional[Path] = Path(args.input).resolve() if args.input else None
    config_path = create_project(Path(args.app_root).resolve(), args.name, input_file, sample=args.sample)
    print(f"Created gcglue project: {config_path}")
    if args.codegen:
        config = load_config(config_path)
        report = generate(config, force=args.force)
        _print_report(report, args.json)
        return 0 if report.ok or args.force else 1
    return 0


def cmd_validate(args: argparse.Namespace) -> int:
    report = validate_config(load_config(Path(args.config).resolve()))
    _print_report(report, args.json)
    return 0 if report.ok else 1


def cmd_codegen(args: argparse.Namespace) -> int:
    report = generate(load_config(Path(args.config).resolve()), force=args.force)
    _print_report(report, args.json)
    return 0 if report.ok or args.force else 1


def cmd_build(args: argparse.Namespace) -> int:
    config = load_config(Path(args.config).resolve())
    try:
        binary, log = build_with_clang(config)
        if log.strip():
            print(log.rstrip())
        print(f"Built: {binary}")
        if args.run:
            code, run_log = run_binary(binary, args.app_args or [])
            print(run_log.rstrip())
            return code
        return 0
    except BuildError as exc:
        print(str(exc), file=sys.stderr)
        return 1


def cmd_iterate(args: argparse.Namespace) -> int:
    config_file = Path(args.config).resolve()
    config = load_config(config_file)
    report = generate(config, force=args.force)
    _print_report(report, args.json)
    if not report.ok and not args.force:
        return 1
    try:
        binary, log = build_with_clang(config)
        if log.strip():
            print(log.rstrip())
        print(f"Built: {binary}")
        if not args.no_run:
            code, run_log = run_binary(binary, args.app_args or [])
            print(run_log.rstrip())
            return code
        return 0
    except BuildError as exc:
        print(str(exc), file=sys.stderr)
        return 1


def cmd_execute(args: argparse.Namespace) -> int:
    config_file = Path(args.config).resolve()
    config = load_config(config_file)
    if not args.no_codegen:
        report = generate(config, force=args.force)
        _print_report(report, args.json)
        if not report.ok and not args.force:
            return 1
    try:
        binary, log = build_with_clang(config)
        if log.strip():
            print(log.rstrip())
        print(f"Built: {binary}")
        app_args = ["--execute", f"--max-steps={args.max_steps}"]
        if args.event_log:
            app_args.append("--event-log")
        if args.trace_mmio:
            app_args.append("--trace-mmio")
        if args.branch_trace:
            app_args.append("--branch-trace")
        if args.dump_gx_fifo:
            app_args.append(f"--dump-gx-fifo={args.dump_gx_fifo}")
        if args.dump_gx_wireframe:
            app_args.append(f"--dump-gx-wireframe={args.dump_gx_wireframe}")
        if args.dump_gx_frames:
            app_args.append(f"--dump-gx-frames={args.dump_gx_frames}")
        if args.dump_gx_frame_fifos:
            app_args.append(f"--dump-gx-frame-fifos={args.dump_gx_frame_fifos}")
        if args.dump_gx_frame_memory:
            app_args.append(f"--dump-gx-frame-memory={args.dump_gx_frame_memory}")
        if args.dump_gx_textures:
            app_args.append(f"--dump-gx-textures={args.dump_gx_textures}")
        if args.dump_gx_latest:
            app_args.append(f"--dump-gx-latest={args.dump_gx_latest}")
        if args.gx_frame_limit is not None:
            app_args.append(f"--gx-frame-limit={args.gx_frame_limit}")
        if args.gx_frame_start is not None:
            app_args.append(f"--gx-frame-start={args.gx_frame_start}")
        if args.gx_fifo_limit:
            app_args.append(f"--gx-fifo-limit={args.gx_fifo_limit}")
        if args.gx_latest_frame_stride:
            app_args.append(f"--gx-latest-frame-stride={args.gx_latest_frame_stride}")
        if args.gx_dump_all:
            app_args.append("--gx-dump-all")
        if args.pad0_buttons:
            app_args.append(f"--pad0-buttons={args.pad0_buttons}")
        if args.pad0_state_file:
            app_args.append(f"--pad0-state-file={args.pad0_state_file}")
        if args.pad0_script:
            app_args.append(f"--pad0-script={args.pad0_script}")
        for watch_pc in args.watch_pc or []:
            app_args.append(f"--watch-pc={watch_pc}")
        for watch_write in args.watch_write or []:
            app_args.append(f"--watch-write={watch_write}")
        if args.watch_pc_limit is not None:
            app_args.append(f"--watch-pc-limit={args.watch_pc_limit}")
        if args.mem1_size:
            app_args.append(f"--mem1-size={args.mem1_size}")
        if args.aram_size:
            app_args.append(f"--aram-size={args.aram_size}")
        if args.memory_card_slot_a:
            app_args.append("--memory-card-slot-a")
        code, run_log = run_binary(binary, app_args)
        print(run_log.rstrip())
        return code
    except BuildError as exc:
        print(str(exc), file=sys.stderr)
        return 1


def cmd_replay_gx(args: argparse.Namespace) -> int:
    config_file = Path(args.config).resolve()
    config = load_config(config_file)
    if not args.no_codegen:
        report = generate(config, force=args.force)
        _print_report(report, args.json)
        if not report.ok and not args.force:
            return 1
    try:
        binary, log = build_with_clang(config)
        if log.strip():
            print(log.rstrip())
        print(f"Built: {binary}")
        app_args = [
            f"--replay-gx-fifo={Path(args.fifo).resolve()}",
            f"--dump-gx-wireframe={Path(args.output).resolve()}",
        ]
        if args.event_log:
            app_args.append("--event-log")
        if args.branch_trace:
            app_args.append("--branch-trace")
        if args.background:
            app_args.append(f"--replay-gx-background={Path(args.background).resolve()}")
        if args.wire:
            app_args.append("--replay-gx-wire")
        if args.fast_preview:
            app_args.append("--replay-gx-fast-preview")
        if args.dump_gx_textures:
            app_args.append(f"--dump-gx-textures={args.dump_gx_textures}")
        if args.mem1_size:
            app_args.append(f"--mem1-size={args.mem1_size}")
        if args.aram_size:
            app_args.append(f"--aram-size={args.aram_size}")
        if args.memory:
            app_args.append(f"--load-memory-snapshot={Path(args.memory).resolve()}")
        code, run_log = run_binary(binary, app_args)
        print(run_log.rstrip())
        return code
    except BuildError as exc:
        print(str(exc), file=sys.stderr)
        return 1


PLAY_HTML = """<!doctype html>
<html lang="en">
<head>
  <meta charset="utf-8">
  <meta name="viewport" content="width=device-width, initial-scale=1">
  <title>GCGlue Native Play</title>
  <style>
    :root { color-scheme: dark; font-family: -apple-system, BlinkMacSystemFont, "Segoe UI", sans-serif; }
    body { margin: 0; min-height: 100vh; background: #111; color: #eee; display: grid; grid-template-rows: auto 1fr auto; }
    header, footer { height: 44px; display: flex; align-items: center; padding: 0 16px; background: #191919; border-color: #333; }
    header { border-bottom: 1px solid #333; justify-content: space-between; }
    footer { border-top: 1px solid #333; gap: 12px; }
    main { display: grid; place-items: center; padding: 16px; }
    canvas { width: min(100%, 960px); aspect-ratio: 4 / 3; image-rendering: pixelated; background: #050505; border: 1px solid #333; }
    .status { font-size: 13px; color: #aaa; }
    .controls { display: flex; align-items: center; gap: 8px; flex-wrap: wrap; }
    .pill { min-width: 42px; height: 28px; border: 1px solid #444; border-radius: 6px; display: inline-grid; place-items: center; font-size: 12px; color: #bbb; background: #222; }
    .pill.on { color: #fff; border-color: #6fb1ff; background: #264b72; }
  </style>
</head>
<body>
  <header><strong>GCGlue Native Play</strong><span class="status" id="status">starting</span></header>
  <main><canvas id="screen" width="640" height="480"></canvas></main>
  <footer>
    <div class="controls">
      <span class="pill" data-key="ArrowUp">Up</span>
      <span class="pill" data-key="ArrowDown">Down</span>
      <span class="pill" data-key="ArrowLeft">Left</span>
      <span class="pill" data-key="ArrowRight">Right</span>
      <span class="pill" data-key="A">A</span>
      <span class="pill" data-key="B">B</span>
      <span class="pill" data-key="X">X</span>
      <span class="pill" data-key="Y">Y</span>
      <span class="pill" data-key="L">L</span>
      <span class="pill" data-key="R">R</span>
      <span class="pill" data-key="Z">Z</span>
      <span class="pill" data-key="Start">Start</span>
      <span class="pill" data-key="CStick">C</span>
      <span class="pill" data-key="Gamepad">Pad</span>
    </div>
  </footer>
  <script>
    const canvas = document.getElementById('screen');
    const ctx = canvas.getContext('2d');
    const status = document.getElementById('status');
    const pressed = new Set();
    const gamepadState = { buttons: 0, stickX: 0, stickY: 0, substickX: 0, substickY: 0, active: false };
    let lastPayload = "";
    let refreshInFlight = false;
    let statusInFlight = false;
    let frameCount = 0;
    let fpsWindowStart = performance.now();
    function keyName(event) {
      if (event.code === 'Space' || event.code === 'Enter' || event.code === 'KeyZ') return 'A';
      if (event.code === 'Backspace' || event.code === 'KeyX') return 'B';
      if (event.code === 'KeyA') return 'X';
      if (event.code === 'KeyS') return 'Y';
      if (event.code === 'KeyQ') return 'L';
      if (event.code === 'KeyE') return 'R';
      if (event.code === 'KeyC') return 'Z';
      if (event.code === 'KeyP') return 'Start';
      if (event.code === 'ArrowUp') return 'ArrowUp';
      if (event.code === 'ArrowDown') return 'ArrowDown';
      if (event.code === 'ArrowLeft') return 'ArrowLeft';
      if (event.code === 'ArrowRight') return 'ArrowRight';
      if (event.code === 'KeyI') return 'CUp';
      if (event.code === 'KeyK') return 'CDown';
      if (event.code === 'KeyJ') return 'CLeft';
      if (event.code === 'KeyL') return 'CRight';
      return "";
    }
    function buttonPressed(button) {
      return !!button && (button.pressed || button.value > 0.45);
    }
    function axisToSigned(value, invert = false) {
      const adjusted = invert ? -value : value;
      if (!Number.isFinite(adjusted) || Math.abs(adjusted) < 0.18) return 0;
      return Math.max(-128, Math.min(127, Math.round(adjusted * 127)));
    }
    function pollGamepad() {
      const pads = navigator.getGamepads ? navigator.getGamepads() : [];
      const pad = Array.from(pads).find(candidate => candidate && candidate.connected);
      gamepadState.buttons = 0;
      gamepadState.stickX = 0;
      gamepadState.stickY = 0;
      gamepadState.substickX = 0;
      gamepadState.substickY = 0;
      gamepadState.active = !!pad;
      if (pad) {
        if (buttonPressed(pad.buttons[14])) gamepadState.buttons |= 0x0001;
        if (buttonPressed(pad.buttons[15])) gamepadState.buttons |= 0x0002;
        if (buttonPressed(pad.buttons[13])) gamepadState.buttons |= 0x0004;
        if (buttonPressed(pad.buttons[12])) gamepadState.buttons |= 0x0008;
        if (buttonPressed(pad.buttons[8])) gamepadState.buttons |= 0x0010;
        if (buttonPressed(pad.buttons[7])) gamepadState.buttons |= 0x0020;
        if (buttonPressed(pad.buttons[6])) gamepadState.buttons |= 0x0040;
        if (buttonPressed(pad.buttons[0])) gamepadState.buttons |= 0x0100;
        if (buttonPressed(pad.buttons[1])) gamepadState.buttons |= 0x0200;
        if (buttonPressed(pad.buttons[2])) gamepadState.buttons |= 0x0400;
        if (buttonPressed(pad.buttons[3])) gamepadState.buttons |= 0x0800;
        if (buttonPressed(pad.buttons[9])) gamepadState.buttons |= 0x1000;
        gamepadState.stickX = axisToSigned(pad.axes[0] || 0);
        gamepadState.stickY = axisToSigned(pad.axes[1] || 0, true);
        gamepadState.substickX = axisToSigned(pad.axes[2] || 0);
        gamepadState.substickY = axisToSigned(pad.axes[3] || 0, true);
        if (gamepadState.stickX === 0) {
          if (gamepadState.buttons & 0x0001) gamepadState.stickX = -96;
          if (gamepadState.buttons & 0x0002) gamepadState.stickX = 96;
        }
        if (gamepadState.stickY === 0) {
          if (gamepadState.buttons & 0x0004) gamepadState.stickY = -96;
          if (gamepadState.buttons & 0x0008) gamepadState.stickY = 96;
        }
      }
      sendPad();
      requestAnimationFrame(pollGamepad);
    }
    function calcPad() {
      let buttons = 0;
      if (pressed.has('ArrowLeft')) buttons |= 0x0001;
      if (pressed.has('ArrowRight')) buttons |= 0x0002;
      if (pressed.has('ArrowDown')) buttons |= 0x0004;
      if (pressed.has('ArrowUp')) buttons |= 0x0008;
      if (pressed.has('A')) buttons |= 0x0100;
      if (pressed.has('B')) buttons |= 0x0200;
      if (pressed.has('X')) buttons |= 0x0400;
      if (pressed.has('Y')) buttons |= 0x0800;
      if (pressed.has('Z')) buttons |= 0x0010;
      if (pressed.has('R')) buttons |= 0x0020;
      if (pressed.has('L')) buttons |= 0x0040;
      if (pressed.has('Start')) buttons |= 0x1000;
      buttons |= gamepadState.buttons;
      let stickX = (pressed.has('ArrowRight') ? 96 : 0) + (pressed.has('ArrowLeft') ? -96 : 0);
      let stickY = (pressed.has('ArrowUp') ? 96 : 0) + (pressed.has('ArrowDown') ? -96 : 0);
      let substickX = (pressed.has('CRight') ? 96 : 0) + (pressed.has('CLeft') ? -96 : 0);
      let substickY = (pressed.has('CUp') ? 96 : 0) + (pressed.has('CDown') ? -96 : 0);
      if (stickX === 0) stickX = gamepadState.stickX;
      if (stickY === 0) stickY = gamepadState.stickY;
      if (substickX === 0) substickX = gamepadState.substickX;
      if (substickY === 0) substickY = gamepadState.substickY;
      return { buttons, stickX, stickY, substickX, substickY };
    }
    async function sendPad() {
      const pad = calcPad();
      const payload = new URLSearchParams({
        buttons: String(pad.buttons),
        stick_x: String(pad.stickX),
        stick_y: String(pad.stickY),
        substick_x: String(pad.substickX),
        substick_y: String(pad.substickY)
      }).toString();
      if (payload === lastPayload) return;
      lastPayload = payload;
      document.querySelectorAll('.pill').forEach(el => {
        const key = el.dataset.key;
        const active = key === 'Gamepad' ? gamepadState.active :
          key === 'CStick' ? pressed.has('CUp') || pressed.has('CDown') || pressed.has('CLeft') || pressed.has('CRight') :
          pressed.has(key);
        el.classList.toggle('on', active);
      });
      await fetch('/pad', { method: 'POST', headers: { 'Content-Type': 'application/x-www-form-urlencoded' }, body: payload }).catch(() => {});
    }
    window.addEventListener('keydown', event => {
      const name = keyName(event);
      if (!name) return;
      event.preventDefault();
      pressed.add(name);
      sendPad();
    });
    window.addEventListener('blur', () => {
      pressed.clear();
      sendPad();
    });
    window.addEventListener('keyup', event => {
      const name = keyName(event);
      if (!name) return;
      event.preventDefault();
      pressed.delete(name);
      sendPad();
    });
    function readToken(bytes, cursor) {
      while (cursor.i < bytes.length && bytes[cursor.i] <= 32) cursor.i++;
      if (bytes[cursor.i] === 35) {
        while (cursor.i < bytes.length && bytes[cursor.i] !== 10) cursor.i++;
        return readToken(bytes, cursor);
      }
      let start = cursor.i;
      while (cursor.i < bytes.length && bytes[cursor.i] > 32) cursor.i++;
      return new TextDecoder().decode(bytes.slice(start, cursor.i));
    }
    function drawPpm(buffer) {
      const bytes = new Uint8Array(buffer);
      const cursor = { i: 0 };
      if (readToken(bytes, cursor) !== 'P6') return;
      const width = Number(readToken(bytes, cursor));
      const height = Number(readToken(bytes, cursor));
      const max = Number(readToken(bytes, cursor));
      while (cursor.i < bytes.length && bytes[cursor.i] <= 32) cursor.i++;
      if (!width || !height || max !== 255) return;
      if (canvas.width !== width || canvas.height !== height) {
        canvas.width = width;
        canvas.height = height;
      }
      const image = ctx.createImageData(width, height);
      let src = cursor.i;
      for (let dst = 0; dst < image.data.length && src + 2 < bytes.length; dst += 4, src += 3) {
        image.data[dst] = bytes[src];
        image.data[dst + 1] = bytes[src + 1];
        image.data[dst + 2] = bytes[src + 2];
        image.data[dst + 3] = 255;
      }
      ctx.putImageData(image, 0, 0);
    }
    async function refresh() {
      if (refreshInFlight) return;
      refreshInFlight = true;
      try {
        const response = await fetch('/latest.ppm?t=' + Date.now(), { cache: 'no-store' });
        if (response.ok) {
          drawPpm(await response.arrayBuffer());
          frameCount++;
          const now = performance.now();
          if (now - fpsWindowStart >= 1000) {
            status.textContent = 'native frame ' + frameCount + ' fps';
            frameCount = 0;
            fpsWindowStart = now;
          } else {
            status.textContent = 'native frame';
          }
        } else {
          status.textContent = 'waiting for native frame';
        }
      } catch {
        status.textContent = 'offline';
      } finally {
        refreshInFlight = false;
      }
    }
    async function refreshStatus() {
      if (statusInFlight) return;
      statusInFlight = true;
      try {
        const response = await fetch('/status.json?t=' + Date.now(), { cache: 'no-store' });
        if (response.ok) {
          const info = await response.json();
          if (!info.running) {
            status.textContent = 'runner stopped';
          } else if (info.latest_frame && info.latest_frame.exists) {
            const fps = info.latest_frame.observed_frame_rate || 0;
            status.title = 'native frame age ' + info.latest_frame.age_seconds.toFixed(1) +
              's observed ' + fps.toFixed(2) + ' fps';
          }
        }
      } catch {
        status.textContent = 'offline';
      } finally {
        statusInFlight = false;
      }
    }
    sendPad();
    requestAnimationFrame(pollGamepad);
    setInterval(refresh, 33);
    setInterval(refreshStatus, 1000);
    refresh();
    refreshStatus();
  </script>
</body>
</html>
"""


def _clamp_axis(value: str) -> int:
    try:
        parsed = int(value, 0)
    except ValueError:
        return 0
    return max(-128, min(127, parsed))


def cmd_play(args: argparse.Namespace) -> int:
    config_file = Path(args.config).resolve()
    config = load_config(config_file)
    if not args.no_codegen:
        report = generate(config, force=args.force)
        _print_report(report, args.json)
        if not report.ok and not args.force:
            return 1
    try:
        binary, log = build_with_clang(config)
    except BuildError as exc:
        print(str(exc), file=sys.stderr)
        return 1
    if log.strip():
        print(log.rstrip())
    print(f"Built: {binary}", flush=True)

    live_dir = Path(args.live_dir).resolve() if args.live_dir else app_root(config) / "build" / "live"
    live_dir.mkdir(parents=True, exist_ok=True)
    pad_path = live_dir / "pad0.txt"
    latest_path = live_dir / "latest.ppm"
    log_path = live_dir / "runtime.log"
    pad_path.write_text("buttons=0x0000 stick_x=0 stick_y=0 substick_x=0 substick_y=0\n")

    app_args = [
        "--execute",
        f"--max-steps={args.max_steps}",
        f"--dump-gx-latest={latest_path}",
        f"--pad0-state-file={pad_path}",
    ]
    if args.event_log:
        app_args.append("--event-log")
    if args.branch_trace:
        app_args.append("--branch-trace")
    if args.gx_fifo_limit:
        app_args.append(f"--gx-fifo-limit={args.gx_fifo_limit}")
    if args.gx_latest_frame_stride:
        app_args.append(f"--gx-latest-frame-stride={args.gx_latest_frame_stride}")
    if args.gx_frame_start is not None:
        app_args.append(f"--gx-frame-start={args.gx_frame_start}")
    if args.pad0_script:
        app_args.append(f"--pad0-script={args.pad0_script}")
    if args.mem1_size:
        app_args.append(f"--mem1-size={args.mem1_size}")
    if args.aram_size:
        app_args.append(f"--aram-size={args.aram_size}")
    if args.memory_card_slot_a:
        app_args.append("--memory-card-slot-a")

    log_file = log_path.open("w")
    proc = subprocess.Popen([str(binary)] + app_args, stdout=log_file, stderr=subprocess.STDOUT, text=True)
    frame_observer_lock = threading.Lock()
    frame_observer = {
        "write_signature": None,
        "visual_signature": None,
        "write_count": 0,
        "visual_count": 0,
        "first_write_seen": None,
        "previous_write_seen": None,
        "last_write_seen": None,
        "first_visual_seen": None,
        "previous_visual_seen": None,
        "last_visual_seen": None,
    }

    def file_sha256(path: Path) -> str:
        digest = hashlib.sha256()
        with path.open("rb") as handle:
            for chunk in iter(lambda: handle.read(1024 * 1024), b""):
                digest.update(chunk)
        return digest.hexdigest()

    def update_frame_observer(stat: object, digest: str, now: float) -> dict:
        write_signature = (stat.st_mtime_ns, stat.st_size, digest)
        visual_signature = digest
        with frame_observer_lock:
            if frame_observer["write_signature"] != write_signature:
                frame_observer["write_signature"] = write_signature
                frame_observer["write_count"] = int(frame_observer["write_count"]) + 1
                frame_observer["previous_write_seen"] = frame_observer["last_write_seen"]
                frame_observer["last_write_seen"] = now
                if frame_observer["first_write_seen"] is None:
                    frame_observer["first_write_seen"] = now
            if frame_observer["visual_signature"] != visual_signature:
                frame_observer["visual_signature"] = visual_signature
                frame_observer["visual_count"] = int(frame_observer["visual_count"]) + 1
                frame_observer["previous_visual_seen"] = frame_observer["last_visual_seen"]
                frame_observer["last_visual_seen"] = now
                if frame_observer["first_visual_seen"] is None:
                    frame_observer["first_visual_seen"] = now
            observed_write_count = int(frame_observer["write_count"])
            observed_frame_count = int(frame_observer["visual_count"])
            first_write_seen = frame_observer["first_write_seen"]
            previous_write_seen = frame_observer["previous_write_seen"]
            last_write_seen = frame_observer["last_write_seen"]
            first_visual_seen = frame_observer["first_visual_seen"]
            previous_visual_seen = frame_observer["previous_visual_seen"]
            last_visual_seen = frame_observer["last_visual_seen"]
        write_span = (
            max(0.0, float(last_write_seen) - float(first_write_seen))
            if first_write_seen is not None and last_write_seen is not None
            else 0.0
        )
        visual_span = (
            max(0.0, float(last_visual_seen) - float(first_visual_seen))
            if first_visual_seen is not None and last_visual_seen is not None
            else 0.0
        )
        observed_write_rate = (
            (observed_write_count - 1) / write_span
            if observed_write_count > 1 and write_span > 0.0
            else 0.0
        )
        observed_frame_rate = (
            (observed_frame_count - 1) / visual_span
            if observed_frame_count > 1 and visual_span > 0.0
            else 0.0
        )
        return {
            "observed_write_count": observed_write_count,
            "observed_write_rate": observed_write_rate,
            "last_write_observed_at": last_write_seen,
            "last_write_interval_seconds": (
                max(0.0, float(last_write_seen) - float(previous_write_seen))
                if previous_write_seen is not None and last_write_seen is not None
                else None
            ),
            "observed_frame_count": observed_frame_count,
            "observed_frame_rate": observed_frame_rate,
            "last_observed_at": last_visual_seen,
            "last_observed_interval_seconds": (
                max(0.0, float(last_visual_seen) - float(previous_visual_seen))
                if previous_visual_seen is not None and last_visual_seen is not None
                else None
            ),
        }

    def status_payload() -> dict:
        now = time.time()
        frame = {"exists": latest_path.exists()}
        if latest_path.exists():
            stat = latest_path.stat()
            digest = file_sha256(latest_path)
            frame.update(
                {
                    "size": stat.st_size,
                    "mtime": stat.st_mtime,
                    "age_seconds": max(0.0, now - stat.st_mtime),
                    "sha256": digest,
                    **update_frame_observer(stat, digest, now),
                }
            )
        pad_state = pad_path.read_text().strip() if pad_path.exists() else ""
        log_size = log_path.stat().st_size if log_path.exists() else 0
        return {
            "running": proc.poll() is None,
            "returncode": proc.returncode,
            "time": now,
            "runner_pid": proc.pid,
            "latest_frame": frame,
            "pad_state": pad_state,
            "runtime_log_size": log_size,
        }

    class PlayHandler(http.server.BaseHTTPRequestHandler):
        def log_message(self, format: str, *handler_args: object) -> None:
            return

        def do_GET(self) -> None:
            if self.path.startswith("/latest.ppm"):
                if not latest_path.exists():
                    self.send_response(404)
                    self.end_headers()
                    return
                now = time.time()
                stat = latest_path.stat()
                data = latest_path.read_bytes()
                update_frame_observer(stat, hashlib.sha256(data).hexdigest(), now)
                self.send_response(200)
                self.send_header("Content-Type", "image/x-portable-pixmap")
                self.send_header("Cache-Control", "no-store")
                self.send_header("Content-Length", str(len(data)))
                self.end_headers()
                self.wfile.write(data)
                return
            if self.path.startswith("/status.json"):
                payload = json.dumps(status_payload(), sort_keys=True).encode()
                self.send_response(200)
                self.send_header("Content-Type", "application/json")
                self.send_header("Content-Length", str(len(payload)))
                self.end_headers()
                self.wfile.write(payload)
                return
            body = PLAY_HTML.encode()
            self.send_response(200)
            self.send_header("Content-Type", "text/html; charset=utf-8")
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)

        def do_POST(self) -> None:
            if self.path != "/pad":
                self.send_response(404)
                self.end_headers()
                return
            length = int(self.headers.get("Content-Length", "0"))
            form = urllib.parse.parse_qs(self.rfile.read(length).decode())
            try:
                buttons = int(form.get("buttons", ["0"])[0], 0) & 0xFFFF
            except ValueError:
                buttons = 0
            stick_x = _clamp_axis(form.get("stick_x", ["0"])[0])
            stick_y = _clamp_axis(form.get("stick_y", ["0"])[0])
            substick_x = _clamp_axis(form.get("substick_x", ["0"])[0])
            substick_y = _clamp_axis(form.get("substick_y", ["0"])[0])
            pad_path.write_text(
                f"buttons=0x{buttons:04X} stick_x={stick_x} stick_y={stick_y} "
                f"substick_x={substick_x} substick_y={substick_y}\n"
            )
            self.send_response(204)
            self.end_headers()

    server = http.server.ThreadingHTTPServer(("127.0.0.1", args.port), PlayHandler)
    url = f"http://127.0.0.1:{server.server_address[1]}"
    print(f"Native play view: {url}", flush=True)
    print(f"Runtime log: {log_path}", flush=True)
    print(f"Pad state: {pad_path}", flush=True)
    def stop_when_runner_exits() -> None:
        proc.wait()
        server.shutdown()

    threading.Thread(target=stop_when_runner_exits, daemon=True).start()
    try:
        server.serve_forever()
    except KeyboardInterrupt:
        pass
    finally:
        server.server_close()
        if proc.poll() is None:
            proc.terminate()
            try:
                proc.wait(timeout=5)
            except subprocess.TimeoutExpired:
                proc.kill()
                proc.wait(timeout=5)
        log_file.close()
    return proc.returncode or 0


def cmd_migrate(args: argparse.Namespace) -> int:
    root = Path(args.app_root).resolve()
    config_file = root / "gcglue.toml"
    if not config_file.exists():
        print(f"No gcglue.toml found under {root}", file=sys.stderr)
        return 1
    generated = root / "generated"
    generated.mkdir(exist_ok=True)
    cmake = generated / "gcglue.cmake"
    if not cmake.exists() or args.force:
        config = load_config(config_file)
        report = generate(config, force=args.force)
        _print_report(report, args.json)
        return 0 if report.ok or args.force else 1
    print(f"Project already has generated metadata: {cmake}")
    return 0


def build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(prog="gcglue", description="GameCube recompilation workflow SDK tooling")
    sub = parser.add_subparsers(dest="command", required=True)

    inspect = sub.add_parser("inspect", help="Inspect a DOL or raw GameCube disc image")
    inspect.add_argument("input")
    inspect.add_argument("--format", default="auto", choices=["auto", "dol", "gcm", "iso", "disc"])
    inspect.add_argument("--disc", action="store_true", help="Only print raw disc header metadata")
    inspect.add_argument("--json", action="store_true")
    inspect.set_defaults(func=cmd_inspect)

    init = sub.add_parser("init", help="Create a generated app project")
    init.add_argument("app_root")
    init.add_argument("--name", default="gcglue-app")
    init.add_argument("--input")
    init.add_argument("--sample", action="store_true", help="Create a tiny synthetic DOL for smoke tests")
    init.add_argument("--codegen", action="store_true", help="Run codegen after scaffolding")
    init.add_argument("--force", action="store_true")
    init.add_argument("--json", action="store_true")
    init.set_defaults(func=cmd_init)

    validate = sub.add_parser("validate", help="Validate a gcglue config and executable input")
    validate.add_argument("config")
    validate.add_argument("--json", action="store_true")
    validate.set_defaults(func=cmd_validate)

    codegen = sub.add_parser("codegen", help="Generate C++ image/import metadata from a config")
    codegen.add_argument("config")
    codegen.add_argument("--force", action="store_true")
    codegen.add_argument("--json", action="store_true")
    codegen.set_defaults(func=cmd_codegen)

    build = sub.add_parser("build", help="Build a generated app using the local clang fallback")
    build.add_argument("config")
    build.add_argument("--run", action="store_true")
    build.add_argument("app_args", nargs=argparse.REMAINDER)
    build.set_defaults(func=cmd_build)

    iterate = sub.add_parser("iterate", help="Run codegen, build, and the runtime probe")
    iterate.add_argument("config")
    iterate.add_argument("--force", action="store_true")
    iterate.add_argument("--json", action="store_true")
    iterate.add_argument("--no-run", action="store_true")
    iterate.add_argument("app_args", nargs=argparse.REMAINDER)
    iterate.set_defaults(func=cmd_iterate)

    execute = sub.add_parser("execute", help="Generate, build, and execute guest PowerPC code in the native runner")
    execute.add_argument("config")
    execute.add_argument("--max-steps", type=int, default=250000, help="Maximum guest instructions; 0 runs until the guest/runtime stops")
    execute.add_argument("--no-codegen", action="store_true")
    execute.add_argument("--force", action="store_true")
    execute.add_argument("--json", action="store_true")
    execute.add_argument("--event-log", action="store_true")
    execute.add_argument("--trace-mmio", action="store_true")
    execute.add_argument("--branch-trace", action="store_true", help="Record a compact branch history in stop/error summaries")
    execute.add_argument("--dump-gx-fifo")
    execute.add_argument("--dump-gx-wireframe")
    execute.add_argument("--dump-gx-frames", help="Directory for bounded per-frame GX preview PPMs")
    execute.add_argument("--dump-gx-frame-fifos", help="Directory for bounded per-frame GX FIFO sidecar dumps")
    execute.add_argument("--dump-gx-frame-memory", help="Directory for bounded per-frame MEM1/ARAM sidecar snapshots")
    execute.add_argument("--dump-gx-textures", help="Directory for per-frame bright-source texture previews")
    execute.add_argument("--dump-gx-latest", help="Continuously overwrite this PPM with the latest native GX preview frame")
    execute.add_argument("--gx-frame-limit", type=int, help="Maximum frame previews/FIFO sidecars to write")
    execute.add_argument("--gx-frame-start", type=int, help="Instruction count before --dump-gx-frames starts writing previews")
    execute.add_argument("--gx-fifo-limit")
    execute.add_argument("--gx-latest-frame-stride", help="Render only every Nth --dump-gx-latest frame")
    execute.add_argument("--gx-dump-all", action="store_true", help="Dump the whole captured GX stream instead of the current/best frame")
    execute.add_argument("--pad0-buttons", help="Hex/decimal GameCube pad0 button mask, e.g. 0x0100 for A")
    execute.add_argument("--pad0-state-file", help="Read a hex/decimal GameCube pad0 button mask from this file while running")
    execute.add_argument(
        "--pad0-script",
        help="Comma-separated start:end:mask[:stick_x:stick_y[:substick_x:substick_y]] input windows",
    )
    execute.add_argument("--watch-pc", action="append", help="Log guest state when this PC is reached")
    execute.add_argument("--watch-write", action="append", help="Log guest writes that overlap this address")
    execute.add_argument("--watch-pc-limit", type=int)
    execute.add_argument("--mem1-size")
    execute.add_argument("--aram-size")
    execute.add_argument("--memory-card-slot-a", action="store_true", help="Mount a formatted in-memory Memory Card 251 in Slot A")
    execute.set_defaults(func=cmd_execute)

    replay_gx = sub.add_parser("replay-gx", help="Render a captured GX FIFO sidecar through the generated host")
    replay_gx.add_argument("config")
    replay_gx.add_argument("fifo", help="Captured .gxfifo.bin sidecar")
    replay_gx.add_argument("--output", required=True, help="Output PPM preview path")
    replay_gx.add_argument("--no-codegen", action="store_true")
    replay_gx.add_argument("--force", action="store_true")
    replay_gx.add_argument("--json", action="store_true")
    replay_gx.add_argument("--event-log", action="store_true")
    replay_gx.add_argument("--branch-trace", action="store_true", help="Record a compact branch history in stop/error summaries")
    replay_gx.add_argument("--mem1-size")
    replay_gx.add_argument("--aram-size")
    replay_gx.add_argument("--memory", help="Matching .gcmem.bin MEM1/ARAM snapshot for textured replay")
    replay_gx.add_argument("--background", help="Previous 640x480 P6 PPM preview to seed carried framebuffer state")
    replay_gx.add_argument("--wire", action="store_true", help="Force diagnostic wire overlay during replay")
    replay_gx.add_argument("--fast-preview", action="store_true", help="Use the same lean preview path as live latest-frame rendering")
    replay_gx.add_argument("--dump-gx-textures", help="Directory for replay texture-source previews")
    replay_gx.set_defaults(func=cmd_replay_gx)

    play = sub.add_parser("play", help="Run the native runner with a local frame viewer and live pad input")
    play.add_argument("config")
    play.add_argument("--max-steps", type=int, default=0, help="Maximum guest instructions; default 0 runs until stopped")
    play.add_argument("--no-codegen", action="store_true")
    play.add_argument("--force", action="store_true")
    play.add_argument("--json", action="store_true")
    play.add_argument("--event-log", action="store_true")
    play.add_argument("--branch-trace", action="store_true", help="Record a compact branch history in stop/error summaries")
    play.add_argument("--live-dir", help="Directory for live frame, pad state, and runtime log files")
    play.add_argument("--port", type=int, default=8765)
    play.add_argument("--gx-frame-start", type=int)
    play.add_argument("--gx-fifo-limit")
    play.add_argument("--gx-latest-frame-stride", help="Render only every Nth live latest frame")
    play.add_argument(
        "--pad0-script",
        help="Comma-separated start:end:mask[:stick_x:stick_y[:substick_x:substick_y]] input windows",
    )
    play.add_argument("--mem1-size")
    play.add_argument("--aram-size")
    play.add_argument("--memory-card-slot-a", action="store_true", help="Mount a formatted in-memory Memory Card 251 in Slot A")
    play.set_defaults(func=cmd_play)

    migrate = sub.add_parser("migrate", help="Refresh generated metadata for an existing app root")
    migrate.add_argument("--app-root", required=True)
    migrate.add_argument("--force", action="store_true")
    migrate.add_argument("--json", action="store_true")
    migrate.set_defaults(func=cmd_migrate)

    return parser


def main(argv: Optional[list] = None) -> int:
    parser = build_parser()
    args = parser.parse_args(argv)
    try:
        return args.func(args)
    except (DolError, ValueError, OSError) as exc:
        print(str(exc), file=sys.stderr)
        return 1
