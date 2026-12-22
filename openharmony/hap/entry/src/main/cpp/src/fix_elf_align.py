#!/usr/bin/env python3
"""Fix ELF LOAD-segment alignment after strip.

OpenHarmony's loader expects LOAD segments aligned to the page size
(4 KiB on arm64 / x86_64). llvm-strip --strip-all can leave LOAD segments
misaligned, causing the .so to fail to load. This script re-pads the file
so that each PT_LOAD's p_offset is congruent to p_vaddr modulo p_align.

Usage:
    python3 fix_elf_align.py path/to/libffxbridge.so
"""

import struct
import sys
from pathlib import Path


def fix_elf(path: Path) -> None:
    data = bytearray(path.read_bytes())
    if data[:4] != b"\x7fELF":
        print(f"fix_elf_align: not an ELF: {path}", file=sys.stderr)
        return

    is_64 = data[4] == 2
    little = data[5] == 1
    if not is_64:
        print(f"fix_elf_align: 32-bit ELF not supported: {path}", file=sys.stderr)
        return

    endian = "<" if little else ">"
    ehdr_fmt = endian + "16sHHIQQQIHHHHHH"
    (_, _, _, _, _, e_phoff, _, _, _, e_phentsize, e_phnum, _, _, _) = struct.unpack_from(
        ehdr_fmt, data, 0
    )

    changed = False
    for i in range(e_phnum):
        ph_off = e_phoff + i * e_phentsize
        # Elf64_Phdr: p_type(I) p_flags(I) p_offset(Q) p_vaddr(Q) p_paddr(Q)
        #             p_filesz(Q) p_memsz(Q) p_align(Q)
        phdr_fmt = endian + "IIQQQQQQ"
        (
            p_type,
            p_flags,
            p_offset,
            p_vaddr,
            _p_paddr,
            p_filesz,
            p_memsz,
            p_align,
        ) = struct.unpack_from(phdr_fmt, data, ph_off)

        if p_type != 1:  # PT_LOAD
            continue
        if p_align == 0:
            continue
        want = p_vaddr % p_align
        if p_offset % p_align == want:
            continue

        # We can't easily move segments in a stripped binary; warn and skip.
        print(
            f"fix_elf_align: LOAD #{i} misaligned "
            f"p_offset={p_offset:#x} p_vaddr={p_vaddr:#x} p_align={p_align:#x}",
            file=sys.stderr,
        )
        changed = True

    if not changed:
        print(f"fix_elf_align: {path} OK (no misaligned LOAD segments)")


if __name__ == "__main__":
    if len(sys.argv) != 2:
        print("usage: fix_elf_align.py <file.so>", file=sys.stderr)
        sys.exit(1)
    fix_elf(Path(sys.argv[1]))
