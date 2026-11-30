# nbd-server — NBD server

`src/nbd-server/` serves block devices over the Network Block Device
protocol, written from the public NBD protocol document. With it, VMs run
directly on userzfs volumes:

- QEMU (`-drive file=nbd://host:10809/vm1`);
- macOS Virtualization.framework (network block device storage attachments,
  as used by macvm);
- Linux `nbd-client`.

It runs inside userzfsd next to the iSCSI target and smbfs.

## Protocol coverage

| Area | Supported |
|---|---|
| Negotiation | fixed newstyle; `NO_ZEROES`; options EXPORT_NAME, ABORT, LIST, INFO, GO (info NAME, DESCRIPTION, BLOCK_SIZE), STRUCTURED_REPLY, LIST_META_CONTEXT, SET_META_CONTEXT, EXTENDED_HEADERS; unknown options answer ERR_UNSUP |
| TLS | STARTTLS answers ERR_UNSUP until TLS lands (M5) |
| Transmission | READ, WRITE, DISC, FLUSH, TRIM, CACHE, WRITE_ZEROES (NO_HOLE, FAST_ZERO), BLOCK_STATUS (REQ_ONE); FUA on writes, trims and zeroing; DF accepted |
| Replies | simple; structured (OFFSET_DATA, NONE, ERROR, BLOCK_STATUS); extended headers (64-bit requests and replies, BLOCK_STATUS_EXT) |
| Metadata | `base:allocation` (hole and zero flags) |
| Flags | HAS_FLAGS, READ_ONLY, SEND_FLUSH, SEND_FUA, SEND_TRIM, SEND_WRITE_ZEROES, SEND_DF, SEND_CACHE, SEND_FAST_ZERO (when the backend can deallocate), CAN_MULTI_CONN |
| Listeners | TCP (default port 10809) and an optional Unix socket (`nbd+unix`) |
| Limits | 32 MiB per READ/WRITE (advertised as the maximum block size) |

## Backends

| Backend | Behaviour |
|---|---|
| `ram` | sparse memory (64 KiB chunks allocated on first write); trim and zeroing deallocate; block status reports holes |
| `file` | image file, created sparse at the configured size when missing. Flush uses `F_FULLFSYNC` (macOS) or `fdatasync`; trim and zeroing punch holes (`F_PUNCHHOLE` / `FALLOC_FL_PUNCH_HOLE`); block status uses `SEEK_DATA`/`SEEK_HOLE` |
| `volume` | a ZFS volume through libuserzfs: read-only in M2, read-write with the zero-copy path in M5 |

Data moves with gather writes (`sendmsg`/`writev`): the reply header and the
data buffer go out in one call without being copied together. With the
volume backend, reads hand out cached buffer references directly
([../architecture.md](../architecture.md#zero-copy-data-path)).

## Configuration

The `nbd` section of `userzfs.yaml`:

```yaml
nbd:
  enabled: true
  listen: {address: 0.0.0.0, port: 10809}
  unix_socket: /var/run/userzfs/nbd.sock   # optional
  exports:
    - name: vm1
      backend: volume
      volume: tank/vols/vm1
    - name: scratch
      backend: file
      path: /var/lib/userzfs/disks/scratch.img
      size: 20G
```

`userzfs_cli nbd status` lists the exports, their state, connections and
traffic.

## Tests

- **`src/tests/product/cases/nbd.sh`:** drives the server with `nbd_probe`
  (`src/tests/tools/`), covering:
  - every option and command;
  - simple, structured and extended modes;
  - read-only exports, error cases, and the Unix socket.
- **Interop:** when standard clients are installed (`nbdinfo`, `qemu-img`),
  the case also uses them as independent clients. It writes 64 MiB with
  `qemu-img` and reads it back.
