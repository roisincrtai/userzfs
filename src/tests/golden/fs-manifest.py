#!/usr/bin/env python3
# fs-manifest.py — the manifest of mounted ZFS filesystems, in the format
# mkpool --fs-manifest prints (tests/tools/mkpool_fs.cpp):
#
#   DATASET:/PATH TYPE PERM UID GID NLINK SIZE MTIME CONTENT XATTRS
#
# tab separated, sorted.  CONTENT is the SHA-256 of a regular file, the
# target of a symbolic link, else "-".  XATTRS lists name=sha256 for each
# user xattr (the "user." prefix removed), sorted, comma separated, or "-".
#
#   fs-manifest.py DATASET=MOUNTPOINT ...
# A DATASET of the form fs@snap is read from MOUNTPOINT/.zfs/snapshot/snap.
import hashlib
import os
import stat
import sys


def xattrs(path):
    out = []
    try:
        names = os.listxattr(path, follow_symlinks=False)
    except OSError:
        return "-"
    for n in names:
        if not n.startswith("user."):
            continue
        v = os.getxattr(path, n, follow_symlinks=False)
        out.append(n[5:] + "=" + hashlib.sha256(v).hexdigest())
    out.sort()
    return ",".join(out) if out else "-"


def walk(ds, top, rel, lines):
    d = os.path.join(top, rel) if rel else top
    for name in os.listdir(d):
        if not rel and name == ".zfs":
            continue
        p = os.path.join(d, name)
        st = os.lstat(p)
        m = st.st_mode
        if stat.S_ISREG(m):
            t = "f"
            h = hashlib.sha256()
            with open(p, "rb") as f:
                for chunk in iter(lambda: f.read(1 << 20), b""):
                    h.update(chunk)
            content = h.hexdigest()
        elif stat.S_ISDIR(m):
            t, content = "d", "-"
        elif stat.S_ISLNK(m):
            t, content = "l", os.readlink(p)
        elif stat.S_ISCHR(m):
            t, content = "c", "-"
        elif stat.S_ISBLK(m):
            t, content = "b", "-"
        elif stat.S_ISFIFO(m):
            t, content = "p", "-"
        else:
            t, content = "s", "-"
        size = st.st_size if t in "fld" else 0
        r = (rel + "/" + name) if rel else name
        lines.append("\t".join([ds + ":/" + r, t, "%04o" % stat.S_IMODE(m), str(st.st_uid), str(st.st_gid),
                                str(st.st_nlink), str(size), str(int(st.st_mtime)), content, xattrs(p)]))
        if t == "d":
            walk(ds, top, r, lines)


def main():
    lines = []
    for arg in sys.argv[1:]:
        ds, mp = arg.split("=", 1)
        if "@" in ds:
            mp = os.path.join(mp, ".zfs", "snapshot", ds.split("@", 1)[1])
        walk(ds, mp, "", lines)
    lines.sort()
    sys.stdout.write("".join(l + "\n" for l in lines))


if __name__ == "__main__":
    main()
