#!/usr/bin/env python3
"""Create SONAME symlinks for bundled .so files.

OpenHarmony's musl-ld.so resolves DT_NEEDED entries by the exact SONAME
string (e.g. ``libfreetype.so.6``).  The third-party libs we ship in
``libs/<abi>/`` are saved under their *unversioned* basename
(``libfreetype.so``) but keep the *versioned* SONAME in their ELF header.
musl-ld.so therefore fails with ``errno=2`` — there is no file literally
named ``libfreetype.so.6`` — which cascades into ``libxul.so`` /
``libffxbridge.so`` load failures and a black screen (see run.log).

Fix: for every ``*.so`` in the target directory, read its ELF SONAME and,
when the SONAME differs from the file name, create a relative symlink
``<soname> -> <basename>``.  Running the script again is idempotent —
existing correct symlinks are kept, stale ones rewritten.

Usage:
    python3 fix_soname_symlinks.py path/to/libs/arm64-v8a
"""

import os
import struct
import sys
from pathlib import Path


def _read_soname(path: Path):
    """Return the ELF SONAME of *path* (bytes), or None on any failure.

    Strategy (pure struct, no external deps):
      1. Parse the ELF64 header for the section header table.
      2. Locate the SHT_DYNAMIC (type 6) section, iterate its Elf64_Dyn
         entries to collect DT_SONAME (14) and DT_STRTAB (6, virtual addr).
      3. Locate the SHT_STRTAB (type 3) section whose sh_addr matches the
         DT_STRTAB virtual address, then read the C-string at the soname
         offset within that section's file data.

    Falling back: if DT_STRTAB does not match any section sh_addr (some
    linkers set DT_STRTAB to the dynamic string table vaddr while the
    section header lists sh_addr==0), we instead match by scanning every
    SHT_STRTAB section for one that contains the soname offset and is
    large enough.
    """
    try:
        data = path.read_bytes()
    except OSError:
        return None
    if data[:4] != b"\x7fELF":
        return None
    if data[4] != 2:          # not ELF64
        return None
    little = data[5] == 1
    endian = "<" if little else ">"

    ehdr_fmt = endian + "16sHHIQQQIHHHHHH"
    if len(data) < struct.calcsize(ehdr_fmt):
        return None
    (_, _ty, _mach, _ver, _entry, _phoff, e_shoff, _flags, _ehsize,
     _phentsize, _phnum, e_shentsize, e_shnum, _shstrndx) = \
        struct.unpack_from(ehdr_fmt, data, 0)

    # No section headers? Bail (stripped weirdly).
    if e_shoff == 0 or e_shnum == 0 or e_shentsize == 0:
        return None

    shdr_fmt = endian + "IIQQQQIIQQ"   # Elf64_Shdr
    shsz = struct.calcsize(shdr_fmt)
    if e_shentsize < shsz:
        return None

    # Locate the SHT_DYNAMIC (type 6) section; its sh_link is the index of
    # the associated .dynstr (SHT_STRTAB, type 3).  We prefer the
    # section-header path because some linkers set DT_STRTAB to a vaddr that
    # does not equal any STRTAB section's sh_addr, making the program-header
    # vaddr->offset mapping unreliable.
    dyn_offset = 0
    dyn_size = 0
    dyn_sh_link = 0
    shstrtab_off = 0
    shstrtab_size = 0
    sections = []                      # (sh_type, sh_addr, sh_offset, sh_size, sh_link)
    for i in range(e_shnum):
        off = e_shoff + i * e_shentsize
        (sh_name, sh_type, _sh_flags, sh_addr, sh_offset,
         sh_size, sh_link, _sh_info, _sh_addralign,
         _sh_entsize) = struct.unpack_from(shdr_fmt, data, off)
        sections.append((sh_type, sh_addr, sh_offset, sh_size, sh_link))
        if sh_type == 6:               # SHT_DYNAMIC
            dyn_offset = sh_offset
            dyn_size = sh_size
            dyn_sh_link = sh_link

    if dyn_offset == 0:
        return None

    # Iterate Elf64_Dyn entries.
    DT_STRTAB = 6
    DT_SONAME = 14
    strtab_va = 0
    soname_off = 0
    dyn_entsz = 16                     # sizeof(Elf64_Dyn)
    dyn_fmt = endian + "qQ"            # d_tag (signed), d_val
    off = dyn_offset
    end = dyn_offset + dyn_size
    while off + dyn_entsz <= end and off + dyn_entsz <= len(data):
        d_tag, d_val = struct.unpack_from(dyn_fmt, data, off)
        if d_tag == 0:                 # DT_NULL terminator
            break
        if d_tag == DT_SONAME:
            soname_off = d_val
        elif d_tag == DT_STRTAB:
            strtab_va = d_val
        off += dyn_entsz

    if soname_off == 0:
        return None

    # Preferred path: use .dynamic's sh_link to get the .dynstr section.
    if dyn_sh_link < len(sections):
        _sty, _saddr, soff, ssz, _slink = sections[dyn_sh_link]
        if soname_off < ssz:
            start = soff + soname_off
            nul = data.find(b"\x00", start, soff + ssz)
            if nul != -1:
                return data[start:nul]

    # Fallback: match a STRTAB (type 3) whose sh_addr == DT_STRTAB.
    for sty, saddr, soff, ssz, _slink in sections:
        if sty != 3:
            continue
        if saddr == strtab_va and soname_off < ssz:
            start = soff + soname_off
            nul = data.find(b"\x00", start, soff + ssz)
            if nul != -1:
                return data[start:nul]

    # Final fallback: first STRTAB large enough to hold soname_off.
    for sty, saddr, soff, ssz, _slink in sections:
        if sty != 3:
            continue
        if soname_off < ssz:
            start = soff + soname_off
            nul = data.find(b"\x00", start, soff + ssz)
            if nul != -1:
                return data[start:nul]

    return None


def make_symlinks(libdir: Path) -> int:
    """Create SONAME symlinks for every *.so in *libdir*. Returns count."""
    created = 0
    for so in sorted(libdir.glob("*.so")):
        soname = _read_soname(so)
        if not soname:
            continue
        try:
            soname_str = soname.decode("utf-8")
        except UnicodeDecodeError:
            continue
        basename = so.name
        if not soname_str or soname_str == basename:
            continue
        link_path = libdir / soname_str
        # Idempotent: if the symlink already points to basename, done.
        # If it points to a different existing file (duplicate SONAME
        # across two libs, e.g. libpng.so / libpng18.so both carry
        # SONAME libpng18.so.18), leave it — either target resolves the
        # NEEDED entry correctly. Only rewrite a dangling/broken symlink.
        if link_path.is_symlink():
            target = os.readlink(link_path)
            if target == basename:
                continue
            if (libdir / target).is_file():
                continue
            link_path.unlink()
        elif link_path.exists():
            # A real file already satisfies the loader; skip.
            continue
        os.symlink(basename, link_path)
        created += 1
        print(f"fix_soname_symlinks: {soname_str} -> {basename}")
    return created


if __name__ == "__main__":
    if len(sys.argv) != 2:
        print("usage: fix_soname_symlinks.py <libs/abi-dir>", file=sys.stderr)
        sys.exit(1)
    target = Path(sys.argv[1])
    if not target.is_dir():
        print(f"fix_soname_symlinks: not a directory: {target}",
              file=sys.stderr)
        sys.exit(1)
    n = make_symlinks(target)
    print(f"fix_soname_symlinks: created {n} symlink(s) in {target}")
