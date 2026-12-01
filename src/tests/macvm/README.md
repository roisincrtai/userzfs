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
| `linux-write-server.sh` | `uzfs-linux` with four blank disks attached as NBD disks (`/dev/vdf`–`vdi`) | userzfsd (unprivileged, group `disk`) runs `zpool create wz raidz1` on the raw devices and `zfs create -V`, exports, re-imports read-write and serves `wz/ext4` over iSCSI and `wz/nbd` over NBD, both writable; `stop` exports the pool |
| `linux-write-client.sh` | `uzfs-lclient` | open-iscsi: mkfs.ext4 on the LUN, fill it, fsck and verify every file after a fresh login; kernel NBD client: direct-I/O writes read back after reconnecting; records both volumes' SHA-256 for `check-written.sh` on the disk images |
| `stage-macos.sh` / `macos-run-tests.sh` | build machine / a macOS guest | stage a build with its test data; run the unit and product suites as an ordinary user |
| `macos-raw-server.sh` | a macOS guest with four blank disks (`DEVS=`) | userzfsd as an ordinary user (disks through `authopen`) creates a raidz1 pool, re-imports it and serves iSCSI and NBD with Bonjour |
| `macos-native-import.sh` | a macOS guest with the disks of a pool made by `golden/make-native-shared.sh` in `zfs-ref` | finds the pool (GPT partitions), imports it read-write, checks the volume and snapshot against Linux, writes, snapshots, scrubs, exports; `golden/verify-native-shared.sh` then checks it natively |
