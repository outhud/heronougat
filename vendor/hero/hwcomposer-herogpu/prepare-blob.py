#!/usr/bin/env python3
"""Make a private runtime copy of the owner's stock driver for SurfaceFlinger.

The stock oem_init explicitly refuses UID 1000, independently of device access.
Remove just that conditional branch in the known ERE27 build. Do not change the
original, process credentials, device permissions, or any other driver checks.
"""
import hashlib
from pathlib import Path
import struct
import sys

STOCK_SHA256 = '997132b6c55dc36785a599d1d54652b58650e739f0c3c5314daf50483edea09e'
BRANCH_OFFSET = 0x10E78

def prepare(source, destination):
    data = bytearray(Path(source).read_bytes())
    if hashlib.sha256(data).hexdigest() != STOCK_SHA256:
        raise ValueError('unrecognized stock GLES library; refusing to patch')
    # oem_init: bl getuid; cmp r0,#1000; beq deny -> mov r0,r0 (ARMv6 NOP).
    if struct.unpack_from('<III', data, BRANCH_OFFSET - 8) != (0xEBFFFD5C, 0xE3500FFA, 0x0A00003F):
        raise ValueError('unexpected oem_init UID check')
    struct.pack_into('<I', data, BRANCH_OFFSET, 0xE1A00000)
    if Path(source).resolve() == Path(destination).resolve():
        raise ValueError('destination must differ from the original stock library')
    Path(destination).write_bytes(data)
    Path(destination).chmod(0o644)
    print('private GPU runtime copy sha256=' + hashlib.sha256(data).hexdigest())

if __name__ == '__main__':
    if len(sys.argv) != 3:
        sys.exit('usage: prepare-blob.py STOCK.so PRIVATE-RUNTIME.so')
    prepare(*sys.argv[1:])
