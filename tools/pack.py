#!/usr/bin/env python3
"""LTS boot image: zImage + appended DTB -> Android boot.img v0 (same header/addresses as the 3.4 images).
usage: pack.py BUILD_DIR RAMDISK OUT.img "cmdline"
  BUILD_DIR = m4/builds/<id> (zImage, hero.dtb). The DTB copy gets /chosen linux,initrd-start/-end for
  the ramdisk at 0x1a200000 (HBOOT's ramdisk_addr), in case HBOOT passes no ATAG_INITRD2; the
  decompressor's atags_to_fdt overrides them if it does. Also writes OUT.img.kernel (zImage+DTB) for QEMU.
  /chosen/rng-seed: 64 fresh bytes from the host's /dev/urandom per image (L9): the kernel credits a
  bootloader seed (random.trust_bootloader, default on), so crng is ready at once instead of 22-250 s
  later (getrandom() blocked; SSH needs it). The seed is never printed or kept. HERO_RNG_SEED=0 leaves it out
  (hero-art release images: their seed comes from a per-phone file on the SD card instead).
Layout proof: tools/lts/layout.py checks that kernel, DTB, decompressor and initrd do not overlap."""
import struct, sys, hashlib, subprocess, pathlib, shutil, tempfile, os
bd, rdp, out, cmdline = pathlib.Path(sys.argv[1]), sys.argv[2], sys.argv[3], sys.argv[4].encode()
BASE = 0x19200000; KA = BASE + 0x8000; RA = BASE + 0x01000000; SA = BASE + 0x00f00000; TA = BASE + 0x100; PS = 2048
rd = open(rdp, 'rb').read()
with tempfile.TemporaryDirectory() as td:
    dtb = pathlib.Path(td) / "hero.dtb"; shutil.copy(bd / "hero.dtb", dtb)
    subprocess.run(["fdtput", "-t", "x", str(dtb), "/chosen", "linux,initrd-start", "%x" % RA], check=True)
    subprocess.run(["fdtput", "-t", "x", str(dtb), "/chosen", "linux,initrd-end", "%x" % (RA + len(rd))], check=True)
    if os.environ.get("HERO_RNG_SEED", "1") != "0":   # 0: no seed (a published image would give every user the same one)
        seed = os.urandom(64)
        subprocess.run(["fdtput", "-t", "bx", str(dtb), "/chosen", "rng-seed"] + ["%02x" % c for c in seed], check=True)
    kern = open(bd / "zImage", 'rb').read() + dtb.read_bytes()
assert len(cmdline) < 512, "cmdline too long for boot.img v0"
def pad(b): return b + b'\0' * ((PS - len(b) % PS) % PS)
sha = hashlib.sha1()
for part in (kern, struct.pack('<I', len(kern)), rd, struct.pack('<I', len(rd)), b'', struct.pack('<I', 0)):
    sha.update(part)
hdr = b'ANDROID!' + struct.pack('<10I', len(kern), KA, len(rd), RA, 0, SA, TA, PS, 0, 0)
hdr += b'\0' * 16 + cmdline + b'\0' * (512 - len(cmdline)) + sha.digest() + b'\0' * 12
img = pad(hdr) + pad(kern) + pad(rd)
open(out, 'wb').write(img); open(out + ".kernel", 'wb').write(kern)
print("wrote %s: %d bytes (kernel=%d = zImage+dtb, ramdisk=%d)" % (out, len(img), len(kern), len(rd)))
print("kernel_addr=0x%08x ramdisk_addr=0x%08x tags_addr=0x%08x initrd 0x%08x-0x%08x" % (KA, RA, TA, RA, RA + len(rd)))
print("cmdline=%r" % cmdline.decode())
