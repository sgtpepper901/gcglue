#!/usr/bin/env python3
"""Summarize a captured GameCube GX FIFO byte stream."""

from __future__ import annotations

import argparse
import json
from collections import Counter
from pathlib import Path
from typing import Any, Dict, List


PRIMITIVES = {
    0x80: "quads",
    0x90: "triangles",
    0x98: "triangle-strip",
    0xA0: "triangle-fan",
    0xA8: "lines",
    0xB0: "line-strip",
    0xB8: "points",
}


def u32(data: bytes, offset: int) -> int:
    return int.from_bytes(data[offset : offset + 4], "big")


def summarize(data: bytes, stop_at_primitive: bool = True) -> Dict[str, Any]:
    pos = 0
    commands: List[Dict[str, Any]] = []
    counts: Counter[str] = Counter()
    bp_regs: Dict[str, int] = {}
    cp_regs: Dict[str, int] = {}
    xf_ranges: List[Dict[str, int]] = []
    primitive: Dict[str, Any] | None = None
    unknown: Dict[str, int] | None = None

    while pos < len(data):
      start = pos
      opcode = data[pos]
      pos += 1
      if opcode == 0x00:
          counts["nop"] += 1
          commands.append({"offset": start, "opcode": opcode, "kind": "nop"})
      elif opcode == 0x08:
          if pos + 5 > len(data):
              unknown = {"offset": start, "opcode": opcode, "remaining": len(data) - start}
              break
          reg = data[pos]
          value = u32(data, pos + 1)
          pos += 5
          counts["cp"] += 1
          cp_regs[f"0x{reg:02X}"] = value
          commands.append({"offset": start, "opcode": opcode, "kind": "cp", "reg": reg, "value": value})
      elif opcode == 0x10:
          if pos + 4 > len(data):
              unknown = {"offset": start, "opcode": opcode, "remaining": len(data) - start}
              break
          header = u32(data, pos)
          pos += 4
          count = ((header >> 16) & 0xFFFF) + 1
          address = header & 0xFFFF
          byte_count = count * 4
          if pos + byte_count > len(data):
              unknown = {"offset": start, "opcode": opcode, "remaining": len(data) - start}
              break
          values = [u32(data, pos + i * 4) for i in range(count)]
          pos += byte_count
          counts["xf"] += 1
          xf_ranges.append({"address": address, "count": count})
          commands.append(
              {
                  "offset": start,
                  "opcode": opcode,
                  "kind": "xf",
                  "address": address,
                  "count": count,
                  "values": values[:8],
              }
          )
      elif 0x20 <= opcode <= 0x3F:
          if pos + 4 > len(data):
              unknown = {"offset": start, "opcode": opcode, "remaining": len(data) - start}
              break
          value = u32(data, pos)
          pos += 4
          suffix = "abcd"[(opcode - 0x20) >> 3]
          counts[f"indexed-{suffix}"] += 1
          commands.append({"offset": start, "opcode": opcode, "kind": f"indexed-{suffix}", "value": value})
      elif opcode == 0x40:
          if pos + 8 > len(data):
              unknown = {"offset": start, "opcode": opcode, "remaining": len(data) - start}
              break
          address = u32(data, pos)
          size = u32(data, pos + 4)
          pos += 8
          counts["call-display-list"] += 1
          commands.append(
              {"offset": start, "opcode": opcode, "kind": "call-display-list", "address": address, "size": size}
          )
      elif opcode == 0x48:
          if pos + 2 > len(data):
              unknown = {"offset": start, "opcode": opcode, "remaining": len(data) - start}
              break
          token = int.from_bytes(data[pos : pos + 2], "big")
          pos += 2
          counts["inval-cache"] += 1
          commands.append({"offset": start, "opcode": opcode, "kind": "inval-cache", "token": token})
      elif opcode == 0x61:
          if pos + 4 > len(data):
              unknown = {"offset": start, "opcode": opcode, "remaining": len(data) - start}
              break
          value = u32(data, pos)
          pos += 4
          reg = (value >> 24) & 0xFF
          payload = value & 0xFFFFFF
          counts["bp"] += 1
          bp_regs[f"0x{reg:02X}"] = payload
          commands.append({"offset": start, "opcode": opcode, "kind": "bp", "reg": reg, "value": payload})
      elif opcode in PRIMITIVES:
          if pos + 2 > len(data):
              unknown = {"offset": start, "opcode": opcode, "remaining": len(data) - start}
              break
          vertex_count = int.from_bytes(data[pos : pos + 2], "big")
          pos += 2
          primitive = {
              "offset": start,
              "opcode": opcode,
              "kind": PRIMITIVES[opcode],
              "vertex_count": vertex_count,
              "payload_offset": pos,
              "remaining_payload_bytes": len(data) - pos,
          }
          counts["primitive"] += 1
          commands.append(primitive)
          if stop_at_primitive:
              break
      else:
          unknown = {"offset": start, "opcode": opcode, "remaining": len(data) - start}
          break

    return {
        "bytes": len(data),
        "decoded_bytes": pos,
        "counts": dict(counts),
        "bp_registers": bp_regs,
        "cp_registers": cp_regs,
        "xf_ranges": xf_ranges,
        "first_primitive": primitive,
        "unknown": unknown,
        "commands_preview": commands[:40],
    }


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("fifo_dump")
    parser.add_argument("--continue-after-primitive", action="store_true")
    parser.add_argument("--json", action="store_true")
    args = parser.parse_args()

    data = Path(args.fifo_dump).read_bytes()
    summary = summarize(data, stop_at_primitive=not args.continue_after_primitive)
    if args.json:
        print(json.dumps(summary, indent=2, sort_keys=True))
    else:
        print(f"bytes={summary['bytes']} decoded={summary['decoded_bytes']} counts={summary['counts']}")
        if summary["first_primitive"]:
            prim = summary["first_primitive"]
            print(
                "first_primitive="
                f"{prim['kind']} vertices={prim['vertex_count']} "
                f"offset=0x{prim['offset']:X} payload=0x{prim['payload_offset']:X}"
            )
        if summary["unknown"]:
            item = summary["unknown"]
            print(f"unknown opcode=0x{item['opcode']:02X} offset=0x{item['offset']:X}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
