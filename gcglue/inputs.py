from pathlib import Path
from typing import Tuple

from .disc import extract_main_dol
from .dol import DolImage, load_dol


def load_executable(path: Path, declared_format: str = "auto") -> Tuple[DolImage, str]:
    fmt = declared_format.lower()
    suffix = path.suffix.lower()
    if fmt in ("auto", ""):
        if suffix in (".gcm", ".iso"):
            fmt = "gcm"
        else:
            fmt = "dol"

    if fmt == "dol":
        return load_dol(path), "dol"
    if fmt in ("gcm", "iso", "disc"):
        return extract_main_dol(path), "gcm"
    raise ValueError(f"unsupported input format: {declared_format}")
