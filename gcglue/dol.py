import hashlib
import json
import struct
from dataclasses import dataclass
from pathlib import Path
from typing import Dict, Iterable, List, Optional, Tuple

from .diagnostics import Report

DOL_HEADER_SIZE = 0x100
DOL_TEXT_COUNT = 7
DOL_DATA_COUNT = 11
DOL_SECTION_COUNT = DOL_TEXT_COUNT + DOL_DATA_COUNT

MEM1_CACHED_START = 0x80000000
MEM1_CACHED_END = 0x81800000
MEM1_UNCACHED_START = 0xC0000000
MEM1_UNCACHED_END = 0xC1800000
ARAM_SIZE = 16 * 1024 * 1024


class DolError(ValueError):
    pass


@dataclass(frozen=True)
class DolSection:
    name: str
    kind: str
    index: int
    file_offset: int
    address: int
    size: int
    data: bytes

    @property
    def end_address(self) -> int:
        return self.address + self.size

    def contains(self, address: int) -> bool:
        return self.address <= address < self.end_address

    def to_dict(self, include_hash: bool = True) -> Dict[str, object]:
        value: Dict[str, object] = {
            "name": self.name,
            "kind": self.kind,
            "index": self.index,
            "file_offset": self.file_offset,
            "address": self.address,
            "end_address": self.end_address,
            "size": self.size,
        }
        if include_hash:
            value["sha256"] = hashlib.sha256(self.data).hexdigest()
        return value


@dataclass(frozen=True)
class DolImage:
    source: str
    entrypoint: int
    bss_address: int
    bss_size: int
    sections: Tuple[DolSection, ...]
    sha256: str
    raw_size: int

    @property
    def text_sections(self) -> Tuple[DolSection, ...]:
        return tuple(section for section in self.sections if section.kind == "text")

    @property
    def data_sections(self) -> Tuple[DolSection, ...]:
        return tuple(section for section in self.sections if section.kind == "data")

    @property
    def bss_end(self) -> int:
        return self.bss_address + self.bss_size

    def section_for_address(self, address: int, executable_only: bool = False) -> Optional[DolSection]:
        sections: Iterable[DolSection] = self.text_sections if executable_only else self.sections
        for section in sections:
            if section.contains(address):
                return section
        return None

    def address_ranges(self) -> List[Tuple[int, int, str]]:
        return [(section.address, section.end_address, section.name) for section in self.sections]

    def bss_zero_ranges(self) -> List[Tuple[int, int]]:
        if not self.bss_size:
            return []

        ranges = [(self.bss_address, self.bss_end)]
        for section in sorted(self.sections, key=lambda value: value.address):
            next_ranges: List[Tuple[int, int]] = []
            for start, end in ranges:
                overlap_start = max(start, section.address)
                overlap_end = min(end, section.end_address)
                if overlap_start >= overlap_end:
                    next_ranges.append((start, end))
                    continue
                if start < overlap_start:
                    next_ranges.append((start, overlap_start))
                if overlap_end < end:
                    next_ranges.append((overlap_end, end))
            ranges = next_ranges
        return ranges

    def to_dict(self) -> Dict[str, object]:
        return {
            "source": self.source,
            "format": "dol",
            "entrypoint": self.entrypoint,
            "bss_address": self.bss_address,
            "bss_end": self.bss_end,
            "bss_size": self.bss_size,
            "sha256": self.sha256,
            "raw_size": self.raw_size,
            "sections": [section.to_dict() for section in self.sections],
        }

    def to_json(self) -> str:
        return json.dumps(self.to_dict(), indent=2, sort_keys=True)


def _u32_at(data: bytes, offset: int) -> int:
    return struct.unpack_from(">I", data, offset)[0]


def _read_header_arrays(data: bytes) -> Tuple[List[int], List[int], List[int], List[int], List[int], List[int]]:
    text_offsets = [_u32_at(data, 0x00 + i * 4) for i in range(DOL_TEXT_COUNT)]
    data_offsets = [_u32_at(data, 0x1C + i * 4) for i in range(DOL_DATA_COUNT)]
    text_addrs = [_u32_at(data, 0x48 + i * 4) for i in range(DOL_TEXT_COUNT)]
    data_addrs = [_u32_at(data, 0x64 + i * 4) for i in range(DOL_DATA_COUNT)]
    text_sizes = [_u32_at(data, 0x90 + i * 4) for i in range(DOL_TEXT_COUNT)]
    data_sizes = [_u32_at(data, 0xAC + i * 4) for i in range(DOL_DATA_COUNT)]
    return text_offsets, data_offsets, text_addrs, data_addrs, text_sizes, data_sizes


def parse_dol(data: bytes, source: str = "<memory>") -> DolImage:
    if len(data) < DOL_HEADER_SIZE:
        raise DolError(f"DOL is too small: {len(data)} bytes")

    text_offsets, data_offsets, text_addrs, data_addrs, text_sizes, data_sizes = _read_header_arrays(data)
    payload_size = dol_payload_size(data)
    bss_address = _u32_at(data, 0xD8)
    bss_size = _u32_at(data, 0xDC)
    entrypoint = _u32_at(data, 0xE0)

    sections: List[DolSection] = []
    for i in range(DOL_TEXT_COUNT):
        size = text_sizes[i]
        if size == 0:
            continue
        offset = text_offsets[i]
        if offset + size > len(data):
            raise DolError(
                f"text{i} extends past end of file: offset=0x{offset:X} size=0x{size:X} file=0x{len(data):X}"
            )
        sections.append(
            DolSection(
                name=f"text{i}",
                kind="text",
                index=i,
                file_offset=offset,
                address=text_addrs[i],
                size=size,
                data=data[offset : offset + size],
            )
        )

    for i in range(DOL_DATA_COUNT):
        size = data_sizes[i]
        if size == 0:
            continue
        offset = data_offsets[i]
        if offset > len(data):
            raise DolError(
                f"data{i} offset is past end of file: offset=0x{offset:X} file=0x{len(data):X}"
            )
        available = max(0, min(size, len(data) - offset))
        payload = data[offset : offset + available]
        if len(payload) < size:
            payload = payload + bytes(size - len(payload))
        sections.append(
            DolSection(
                name=f"data{i}",
                kind="data",
                index=i,
                file_offset=offset,
                address=data_addrs[i],
                size=size,
                data=payload,
            )
        )

    if not sections:
        raise DolError("DOL does not contain any loadable sections")

    return DolImage(
        source=source,
        entrypoint=entrypoint,
        bss_address=bss_address,
        bss_size=bss_size,
        sections=tuple(sections),
        sha256=hashlib.sha256(data[:payload_size]).hexdigest(),
        raw_size=payload_size,
    )


def load_dol(path: Path) -> DolImage:
    return parse_dol(path.read_bytes(), str(path))


def dol_payload_size(data: bytes) -> int:
    if len(data) < DOL_HEADER_SIZE:
        raise DolError(f"DOL is too small: {len(data)} bytes")
    text_offsets, data_offsets, _, _, text_sizes, data_sizes = _read_header_arrays(data)
    end = DOL_HEADER_SIZE
    for offset, size in zip(text_offsets, text_sizes):
        if size:
            end = max(end, offset + size)
    for offset, size in zip(data_offsets, data_sizes):
        if size:
            end = max(end, offset + size)
    return end


def mem1_offset(address: int) -> Optional[int]:
    if MEM1_CACHED_START <= address < MEM1_CACHED_END:
        return address - MEM1_CACHED_START
    if MEM1_UNCACHED_START <= address < MEM1_UNCACHED_END:
        return address - MEM1_UNCACHED_START
    return None


def address_in_mem1(address: int, size: int = 1) -> bool:
    if size < 0:
        return False
    if size == 0:
        return mem1_offset(address) is not None
    end = address + size
    return (
        MEM1_CACHED_START <= address < end <= MEM1_CACHED_END
        or MEM1_UNCACHED_START <= address < end <= MEM1_UNCACHED_END
    )


def validate_dol(image: DolImage, strict_alignment: bool = True) -> Report:
    report = Report()

    if image.entrypoint == 0:
        report.error("dol.entrypoint.zero", "DOL entrypoint is zero")
    elif image.section_for_address(image.entrypoint, executable_only=True) is None:
        report.error(
            "dol.entrypoint.outside_text",
            "DOL entrypoint is not inside a text section",
            f"entrypoint=0x{image.entrypoint:08X}",
        )

    for section in image.sections:
        if section.file_offset < DOL_HEADER_SIZE:
            report.error(
                "dol.section.header_overlap",
                f"{section.name} begins inside the DOL header",
                f"offset=0x{section.file_offset:X}",
            )
        if strict_alignment and section.file_offset % 32:
            report.error(
                "dol.section.offset_alignment",
                f"{section.name} file offset is not 32-byte aligned",
                f"offset=0x{section.file_offset:X}",
            )
        if strict_alignment and section.size % 32:
            report.error(
                "dol.section.size_alignment",
                f"{section.name} size is not 32-byte aligned",
                f"size=0x{section.size:X}",
            )
        if not address_in_mem1(section.address, section.size):
            report.error(
                "dol.section.mem1_range",
                f"{section.name} is outside GameCube MEM1",
                f"address=0x{section.address:08X} size=0x{section.size:X}",
            )

    if image.bss_size and not address_in_mem1(image.bss_address, image.bss_size):
        report.error(
            "dol.bss.mem1_range",
            "BSS is outside GameCube MEM1",
            f"address=0x{image.bss_address:08X} size=0x{image.bss_size:X}",
        )

    ranges = sorted(image.address_ranges(), key=lambda item: (item[0], item[1], item[2]))
    for current, nxt in zip(ranges, ranges[1:]):
        if current[1] > nxt[0]:
            report.error(
                "dol.range.overlap",
                "DOL load sections overlap",
                f"{current[2]} 0x{current[0]:08X}-0x{current[1]:08X} overlaps "
                f"{nxt[2]} 0x{nxt[0]:08X}-0x{nxt[1]:08X}",
            )

    if image.bss_size:
        overlapped = [
            section.name
            for section in image.sections
            if max(image.bss_address, section.address) < min(image.bss_end, section.end_address)
        ]
        if overlapped:
            report.info(
                "dol.bss.section_priority",
                "BSS overlaps initialized sections; section bytes take priority",
                ", ".join(overlapped),
            )

    report.info(
        "dol.summary",
        "DOL parsed",
        f"sections={len(image.sections)} entrypoint=0x{image.entrypoint:08X} sha256={image.sha256}",
    )
    return report


def create_sample_dol() -> bytes:
    text = bytearray(32)
    struct.pack_into(">I", text, 0, 0x7C0802A6)  # mflr r0
    struct.pack_into(">I", text, 4, 0x90010004)  # stw r0, 4(r1)
    struct.pack_into(">I", text, 8, 0x4E800020)  # blr

    data = b"GCGLUE_SAMPLE".ljust(32, b"\0")
    text_offset = 0x100
    data_offset = 0x120
    text_addr = 0x80003100
    data_addr = 0x80003120
    bss_addr = 0x80003140

    header = bytearray(DOL_HEADER_SIZE)
    struct.pack_into(">I", header, 0x00, text_offset)
    struct.pack_into(">I", header, 0x1C, data_offset)
    struct.pack_into(">I", header, 0x48, text_addr)
    struct.pack_into(">I", header, 0x64, data_addr)
    struct.pack_into(">I", header, 0x90, len(text))
    struct.pack_into(">I", header, 0xAC, len(data))
    struct.pack_into(">I", header, 0xD8, bss_addr)
    struct.pack_into(">I", header, 0xDC, 32)
    struct.pack_into(">I", header, 0xE0, text_addr)
    return bytes(header) + bytes(text) + data
