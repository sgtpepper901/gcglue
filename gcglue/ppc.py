import struct
from dataclasses import dataclass
from typing import Dict, Iterable, List, Set

from .dol import DolImage, DolSection

FLAG_ENTRY = 1 << 0
FLAG_BRANCH_TARGET = 1 << 1
FLAG_BRANCH_LINK = 1 << 2
FLAG_PROLOGUE = 1 << 3


@dataclass(frozen=True)
class FunctionCandidate:
    address: int
    name: str
    flags: int

    def to_dict(self) -> Dict[str, object]:
        labels = []
        if self.flags & FLAG_ENTRY:
            labels.append("entry")
        if self.flags & FLAG_BRANCH_TARGET:
            labels.append("branch-target")
        if self.flags & FLAG_BRANCH_LINK:
            labels.append("branch-link")
        if self.flags & FLAG_PROLOGUE:
            labels.append("prologue")
        return {"address": self.address, "name": self.name, "flags": labels}


def _sign_extend(value: int, bits: int) -> int:
    sign = 1 << (bits - 1)
    return (value & (sign - 1)) - (value & sign)


def _text_words(section: DolSection) -> Iterable[tuple]:
    count = len(section.data) // 4
    for i in range(count):
        address = section.address + i * 4
        word = struct.unpack_from(">I", section.data, i * 4)[0]
        yield address, word


def _within_text(image: DolImage, address: int) -> bool:
    return image.section_for_address(address, executable_only=True) is not None


def discover_functions(image: DolImage, mode: str = "strict") -> List[FunctionCandidate]:
    flags_by_addr: Dict[int, int] = {image.entrypoint: FLAG_ENTRY}

    for section in image.text_sections:
        for address, word in _text_words(section):
            opcode = word >> 26
            if opcode == 18:
                li = _sign_extend(word & 0x03FFFFFC, 26)
                absolute = bool(word & 0x2)
                linked = bool(word & 0x1)
                target = li if absolute else address + li
                if _within_text(image, target):
                    flags_by_addr[target] = flags_by_addr.get(target, 0) | FLAG_BRANCH_TARGET
                    if linked:
                        flags_by_addr[target] |= FLAG_BRANCH_LINK
            elif opcode == 16:
                bd = _sign_extend(word & 0x0000FFFC, 16)
                absolute = bool(word & 0x2)
                target = bd if absolute else address + bd
                if _within_text(image, target):
                    flags_by_addr[target] = flags_by_addr.get(target, 0) | FLAG_BRANCH_TARGET

            if word == 0x7C0802A6 and _within_text(image, address):
                flags_by_addr[address] = flags_by_addr.get(address, 0) | FLAG_PROLOGUE

    mode = mode.lower()
    if mode not in ("strict", "broad"):
        raise ValueError(f"unsupported function discovery mode: {mode}")

    candidates: List[FunctionCandidate] = []
    used_names: Set[str] = set()
    for address in sorted(flags_by_addr):
        if mode == "strict" and not (
            flags_by_addr[address] & (FLAG_ENTRY | FLAG_BRANCH_LINK | FLAG_PROLOGUE)
        ):
            continue
        base = "entry" if flags_by_addr[address] & FLAG_ENTRY else f"func_{address:08X}"
        name = base
        suffix = 1
        while name in used_names:
            suffix += 1
            name = f"{base}_{suffix}"
        used_names.add(name)
        candidates.append(FunctionCandidate(address=address, name=name, flags=flags_by_addr[address]))
    return candidates
