#!/usr/bin/env python3
"""unprelink.py IN OUT : undo Android 2.x "apriori" prelinking of a 32-bit ARM shared library (hero-art stage 15).

Prelinked libraries (an 8-byte "<base> PRE " trailer) had their R_ARM_RELATIVE relocations applied for a fixed load
address and then removed from .rel.dyn (DT_RELCOUNT keeps the original count). Android 7.1's linker loads them at a
random address, so every such pointer is wrong (HTC's liboemcamera.so, base 0xa9400000: a crash on its own .bss
mutex). This restores them:

  - every 32-bit word in the writable PT_LOAD segment that points into [base, base + image size) is turned back
    into a link-time address (word - base), and an R_ARM_RELATIVE relocation is made for it; the number found must
    equal DT_RELCOUNT (so the reconstruction is exact, not a guess) unless --force;
  - a new REL table (the RELATIVE entries first, as DT_RELCOUNT promises, then the original .rel.dyn entries) is
    written into the file padding after the read-only PT_LOAD segment, which is extended to cover it;
  - DT_REL / DT_RELSZ / DT_RELCOUNT point at it; the .rel.dyn section header is updated; the PRE trailer is dropped.

Refuses libraries with DT_TEXTREL (pointers in code are not handled). Only the input's own range is searched.
"""
import argparse
import struct
import sys

PT_LOAD, PT_DYNAMIC = 1, 2
DT_NULL, DT_REL, DT_RELSZ, DT_RELENT, DT_TEXTREL, DT_RELCOUNT = 0, 17, 18, 19, 22, 0x6ffffffa
R_ARM_RELATIVE = 23


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("inp")
    ap.add_argument("out")
    ap.add_argument("--force", action="store_true", help="write even if the count differs from DT_RELCOUNT")
    a = ap.parse_args()
    d = bytearray(open(a.inp, "rb").read())
    if d[-4:] != b"PRE ":
        sys.exit("no PRE trailer: not prelinked")
    base = struct.unpack_from("<I", d, len(d) - 8)[0]
    if d[:4] != b"\x7fELF" or d[4] != 1 or d[5] != 1:
        sys.exit("not a 32-bit little-endian ELF")
    e_phoff, = struct.unpack_from("<I", d, 0x1C)
    e_shoff, = struct.unpack_from("<I", d, 0x20)
    e_phentsize, e_phnum, e_shentsize, e_shnum, e_shstrndx = struct.unpack_from("<HHHHH", d, 0x2A)
    phs = []
    for i in range(e_phnum):
        o = e_phoff + i * e_phentsize
        phs.append([o] + list(struct.unpack_from("<8I", d, o)))  # off: type offset vaddr paddr filesz memsz flags align
    loads = [p for p in phs if p[1] == PT_LOAD]
    if len(loads) != 2:
        sys.exit("expected two PT_LOAD segments")
    rx, rw = sorted(loads, key=lambda p: p[3])
    if rx[7] & 2 or not rw[7] & 2:
        sys.exit("unexpected segment flags")
    image_end = rw[3] + rw[6]
    dyn = [p for p in phs if p[1] == PT_DYNAMIC][0]
    dyn_entries = []
    for o in range(dyn[2], dyn[2] + dyn[5], 8):
        tag, val = struct.unpack_from("<iI", d, o)
        dyn_entries.append((o, tag, val))
        if tag == DT_NULL:
            break
    dt = {t: (o, v) for o, t, v in dyn_entries}
    if DT_TEXTREL in dt:
        sys.exit("DT_TEXTREL: pointers in code are not handled")
    old_rel, old_relsz = dt[DT_REL][1], dt[DT_RELSZ][1]
    relcount = dt[DT_RELCOUNT][1] if DT_RELCOUNT in dt else None
    oo = old_rel - rx[3] + rx[2]
    old_types = [struct.unpack_from("<II", d, oo + i)[1] & 0xFF for i in range(0, old_relsz, 8)]
    if R_ARM_RELATIVE in old_types:
        sys.exit("the library still has RELATIVE relocations: not apriori-stripped")

    # pointers into the image, in the writable segment's file-backed part
    sites = []
    for off in range(rw[2], rw[2] + rw[5], 4):
        v = struct.unpack_from("<I", d, off)[0]
        if base <= v < base + image_end:
            sites.append((rw[3] + off - rw[2], off, v))
    print("prelink base 0x%08x, image 0x%x, pointers found %d, DT_RELCOUNT %s" % (base, image_end, len(sites), relcount))
    if relcount is not None and len(sites) != relcount and not a.force:
        sys.exit("count mismatch: not writing (use --force to override)")
    for vaddr, off, v in sites:
        struct.pack_into("<I", d, off, v - base)

    # new REL table after the read-only segment, inside its last page
    old = bytes(d[old_rel - rx[3] + rx[2]: old_rel - rx[3] + rx[2] + old_relsz])
    table = b"".join(struct.pack("<II", vaddr, R_ARM_RELATIVE) for vaddr, _, _ in sites) + old
    new_vaddr = (rx[3] + rx[5] + 7) & ~7
    new_off = new_vaddr - rx[3] + rx[2]
    if new_vaddr + len(table) > rw[3] & ~0xFFF or new_off + len(table) > rw[2]:
        sys.exit("no room for the new table (%d bytes) before the writable segment" % len(table))
    if any(d[new_off:new_off + len(table)]):
        sys.exit("padding after the read-only segment is not empty")
    d[new_off:new_off + len(table)] = table
    newsz = new_vaddr + len(table) - rx[3]
    struct.pack_into("<II", d, rx[0] + 16, newsz, newsz)          # p_filesz, p_memsz
    struct.pack_into("<iI", d, dt[DT_REL][0], DT_REL, new_vaddr)
    struct.pack_into("<iI", d, dt[DT_RELSZ][0], DT_RELSZ, len(table))
    struct.pack_into("<iI", d, dt[DT_RELCOUNT][0], DT_RELCOUNT, len(sites))

    # .rel.dyn section header (tools only)
    shstr = struct.unpack_from("<10I", d, e_shoff + e_shstrndx * e_shentsize)
    for i in range(e_shnum):
        o = e_shoff + i * e_shentsize
        sh = list(struct.unpack_from("<10I", d, o))
        name = d[shstr[4] + sh[0]: d.index(b"\0", shstr[4] + sh[0])]
        if name == b".rel.dyn":
            sh[3], sh[4], sh[5] = new_vaddr, new_off, len(table)
            struct.pack_into("<10I", d, o, *sh)
    del d[-8:]
    open(a.out, "wb").write(d)
    print("wrote %s: REL at 0x%x, %d RELATIVE + %d other entries" % (a.out, new_vaddr, len(sites), len(old) // 8))


if __name__ == "__main__":
    main()
