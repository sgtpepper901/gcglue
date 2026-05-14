import json
import struct
from dataclasses import dataclass
from pathlib import Path
from typing import Dict, Optional

from .dol import DOL_HEADER_SIZE, DolImage, dol_payload_size, parse_dol

GC_DISC_MAGIC = 0xC2339F3D
WII_DISC_MAGIC = 0x5D1C9EA3
MAIN_DOL_OFFSET_FIELD = 0x420
FST_OFFSET_FIELD = 0x424
FST_SIZE_FIELD = 0x428


class DiscError(ValueError):
    pass


@dataclass(frozen=True)
class DiscMetadata:
    source: str
    game_code: str
    maker_code: str
    disc_number: int
    disc_version: int
    streaming: int
    streaming_buffer_size: int
    magic: int
    main_dol_offset: int
    fst_offset: int
    fst_size: int
    container: str = "raw"
    nkit_version: Optional[str] = None

    @property
    def is_gamecube(self) -> bool:
        return self.magic == GC_DISC_MAGIC

    @property
    def is_wii(self) -> bool:
        return self.magic == WII_DISC_MAGIC

    def to_dict(self) -> Dict[str, object]:
        return {
            "source": self.source,
            "game_code": self.game_code,
            "maker_code": self.maker_code,
            "disc_number": self.disc_number,
            "disc_version": self.disc_version,
            "streaming": self.streaming,
            "streaming_buffer_size": self.streaming_buffer_size,
            "magic": self.magic,
            "platform": "gamecube" if self.is_gamecube else "wii" if self.is_wii else "unknown",
            "main_dol_offset": self.main_dol_offset,
            "fst_offset": self.fst_offset,
            "fst_size": self.fst_size,
            "container": self.container,
            "nkit_version": self.nkit_version,
        }

    def to_json(self) -> str:
        return json.dumps(self.to_dict(), indent=2, sort_keys=True)


def _read_u32(data: bytes, offset: int) -> int:
    return struct.unpack_from(">I", data, offset)[0]


def parse_disc_header(data: bytes, source: str = "<memory>") -> DiscMetadata:
    if len(data) < 0x500:
        raise DiscError(f"disc image is too small to contain a GameCube header: {len(data)} bytes")
    magic = _read_u32(data, 0x1C)
    main_dol_offset = _read_u32(data, MAIN_DOL_OFFSET_FIELD)
    fst_offset = _read_u32(data, FST_OFFSET_FIELD)
    fst_size = _read_u32(data, FST_SIZE_FIELD)
    container = "raw"
    nkit_version: Optional[str] = None
    nkit_offset = data.find(b"NKIT ")
    if nkit_offset >= 0:
        container = "nkit-iso"
        marker = data[nkit_offset : nkit_offset + 16]
        printable = []
        for byte in marker:
            if 0x20 <= byte <= 0x7E:
                printable.append(chr(byte))
            else:
                break
        nkit_version = "".join(printable).strip() or "NKIT"
    return DiscMetadata(
        source=source,
        game_code=data[0:4].decode("ascii", "replace").rstrip("\0"),
        maker_code=data[4:6].decode("ascii", "replace").rstrip("\0"),
        disc_number=data[6],
        disc_version=data[7],
        streaming=data[8],
        streaming_buffer_size=data[9],
        magic=magic,
        main_dol_offset=main_dol_offset,
        fst_offset=fst_offset,
        fst_size=fst_size,
        container=container,
        nkit_version=nkit_version,
    )


def load_disc_metadata(path: Path) -> DiscMetadata:
    with path.open("rb") as handle:
        data = handle.read(0x500)
    return parse_disc_header(data, str(path))


def extract_main_dol(path: Path, output: Optional[Path] = None) -> DolImage:
    meta = load_disc_metadata(path)
    if not meta.is_gamecube:
        raise DiscError(
            f"{path} does not look like a GameCube disc image; magic=0x{meta.magic:08X}"
        )
    if meta.main_dol_offset <= 0:
        raise DiscError("disc header does not contain a valid main DOL offset")
    with path.open("rb") as handle:
        handle.seek(meta.main_dol_offset)
        header = handle.read(DOL_HEADER_SIZE)
        size = dol_payload_size(header)
        handle.seek(meta.main_dol_offset)
        data = handle.read(size)
    image = parse_dol(data, f"{path}:sys/main.dol")
    if output is not None:
        output.parent.mkdir(parents=True, exist_ok=True)
        output.write_bytes(data[: image.raw_size])
    return image


def read_fst(path: Path) -> bytes:
    meta = load_disc_metadata(path)
    if not meta.is_gamecube:
        raise DiscError(
            f"{path} does not look like a GameCube disc image; magic=0x{meta.magic:08X}"
        )
    if meta.fst_offset <= 0 or meta.fst_size <= 0:
        return b""
    with path.open("rb") as handle:
        handle.seek(meta.fst_offset)
        return handle.read(meta.fst_size)
