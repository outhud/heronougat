#!/usr/bin/env python3
"""textrel-fix.py IN OUT : let Android 7.1's linker load an old ARM shared library that has text relocations.

HTC's libOmxMpeg4Dec.so (Android 2.1) carries DT_TEXTREL: 29 R_ARM_RELATIVE relocations point into its first,
read-only LOAD segment (function pointer tables in .rodata). Nougat's linker refuses such libraries
("has text relocations") for current target SDKs. This makes the first LOAD segment writable (PF_W added to R+X)
and turns the DT_TEXTREL entry into DT_DEBUG (a harmless entry the linker only writes its r_debug pointer into), so
the linker maps that segment writable and applies the relocations normally. Nothing else changes.
Refuses anything but a 32-bit little-endian ARM ELF shared object with exactly one DT_TEXTREL and only
R_ARM_RELATIVE / R_ARM_ABS32 relocations (no others need writing) in the read-only segment.
"""
import struct, sys

PT_LOAD, PT_DYNAMIC, PF_W = 1, 2, 2
DT_NULL, DT_REL, DT_RELSZ, DT_TEXTREL, DT_DEBUG, DT_JMPREL, DT_PLTRELSZ = 0, 17, 18, 22, 21, 23, 2


def main(src, dst):
    d = bytearray(open(src, 'rb').read())
    if d[:4] != b'\x7fELF' or d[4] != 1 or d[5] != 1:
        sys.exit('not a 32-bit little-endian ELF')
    e_type, e_machine = struct.unpack_from('<HH', d, 16)
    if e_type != 3 or e_machine != 40:
        sys.exit('not an ARM shared object')
    phoff, = struct.unpack_from('<I', d, 28)
    phentsize, phnum = struct.unpack_from('<HH', d, 42)
    phs = [(phoff + i * phentsize,) + struct.unpack_from('<8I', d, phoff + i * phentsize) for i in range(phnum)]
    loads = [p for p in phs if p[1] == PT_LOAD]
    dyn = [p for p in phs if p[1] == PT_DYNAMIC]
    if not loads or len(dyn) != 1:
        sys.exit('unexpected program headers')
    ro = loads[0]
    ro_lo, ro_hi = ro[3], ro[3] + ro[6]           # p_vaddr, p_vaddr + p_memsz
    _, _, doff, _, _, dsz, _, _, _ = dyn[0]
    tags, textrel_at = {}, []
    for o in range(doff, doff + dsz, 8):
        tag, val = struct.unpack_from('<iI', d, o)
        if tag == DT_NULL:
            break
        if tag == DT_TEXTREL:
            textrel_at.append(o)
        tags.setdefault(tag, val)
    if len(textrel_at) != 1:
        sys.exit('expected exactly one DT_TEXTREL, found %d' % len(textrel_at))

    def vaddr_to_off(v):
        for p in loads:
            if p[3] <= v < p[3] + p[5]:            # within p_filesz
                return p[2] + v - p[3]
        sys.exit('address 0x%x not in a LOAD segment' % v)

    n_ro = 0
    for base_tag, size_tag in ((DT_REL, DT_RELSZ), (DT_JMPREL, DT_PLTRELSZ)):
        if base_tag not in tags:
            continue
        off = vaddr_to_off(tags[base_tag])
        for o in range(off, off + tags[size_tag], 8):
            r_off, r_info = struct.unpack_from('<II', d, o)
            if ro_lo <= r_off < ro_hi:
                if r_info & 0xff not in (2, 23):   # R_ARM_ABS32, R_ARM_RELATIVE
                    sys.exit('relocation type %d at 0x%x in the read-only segment' % (r_info & 0xff, r_off))
                n_ro += 1
    struct.pack_into('<I', d, ro[0] + 24, ro[7] | PF_W)          # p_flags
    struct.pack_into('<i', d, textrel_at[0], DT_DEBUG)
    open(dst, 'wb').write(d)
    print('%s: first LOAD segment made writable (%d relocations in it), DT_TEXTREL -> DT_DEBUG' % (dst, n_ro))


if __name__ == '__main__':
    if len(sys.argv) != 3:
        sys.exit(__doc__)
    main(sys.argv[1], sys.argv[2])
