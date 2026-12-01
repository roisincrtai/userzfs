# Tests in macvm guests

Scripts for the Linux guests described in `doc/testing.md` (macvm `import`
of a cloud image, linked clones of `linux-base` at `clean`). They run on the
guest console; the userzfs source is shared read-only at `/mnt/macvm/userzfs`
and a writable folder at `/mnt/macvm/out` (`macvm share NAME add ...`).

| Script | Guest | What it does |
|---|---|---|
| `linux-devices.sh` | `uzfs-linux` with the golden `g-raidz1` vdevs attached as NBD disks (`/dev/vdb`–`vdd`) and a scratch disk (`/dev/vde`) | `rawdisk_exercise` on the scratch disk; userzfsd as an unprivileged user imports the pool from raw block devices; `zfs list` compared with native ZFS |
| `linux-server.sh` | `uzfs-linux` (same disks) | userzfsd serves the pool's volumes read-only over iSCSI (3260) and NBD (10809) |
| `linux-client.sh` | a second clone, `uzfs-lclient` (`SERVER=` the server's address) | open-iscsi discovery/login and the kernel NBD client read every volume; SHA-256 compared with native ZFS; read-only and refused writes checked |
