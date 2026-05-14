from pathlib import Path
from typing import Dict

from .config import get_value, input_path, output_dir, runtime_config_values
from .diagnostics import Report
from .dol import validate_dol
from .inputs import load_executable


def validate_config(config: Dict[str, object]) -> Report:
    report = Report()
    try:
        path = input_path(config)
    except Exception as exc:
        report.error("config.input", str(exc))
        return report

    if not path.exists():
        report.error("input.missing", "Input executable does not exist", str(path))
        return report

    try:
        fmt = str(get_value(config, "input", "format", "auto"))
        image, loaded_format = load_executable(path, fmt)
        strict = bool(get_value(config, "codegen", "strict_alignment", True))
        report.extend(validate_dol(image, strict_alignment=strict))
        report.info("input.loaded", "Loaded executable input", f"format={loaded_format} path={path}")
    except Exception as exc:
        report.error("input.parse", "Failed to parse executable input", str(exc))
        return report

    out = output_dir(config)
    if out.exists() and not out.is_dir():
        report.error("codegen.output", "Codegen output path exists but is not a directory", str(out))

    try:
        runtime = runtime_config_values(config)
        if runtime["mem1_size"] == 0:
            report.error("runtime.mem1_size", "MEM1 size must be greater than zero")
        if runtime["aram_size"] == 0:
            report.warn("runtime.aram_size", "ARAM size is zero; games that use ARAM will fail")
        if runtime["gx_latest_frame_stride"] == 0:
            report.error("runtime.gx_latest_frame_stride", "Latest-frame stride must be greater than zero")
        report.info(
            "runtime.config",
            "Loaded runtime defaults",
            (
                f"mem1_size={runtime['mem1_size']} aram_size={runtime['aram_size']} "
                f"headless={runtime['headless']} memory_card_slot_a={runtime['memory_card_slot_a']} "
                f"gx_fifo_capture_limit={runtime['gx_fifo_capture_limit']} "
                f"gx_latest_frame_stride={runtime['gx_latest_frame_stride']}"
            ),
        )
    except Exception as exc:
        report.error("runtime.config", str(exc))
    return report
