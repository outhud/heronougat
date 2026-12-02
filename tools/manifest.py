#!/usr/bin/env python3
"""manifest.py DIR: one line per file, symlink and directory under DIR, sorted:
   <relative path>\t<f|l|d>\t<octal mode>\t<sha1 of the content | symlink target | ->
hero-art D93: make-images.sh writes the staged /system's manifest; tools/dev-sync.sh compares it with the manifest of
what the SD card's system.img holds and pushes only the differences."""
import hashlib, os, stat, sys

root = sys.argv[1]
rows = []
for d, dirs, files in os.walk(root):
    for name in sorted(dirs) + sorted(files):
        p = os.path.join(d, name); rel = os.path.relpath(p, root); st = os.lstat(p)
        if stat.S_ISLNK(st.st_mode):
            rows.append((rel, "l", "%o" % stat.S_IMODE(st.st_mode), os.readlink(p)))
        elif stat.S_ISDIR(st.st_mode):
            rows.append((rel, "d", "%o" % stat.S_IMODE(st.st_mode), "-"))
        else:
            h = hashlib.sha1()
            with open(p, "rb") as f:
                for b in iter(lambda: f.read(1 << 20), b""):
                    h.update(b)
            rows.append((rel, "f", "%o" % stat.S_IMODE(st.st_mode), h.hexdigest()))
for r in sorted(rows):
    print("\t".join(r))
