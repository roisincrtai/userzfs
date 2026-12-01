#!/bin/bash
# verify-native-shared.sh — stock OpenZFS checks the pool nz after userzfs
# imported, wrote, snapshotted and exported it in another guest
# (macos-native-import.sh): zdb with leak check, import, volume and snapshot
# SHA-256 against what userzfs recorded, scrub, native snapshot destroys and
# a second zdb.  Run as root in the zfs-ref guest with the pool's disks.
#
#   verify-native-shared.sh SHAFILE
set -uo pipefail
SHAS=${1:?usage: verify-native-shared.sh SHAFILE}
fail=0
ok()  { echo "ok   - $1"; }
bad() { echo "FAIL - $1"; fail=1; }
zpool list nz > /dev/null 2>&1 && zpool export nz
leaks() { zdb -e -bcc nz 2>&1 | grep -q "No leaks (block sum matches space maps exactly)"; }
leaks && ok "zdb -bcc: no leaks (as userzfs left it)" || bad "zdb leak check"
if ! zpool import -N nz; then bad "import"; echo "verify-native-shared done (1)"; exit 1; fi
ok "native import"
zfs set snapdev=visible nz/vol
udevadm settle
for name in $(awk '{print $2}' "$SHAS"); do
    want=$(awk -v n="$name" '$2==n{print $1}' "$SHAS")
    got=$(sha256sum < "/dev/zvol/$name" | cut -d' ' -f1)
    [[ "$got" == "$want" ]] && ok "$name matches what userzfs wrote" || bad "$name: $got != $want"
done
zpool scrub -w nz
zpool status nz | grep -q "scrub repaired 0B.* 0 errors" && ok "native scrub clean" || bad "native scrub"
zpool status -x nz | grep -q healthy && ok "pool healthy" || bad "pool not healthy"
for s in $(zfs list -H -o name -t snapshot -r nz); do
    udevadm settle
    zfs destroy "$s" && ok "native destroy of $s" || bad "native destroy of $s"
done
zpool sync nz
for _ in 1 2 3 4 5 6 7 8 9 10; do udevadm settle; zpool export nz 2>/dev/null && break; sleep 1; done
leaks && ok "zdb -bcc after native destroys: no leaks" || bad "zdb leak check after destroys"
echo "verify-native-shared done ($fail)"
