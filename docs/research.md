# GameCube Recompilation Workflow Research

## Confirmed Inputs

- DOL is the first-class executable format for GameCube and Wii. It has up to 7 text sections, 11 data sections, big-endian 32-bit header fields, BSS metadata, and an entrypoint.
- GameCube DOL sections should be 32-byte aligned for console/IPL compatibility.
- DOL BSS ranges can contain initialized data sections; section bytes take priority over the broader zero-fill region.
- GameCube MEM1 is 24 MB at cached `0x80000000-0x817FFFFF`, with an uncached mirror at `0xC0000000-0xC17FFFFF`. ARAM is 16 MB and is not directly CPU-mapped.
- Dolphin is the reference open-source emulator for GameCube/Wii on macOS, and its memory model backs MEM1, Wii EXRAM, fake VMEM, and L1 areas separately.
- Decompilation workflows commonly focus on DOL analysis, splitting, diffing, and linking; recompilation packaging should not assume a single monolithic source recovery path.

## Design Implications

- `gcglue` validates DOL layout before codegen and treats alignment, MEM1 ranges, overlaps, and entrypoint coverage as hard validation errors by default.
- BSS overlap with initialized sections is reported as informational, and generated runtimes zero only the BSS holes that are not occupied by initialized sections.
- Raw GCM/ISO support is intentionally scoped to locating `sys/main.dol` through disc header metadata; compressed Dolphin formats such as RVZ should be converted or extracted before use.
- NKit ISO containers can preserve directly readable GameCube headers and DOL payloads; `gcglue` detects the `NKIT` marker and records container metadata, but it does not perform full NKit recovery or restoration.
- The runtime initializes MEM1 and ARAM, registers GameCube MMIO surfaces (`PI`, `MI`, `DSP`, `DVD`, `SI`, `EXI`, `AI`, `VI`, `GX/FIFO`), loads generated DOL sections, zeros BSS, and then runs a launch probe.
- The generated app mirrors ReXGlue-style packaging: config file, `generated/gcglue.cmake`, generated image/import sources, app subclass hooks, validation, build, and iterate commands.

## Sources

- ReXGlue documentation: static recompilation workflow and generated C++ runtime packaging.
- ReXGlue `ReXApp` API documentation: app base class and runtime setup hooks.
- WiiBrew DOL documentation: DOL header shape and alignment constraints.
- WiiBrew memory map: MEM1/ARAM and hardware register ranges.
- Dolphin repository/docs: supported macOS emulator target and memory-manager model.
- `decomp-toolkit`: DOL info/split/diff/apply commands and GameCube/Wii decompilation workflow shape.
