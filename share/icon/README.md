# UserZFS icons

Twenty original vector icon designs for the UserZFS app (1024×1024 SVG,
macOS icon grid: 824×824 squircle at 100,100, corner radius 185). Each one
carries the UserZFS wordmark. `preview.png` and `preview.html` show them
side by side.

The app icon is **`userzfs-icon-10-hexagon-pool.svg`**. The app build renders it into
`UserZFS.app/Contents/Resources/AppIcon.icns` with `make-icns.sh` (macOS's
own `sips` and `iconutil`). Another design can be selected with the CMake
cache variable `USERZFS_ICON`:

```bash
USERZFS_ICON=share/icon/userzfs-icon-14-snapshot-timeline.svg scripts/macos/build.sh
```

| # | File |
|---|---|
| 1 | userzfs-icon-01-stacked-disks.svg |
| 2 | userzfs-icon-02-z-pool.svg |
| 3 | userzfs-icon-03-merkle-tree.svg |
| 4 | userzfs-icon-04-snapshot-shutter.svg |
| 5 | userzfs-icon-05-shield-disk.svg |
| 6 | userzfs-icon-06-copy-on-write.svg |
| 7 | userzfs-icon-07-layered-z.svg |
| 8 | userzfs-icon-08-user-disk.svg |
| 9 | userzfs-icon-09-terminal.svg |
| 10 | userzfs-icon-10-hexagon-pool.svg (app icon) |
| 11 | userzfs-icon-11-platter-z.svg |
| 12 | userzfs-icon-12-datasets.svg |
| 13 | userzfs-icon-13-storage-cube.svg |
| 14 | userzfs-icon-14-snapshot-timeline.svg |
| 15 | userzfs-icon-15-drop-z.svg |
| 16 | userzfs-icon-16-vault.svg |
| 17 | userzfs-icon-17-raidz.svg |
| 18 | userzfs-icon-18-block-pointers.svg |
| 19 | userzfs-icon-19-minimal-z.svg |
| 20 | userzfs-icon-20-served-disk.svg |
