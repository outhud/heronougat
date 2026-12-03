#!/usr/bin/env python3
"""Private runtime variants of the owner's stock Adreno 130 driver for the zero-copy composer (HWC.md).

Each patch is one ARM instruction, checked against the known stock bytes first; unknown blobs are refused.
The stock file is never modified and no output goes into git (aosp/out/hero-stage6/blobs-hwc/).
  uid       oem_init: allow UID 1000 (SurfaceFlinger), as hwcomposer-herogpu/prepare-blob.py
  direct565 glTexImage2D(GL_DIRECT_TEXTURE_2D_QUALCOMM): keep the internal format the generic path
            computed (RGB565 = 4, RGBA8888 = 8, ...) instead of accepting only GL_RGBA / GL_LUMINANCE_ALPHA
  reserve=N EBI bytes reserved for gralloc ahead of the blob's own arena (stock 0x12c000); N must be an
            ARM immediate (8 bits rotated by an even amount)
  smireserve=N  the same for SMI (stock 0; kernel msm_hw3d.pool_smi_kb)
usage: patch-blob.py STOCK.so OUT.so PATCH...
"""
import hashlib
import struct
import sys
from pathlib import Path

STOCK_SHA256 = '997132b6c55dc36785a599d1d54652b58650e739f0c3c5314daf50483edea09e'


def arm_imm(value):
    for rot in range(16):
        v = ((value << (2 * rot)) | (value >> (32 - 2 * rot))) & 0xFFFFFFFF if rot else value
        if v < 256:
            return rot << 8 | v
    raise ValueError('%#x is not an ARM immediate' % value)


def patch(data, offset, expect, new, what):
    got = struct.unpack_from('<I', data, offset)[0]
    if got != expect:
        raise ValueError('%s: %#x holds %#010x, expected %#010x' % (what, offset, got, expect))
    struct.pack_into('<I', data, offset, new)
    print('%-10s %#07x %08x -> %08x' % (what, offset, expect, new))


def main(src, dst, patches):
    data = bytearray(Path(src).read_bytes())
    if hashlib.sha256(data).hexdigest() != STOCK_SHA256:
        sys.exit('unrecognized stock GLES library; refusing to patch')
    if Path(src).resolve() == Path(dst).resolve():
        sys.exit('output must differ from the stock library')
    for p in patches:
        if p == 'uid':
            # bl getuid; cmp r0,#1000; beq deny -> mov r0,r0
            if struct.unpack_from('<II', data, 0x10E70) != (0xEBFFFD5C, 0xE3500FFA):
                sys.exit('unexpected oem_init')
            patch(data, 0x10E78, 0x0A00003F, 0xE1A00000, 'uid')
        elif p == 'direct565':
            # direct branch: sub r0,r7,#0x1800; subs r0,r0,#0x108; moveq r0,#8; beq 27ac8
            if struct.unpack_from('<III', data, 0x27AA4) != (0xE2500F42, 0x03A00008, 0x0A000005):
                sys.exit('unexpected direct-texture branch')
            patch(data, 0x27AA0, 0xE2470B06, 0xEA000008, 'direct565')   # b 0x27ac8
        elif p.startswith('reserve='):
            n = int(p.split('=', 1)[1], 0)
            if n & 0xFFF or n < 0x12C000 or n > 0x700000:
                sys.exit('reserve must be page-aligned, 0x12c000..0x700000')
            # oem_init: mov r1,#0x12c000; ... str r1,[r8,#48]
            if struct.unpack_from('<I', data, 0x10B94)[0] != 0xE5881030:
                sys.exit('unexpected oem_init reserve store')
            patch(data, 0x10B88, 0xE3A0194B, 0xE3A01000 | arm_imm(n), 'reserve')
        elif p.startswith('smireserve='):
            n = int(p.split('=', 1)[1], 0)
            if n & 0xFFF or n > 0x600000:
                sys.exit('smireserve must be page-aligned, <= 0x600000')
            # oem_init: mov r1,#0; ... str r1,[r8,#68]
            if struct.unpack_from('<I', data, 0x10BEC)[0] != 0xE5881044:
                sys.exit('unexpected oem_init SMI reserve store')
            patch(data, 0x10BE0, 0xE3A01000, 0xE3A01000 | arm_imm(n), 'smireserve')
        else:
            sys.exit('unknown patch ' + p)
    Path(dst).write_bytes(data)
    Path(dst).chmod(0o644)
    print('%s sha256=%s' % (dst, hashlib.sha256(data).hexdigest()))


if __name__ == '__main__':
    if len(sys.argv) < 4:
        sys.exit(__doc__)
    main(sys.argv[1], sys.argv[2], sys.argv[3:])
