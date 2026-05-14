from pathlib import Path
from typing import Any, Dict, List, MutableMapping, Optional


class ConfigError(ValueError):
    pass


def _strip_comment(line: str) -> str:
    in_quote = False
    escaped = False
    out = []
    for ch in line:
        if ch == "\\" and in_quote and not escaped:
            escaped = True
            out.append(ch)
            continue
        if ch == '"' and not escaped:
            in_quote = not in_quote
        if ch == "#" and not in_quote:
            break
        out.append(ch)
        escaped = False
    return "".join(out).strip()


def _parse_scalar(value: str) -> Any:
    value = value.strip()
    if value.startswith('"') and value.endswith('"'):
        body = value[1:-1]
        return body.replace('\\"', '"').replace("\\\\", "\\")
    if value in ("true", "false"):
        return value == "true"
    if value.startswith("[") and value.endswith("]"):
        inner = value[1:-1].strip()
        if not inner:
            return []
        items: List[Any] = []
        buf = []
        in_quote = False
        escaped = False
        for ch in inner:
            if ch == "\\" and in_quote and not escaped:
                escaped = True
                buf.append(ch)
                continue
            if ch == '"' and not escaped:
                in_quote = not in_quote
            if ch == "," and not in_quote:
                items.append(_parse_scalar("".join(buf).strip()))
                buf = []
            else:
                buf.append(ch)
            escaped = False
        if buf:
            items.append(_parse_scalar("".join(buf).strip()))
        return items
    try:
        return int(value, 0)
    except ValueError:
        return value


def load_config(path: Path) -> Dict[str, Any]:
    if not path.exists():
        raise ConfigError(f"config does not exist: {path}")
    root: Dict[str, Any] = {}
    section: MutableMapping[str, Any] = root
    for line_no, raw in enumerate(path.read_text().splitlines(), 1):
        line = _strip_comment(raw)
        if not line:
            continue
        if line.startswith("[") and line.endswith("]"):
            section_name = line[1:-1].strip()
            if not section_name:
                raise ConfigError(f"empty section name at {path}:{line_no}")
            section = root
            for part in section_name.split("."):
                section = section.setdefault(part, {})
            continue
        if "=" not in line:
            raise ConfigError(f"expected key = value at {path}:{line_no}")
        key, value = line.split("=", 1)
        section[key.strip()] = _parse_scalar(value)
    root["_config_path"] = str(path)
    return root


def config_path(config: Dict[str, Any]) -> Path:
    value = config.get("_config_path")
    if not value:
        raise ConfigError("config does not include _config_path")
    return Path(str(value))


def get_section(config: Dict[str, Any], name: str) -> Dict[str, Any]:
    value = config.get(name)
    if value is None:
        return {}
    if not isinstance(value, dict):
        raise ConfigError(f"[{name}] is not a table")
    return value


def get_value(config: Dict[str, Any], section: str, key: str, default: Any = None) -> Any:
    return get_section(config, section).get(key, default)


def _parse_runtime_uint(config: Dict[str, Any], key: str, default: int) -> int:
    value = get_value(config, "runtime", key, default)
    try:
        parsed = int(value)
    except (TypeError, ValueError) as exc:
        raise ConfigError(f"[runtime].{key} must be an integer") from exc
    if parsed < 0:
        raise ConfigError(f"[runtime].{key} must be non-negative")
    if parsed > 0xFFFFFFFF:
        raise ConfigError(f"[runtime].{key} is too large")
    return parsed


def _parse_runtime_bool(config: Dict[str, Any], key: str, default: bool) -> bool:
    value = get_value(config, "runtime", key, default)
    if isinstance(value, bool):
        return value
    if isinstance(value, str):
        lowered = value.strip().lower()
        if lowered in ("true", "1", "yes", "on"):
            return True
        if lowered in ("false", "0", "no", "off"):
            return False
    raise ConfigError(f"[runtime].{key} must be true or false")


def runtime_config_values(config: Dict[str, Any]) -> Dict[str, Any]:
    return {
        "mem1_size": _parse_runtime_uint(config, "mem1_size", 24 * 1024 * 1024),
        "aram_size": _parse_runtime_uint(config, "aram_size", 16 * 1024 * 1024),
        "headless": _parse_runtime_bool(config, "headless", True),
        "memory_card_slot_a": _parse_runtime_bool(config, "memory_card_slot_a", False),
        "gx_fifo_capture_limit": _parse_runtime_uint(
            config, "gx_fifo_capture_limit", 8 * 1024 * 1024
        ),
        "gx_latest_frame_stride": _parse_runtime_uint(config, "gx_latest_frame_stride", 1),
    }


def resolve_relative(config_file: Path, value: str) -> Path:
    path = Path(value)
    if path.is_absolute():
        return path
    return (config_file.parent / path).resolve()


def input_path(config: Dict[str, Any]) -> Path:
    source = get_value(config, "input", "path")
    if not source:
        raise ConfigError("[input].path is required")
    return resolve_relative(config_path(config), str(source))


def output_dir(config: Dict[str, Any]) -> Path:
    out = get_value(config, "codegen", "output_dir", "generated")
    return resolve_relative(config_path(config), str(out))


def app_root(config: Dict[str, Any]) -> Path:
    return config_path(config).parent


def render_config(name: str, input_rel: str, namespace: str = "gcapp") -> str:
    return f'''# gcglue project configuration

[app]
name = "{name}"
namespace = "{namespace}"

[input]
path = "{input_rel}"
format = "auto"

[codegen]
output_dir = "generated"
embed_image = true
discover_functions = true
function_discovery = "strict"
strict_alignment = true

[runtime]
mem1_size = 25165824
aram_size = 16777216
headless = true
memory_card_slot_a = false
gx_fifo_capture_limit = 8388608
gx_latest_frame_stride = 1
'''
