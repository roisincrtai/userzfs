#!/usr/bin/env python3
"""smb_client.py — drives userzfsd's SMB server with the smbprotocol client.

    smb_client.py HOST PORT USER PASSWORD [SHARE] [RO_SHARE]
    smb_client.py HOST PORT USER PASSWORD --guest      (server has guest_ok)
    smb_client.py HOST PORT USER PASSWORD --encrypt    (server has require_encryption)

Prints one "ok"/"FAIL" line per check and a summary; exits 1 on failure.
Needs the smbprotocol package (a pure-Python SMB2/3 client).
"""

import os
import struct
import sys
import threading
import time
import traceback
import uuid

from smbprotocol.connection import Ciphers, Connection, Dialects, SigningAlgorithms
from smbprotocol.exceptions import SMBResponseException
from smbprotocol.open import (CreateDisposition, CreateOptions, FilePipePrinterAccessMask, ImpersonationLevel,
                              LockFlags, Open, ShareAccess, SMB2LockElement)
from smbprotocol.change_notify import CompletionFilter, FileSystemWatcher
from smbprotocol.session import Session
from smbprotocol.tree import TreeConnect
import smbclient
import smbclient.shutil

HOST, PORT, USER, PASSWORD = sys.argv[1], int(sys.argv[2]), sys.argv[3], sys.argv[4]
MODE = sys.argv[5] if len(sys.argv) > 5 and sys.argv[5].startswith("--") else ""
SHARE = sys.argv[5] if len(sys.argv) > 5 and not MODE else "share"
RO_SHARE = sys.argv[6] if len(sys.argv) > 6 and not MODE else "ro"

PASS = 0
FAIL = 0


def ok(desc):
    global PASS
    PASS += 1
    print("ok   - " + desc, flush=True)


def bad(desc, detail=""):
    global FAIL
    FAIL += 1
    print("FAIL - " + desc + (("\n       " + detail) if detail else ""), flush=True)


def check(desc, cond, detail=""):
    if cond:
        ok(desc)
    else:
        bad(desc, detail)


def status_of(fn):
    """Runs fn; returns None on success or the NTSTATUS of the SMB error."""
    try:
        fn()
        return None
    except SMBResponseException as e:
        return e.status
    except OSError as e:
        if getattr(e, "ntstatus", None) is not None:
            return e.ntstatus
        inner = e.__cause__ or e.__context__
        if isinstance(inner, SMBResponseException):
            return inner.status
        return ("oserror", e.errno)


def run(desc, fn):
    try:
        fn()
        ok(desc)
    except Exception as e:
        bad(desc, "%s: %s" % (type(e).__name__, e) + "\n" + traceback.format_exc(limit=3))


DIALECTS = [("2.0.2", Dialects.SMB_2_0_2), ("2.1", Dialects.SMB_2_1_0), ("3.0", Dialects.SMB_3_0_0),
            ("3.0.2", Dialects.SMB_3_0_2), ("3.1.1", Dialects.SMB_3_1_1)]


def session(dialect=Dialects.SMB_3_1_1, encrypt=False, ciphers=None, signs=None, user=USER, password=PASSWORD):
    c = Connection(uuid.uuid4(), HOST, PORT)
    c.connect(dialect, preferred_encryption_algos=ciphers, preferred_signing_algos=signs)
    s = Session(c, user, password, require_encryption=encrypt)
    s.connect()
    return c, s


def roundtrip(c, s, share=SHARE, size=200000, secure_negotiate=True):
    t = TreeConnect(s, r"\\%s\%s" % (HOST, share))
    t.connect(require_secure_negotiate=secure_negotiate)
    name = "rt-%s.bin" % uuid.uuid4().hex[:8]
    f = Open(t, name)
    f.create(ImpersonationLevel.Impersonation, FilePipePrinterAccessMask.GENERIC_READ |
             FilePipePrinterAccessMask.GENERIC_WRITE | FilePipePrinterAccessMask.DELETE, 0,
             ShareAccess.FILE_SHARE_READ, CreateDisposition.FILE_OVERWRITE_IF,
             CreateOptions.FILE_NON_DIRECTORY_FILE | CreateOptions.FILE_DELETE_ON_CLOSE)
    data = os.urandom(size)
    chunk = min(c.max_write_size, c.max_read_size)
    for off in range(0, size, chunk):
        f.write(data[off:off + chunk], off)
    back = b"".join(f.read(off, min(chunk, size - off)) for off in range(0, size, chunk))
    f.close()
    t.disconnect()
    return back == data


def finish():
    print("# smb_client: %d passed, %d failed" % (PASS, FAIL))
    sys.exit(1 if FAIL else 0)


if MODE == "--guest":
    def guest():
        c = Connection(uuid.uuid4(), HOST, PORT, require_signing=False)
        c.connect(Dialects.SMB_3_1_1)
        s = Session(c, "visitor", "anything", require_encryption=False)
        s.connect()
        assert roundtrip(c, s, secure_negotiate=False), "data mismatch"
    run("unknown user gets a guest session with share access", guest)
    finish()

if MODE == "--encrypt":
    st = status_of(lambda: session(Dialects.SMB_2_1_0))
    check("SMB 2.1 session is refused when encryption is required", st == 0xC0000022, "status %r" % (st,))

    def enc():
        c, s = session(Dialects.SMB_3_1_1)
        assert s.encrypt_data, "server did not demand encryption"
        assert roundtrip(c, s, size=1 << 20), "data mismatch"
    run("SMB 3.1.1 session is encrypted by server policy", enc)

    def enc30():
        c, s = session(Dialects.SMB_3_0_0)
        assert s.encrypt_data
        assert roundtrip(c, s), "data mismatch"
    run("SMB 3.0 session is encrypted by server policy (AES-128-CCM)", enc30)
    st = status_of(lambda: session(user="nobody", password="x"))
    check("guest logons are refused when encryption is required", st is not None, "status %r" % (st,))
    finish()

# ---------------------------------------------------------------------------
# SMB1 multi-protocol negotiate upgrade


def smb1_upgrade():
    import socket
    dialects = b"".join(b"\x02" + d + b"\x00" for d in (b"NT LM 0.12", b"SMB 2.002", b"SMB 2.???"))
    hdr = b"\xffSMB" + bytes([0x72]) + bytes(4) + bytes([0x18]) + struct.pack("<H", 0xc853) + bytes(20)
    msg = hdr + b"\x00" + struct.pack("<H", len(dialects)) + dialects
    sk = socket.create_connection((HOST, PORT), timeout=10)
    sk.sendall(struct.pack(">I", len(msg)) + msg)
    n = struct.unpack(">I", sk.recv(4))[0] & 0xffffff
    data = b""
    while len(data) < n:
        data += sk.recv(n - len(data))
    sk.close()
    assert data[:4] == b"\xfeSMB", data[:4]
    assert struct.unpack("<H", data[64 + 4:64 + 6])[0] == 0x02FF, "dialect %x" % struct.unpack("<H", data[68:70])[0]
run("SMB1 NEGOTIATE with SMB2 dialects is answered with SMB2 (dialect 0x02FF)", smb1_upgrade)

# ---------------------------------------------------------------------------
# dialects, signing and encryption

for name, d in DIALECTS:
    def t1(d=d):
        c, s = session(d)
        assert c.dialect == d, "negotiated %x" % c.dialect
        assert s.signing_required, "signing not active"
        assert roundtrip(c, s), "data mismatch"
        s.disconnect()
        c.disconnect()
    run("SMB %s: NTLMv2 session, signed I/O round trip" % name, t1)

for name, d in DIALECTS[2:]:
    def t2(d=d):
        c, s = session(d, encrypt=True)
        assert s.encrypt_data, "encryption not active"
        assert roundtrip(c, s, size=3 * 1024 * 1024), "data mismatch"
        s.disconnect()
        c.disconnect()
    run("SMB %s: encrypted session round trip (3 MiB)" % name, t2)

for cname, cid in [("AES-128-CCM", Ciphers.AES_128_CCM), ("AES-128-GCM", Ciphers.AES_128_GCM),
                   ("AES-256-CCM", Ciphers.AES_256_CCM), ("AES-256-GCM", Ciphers.AES_256_GCM)]:
    def t3(cid=cid):
        c, s = session(encrypt=True, ciphers=[cid])
        assert c.cipher_id == cid, "cipher %s" % c.cipher_id
        assert roundtrip(c, s, size=1024 * 1024), "data mismatch"
        s.disconnect()
        c.disconnect()
    run("SMB 3.1.1 encryption with %s" % cname, t3)

for sname, sid in [("AES-GMAC", SigningAlgorithms.AES_GMAC), ("AES-CMAC", SigningAlgorithms.AES_CMAC),
                   ("HMAC-SHA256", SigningAlgorithms.HMAC_SHA256)]:
    def t4(sid=sid):
        c, s = session(signs=[sid])
        assert c.signing_algorithm_id == sid, "signing algorithm %s" % c.signing_algorithm_id
        assert roundtrip(c, s), "data mismatch"
        s.disconnect()
        c.disconnect()
    run("SMB 3.1.1 signing with %s" % sname, t4)

st = status_of(lambda: session(password="wrong-password"))
check("wrong password is refused (STATUS_LOGON_FAILURE)", st == 0xC000006D, "status %r" % (st,))
st = status_of(lambda: session(user="nobody", password="x"))
check("unknown user is refused without guest access", st == 0xC000006D, "status %r" % (st,))


def bad_share():
    c, s = session()
    t = TreeConnect(s, r"\\%s\nosuchshare" % HOST)
    t.connect()
st = status_of(bad_share)
check("unknown share gives STATUS_BAD_NETWORK_NAME", st == 0xC00000CC, "status %r" % (st,))

# ---------------------------------------------------------------------------
# file operations through the high-level client (3.1.1, encrypted)

smbclient.ClientConfig(username=USER, password=PASSWORD)
smbclient.register_session(HOST, username=USER, password=PASSWORD, port=PORT, encrypt=True)
R = r"\\%s\%s" % (HOST, SHARE)
K = {"port": PORT}
base = R + "\\e2e-" + uuid.uuid4().hex[:6]


def p(*parts):
    return "\\".join([base] + list(parts))


run("mkdir / makedirs", lambda: (smbclient.mkdir(base, **K), smbclient.makedirs(p("a", "b", "c"), **K)))
big = os.urandom(20 * 1024 * 1024 + 12345)


def write_big():
    with smbclient.open_file(p("big.bin"), mode="wb", **K) as f:
        f.write(big)
    with smbclient.open_file(p("big.bin"), mode="rb", **K) as f:
        assert f.read() == big, "content differs"
run("write and read back a 20 MiB file (large MTU, credits)", write_big)
check("stat size of the big file", smbclient.stat(p("big.bin"), **K).st_size == len(big))


def small_files():
    for i in range(40):
        with smbclient.open_file(p("a", "f%02d.txt" % i), mode="w", **K) as f:
            f.write("file %d\n" % i)
run("create 40 small files", small_files)
names = smbclient.listdir(p("a"), **K)
check("listdir shows 40 files and a directory", len(names) == 41 and "b" in names, str(names))
check("listdir with a wildcard pattern", sorted(smbclient.listdir(p("a"), search_pattern="f1?.txt", **K)) ==
      ["f%02d.txt" % i for i in range(10, 20)])
entries = {e.name: e for e in smbclient.scandir(p("a"), **K)}
check("scandir reports directories and files", entries["b"].is_dir() and entries["f05.txt"].is_file())
check("stat of a small file", smbclient.stat(p("a", "f05.txt"), **K).st_size == 7)
check("case-insensitive lookup", smbclient.path.exists(p("A", "F05.TXT"), **K))


def renames():
    smbclient.rename(p("a", "f00.txt"), p("a", "renamed.txt"), **K)
    assert smbclient.path.exists(p("a", "renamed.txt"), **K)
    assert not smbclient.path.exists(p("a", "f00.txt"), **K)
    smbclient.rename(p("a", "f01.txt"), p("a", "b", "moved.txt"), **K)
    assert smbclient.path.exists(p("a", "b", "moved.txt"), **K)
run("rename within and across directories", renames)
st = status_of(lambda: smbclient.rename(p("a", "f02.txt"), p("a", "f03.txt"), **K))
check("rename onto an existing name fails without replace", st is not None, "status %r" % (st,))


def replace():
    smbclient.replace(p("a", "f02.txt"), p("a", "f03.txt"), **K)
    with smbclient.open_file(p("a", "f03.txt"), **K) as f:
        assert f.read() == "file 2\n"
run("replace an existing file", replace)
run("rename a directory with files in it", lambda: smbclient.rename(p("a", "b"), p("a", "bb"), **K))
check("files follow the renamed directory", smbclient.path.exists(p("a", "bb", "moved.txt"), **K))
run("remove a file", lambda: smbclient.remove(p("a", "f04.txt"), **K))
check("removed file is gone", not smbclient.path.exists(p("a", "f04.txt"), **K))
st = status_of(lambda: smbclient.rmdir(p("a"), **K))
check("rmdir of a non-empty directory fails (DIRECTORY_NOT_EMPTY)", st == 0xC0000101, "status %r" % (st,))


def truncate():
    smbclient.truncate(p("a", "f05.txt"), 3, **K)
    assert smbclient.stat(p("a", "f05.txt"), **K).st_size == 3
    smbclient.truncate(p("a", "f05.txt"), 10000, **K)
    with smbclient.open_file(p("a", "f05.txt"), mode="rb", **K) as f:
        d = f.read()
    assert d[:3] == b"fil" and d[3:] == b"\0" * 9997
run("truncate and extend (end of file)", truncate)


def times():
    smbclient.utime(p("a", "f06.txt"), times=(1000000000, 1200000000), **K)
    s = smbclient.stat(p("a", "f06.txt"), **K)
    assert int(s.st_mtime) == 1200000000 and int(s.st_atime) == 1000000000, (s.st_mtime, s.st_atime)
run("set and read back access/write times", times)


def hardlink():
    smbclient.link(p("a", "f07.txt"), p("a", "hard.txt"), **K)
    s = smbclient.stat(p("a", "hard.txt"), **K)
    assert s.st_nlink == 2, s.st_nlink
    assert s.st_ino == smbclient.stat(p("a", "f07.txt"), **K).st_ino
run("hard link shares the file id and link count", hardlink)


def xattrs():
    smbclient.setxattr(p("a", "f08.txt"), b"user.colour", b"blue", **K)
    smbclient.setxattr(p("a", "f08.txt"), b"user.size", b"large", **K)
    assert smbclient.getxattr(p("a", "f08.txt"), b"user.colour", **K) == b"blue"
    names = sorted(smbclient.listxattr(p("a", "f08.txt"), **K))
    assert names == [b"user.colour", b"user.size"], names
    smbclient.removexattr(p("a", "f08.txt"), b"user.size", **K)
    assert smbclient.listxattr(p("a", "f08.txt"), **K) == [b"user.colour"]
run("extended attributes: set, get, list, remove", xattrs)


def streams():
    with smbclient.open_file(p("a", "f09.txt") + ":meta", mode="wb", **K) as f:
        f.write(b"stream data")
    with smbclient.open_file(p("a", "f09.txt") + ":meta", mode="rb", **K) as f:
        assert f.read() == b"stream data"
    names = sorted(s.name for s in smbclient.liststreams(p("a", "f09.txt"), **K))
    assert names == ["::$DATA", ":meta:$DATA"], names
    with smbclient.open_file(p("a", "f09.txt"), mode="rb", **K) as f:
        assert f.read() == b"file 9\n"
    smbclient.remove(p("a", "f09.txt") + ":meta", **K)
    names = [s.name for s in smbclient.liststreams(p("a", "f09.txt"), **K)]
    assert names == ["::$DATA"], names
run("alternate data streams: write, read, list, delete", streams)


def server_copy():
    smbclient.shutil.copyfile(p("big.bin"), p("copy.bin"), **K)
    with smbclient.open_file(p("copy.bin"), mode="rb", **K) as f:
        assert f.read() == big
run("server-side copy (FSCTL_SRV_COPYCHUNK_WRITE) of 20 MiB", server_copy)


def volume():
    v = smbclient.stat_volume(R, **K)
    assert v.total_size > 0 and v.caller_available_size > 0
run("volume size information", volume)


def readonly():
    st = status_of(lambda: smbclient.open_file(r"\\%s\%s\x.txt" % (HOST, RO_SHARE), mode="w", **K).close())
    assert st in (0xC0000022, 0xC00000A2), "status %r" % (st,)
    assert smbclient.listdir(r"\\%s\%s" % (HOST, RO_SHARE), **K) is not None
run("read-only share refuses writes and allows listing", readonly)

run("rmtree removes the test tree", lambda: smbclient.shutil.rmtree(base, **K))
check("test tree is gone", not smbclient.path.exists(base, **K))

# ---------------------------------------------------------------------------
# low-level: share modes, locks, change notify, security descriptor, srvsvc

c, s = session(Dialects.SMB_3_1_1)
t = TreeConnect(s, r"\\%s\%s" % (HOST, SHARE))
t.connect()
RW = FilePipePrinterAccessMask.GENERIC_READ | FilePipePrinterAccessMask.GENERIC_WRITE


def open_file(name, access=RW, share=ShareAccess.FILE_SHARE_READ | ShareAccess.FILE_SHARE_WRITE,
              disp=CreateDisposition.FILE_OPEN_IF, options=CreateOptions.FILE_NON_DIRECTORY_FILE):
    f = Open(t, name)
    f.create(ImpersonationLevel.Impersonation, access, 0, share, disp, options)
    return f


lockfile = "lock-%s.bin" % uuid.uuid4().hex[:6]
f1 = open_file(lockfile)
f1.write(b"x" * 4096, 0)
f2 = open_file(lockfile)


def lk(off, length, flags):
    e = SMB2LockElement()
    e["offset"] = off
    e["length"] = length
    e["flags"] = flags
    return e


run("exclusive byte-range lock", lambda: f1.lock([lk(0, 100, LockFlags.SMB2_LOCKFLAG_EXCLUSIVE_LOCK |
                                                         LockFlags.SMB2_LOCKFLAG_FAIL_IMMEDIATELY)]))
st = status_of(lambda: f2.lock([lk(50, 10, LockFlags.SMB2_LOCKFLAG_SHARED_LOCK |
                                    LockFlags.SMB2_LOCKFLAG_FAIL_IMMEDIATELY)]))
check("conflicting lock is refused (LOCK_NOT_GRANTED)", st == 0xC0000055, "status %r" % (st,))
st = status_of(lambda: f2.write(b"y", 10))
check("write into another open's locked range fails (FILE_LOCK_CONFLICT)", st == 0xC0000054, "status %r" % (st,))
check("write outside the locked range succeeds", status_of(lambda: f2.write(b"y", 200)) is None)
blocked = {}


def blocking():
    try:
        f2.lock([lk(0, 10, LockFlags.SMB2_LOCKFLAG_EXCLUSIVE_LOCK)])
        blocked["ok"] = True
    except Exception as e:
        blocked["err"] = e
th = threading.Thread(target=blocking)
th.start()
time.sleep(0.5)
check("blocking lock waits while the range is held", th.is_alive())
run("unlock", lambda: f1.lock([lk(0, 100, LockFlags.SMB2_LOCKFLAG_UNLOCK)]))
th.join(5)
check("blocked lock is granted after unlock (async completion)", blocked.get("ok"), str(blocked))
st = status_of(lambda: f1.lock([lk(0, 100, LockFlags.SMB2_LOCKFLAG_UNLOCK)]))
check("unlocking a range not held fails (RANGE_NOT_LOCKED)", st == 0xC000007E, "status %r" % (st,))
f1.close()
f2.close()
excl = open_file(lockfile, share=0)
st = status_of(lambda: open_file(lockfile))
check("share mode conflict gives SHARING_VIOLATION", st == 0xC0000043, "status %r" % (st,))
excl.close()

# change notify
dname = "watch-%s" % uuid.uuid4().hex[:6]
d = Open(t, dname)
d.create(ImpersonationLevel.Impersonation, FilePipePrinterAccessMask.GENERIC_READ, 0,
         ShareAccess.FILE_SHARE_READ | ShareAccess.FILE_SHARE_WRITE | ShareAccess.FILE_SHARE_DELETE,
         CreateDisposition.FILE_OPEN_IF, CreateOptions.FILE_DIRECTORY_FILE)
w = FileSystemWatcher(d)
w.start(CompletionFilter.FILE_NOTIFY_CHANGE_FILE_NAME)
time.sleep(0.2)
nf = open_file(dname + "\\created.txt")
nf.close()
w.wait()
acts = [(a["action"].get_value(), a["file_name"].get_value()) for a in (w.result or [])]
check("change notify reports a file created by another open", (1, "created.txt") in acts, str(acts))
w2 = FileSystemWatcher(d)
w2.start(CompletionFilter.FILE_NOTIFY_CHANGE_FILE_NAME)
time.sleep(0.2)
w2.cancel()
w2.wait()
check("pending change notify can be cancelled", w2.cancelled)
d.close()

# security descriptor: query and set through QUERY_INFO / SET_INFO
from smbprotocol.open import SMB2QueryInfoRequest, SMB2QueryInfoResponse, SMB2SetInfoRequest
from smbprotocol.security_descriptor import SMB2CreateSDBuffer


def query_sd(f):
    q = SMB2QueryInfoRequest()
    q["info_type"] = 3
    q["output_buffer_length"] = 65536
    q["additional_information"] = 0x7
    q["file_id"] = f.file_id
    req = c.send(q, s.session_id, t.tree_connect_id)
    resp = c.receive(req)
    r = SMB2QueryInfoResponse()
    r.unpack(resp["data"].get_value())
    sd = SMB2CreateSDBuffer()
    sd.unpack(r["buffer"].get_value())
    return sd


def security():
    f = open_file("sd-%s.txt" % uuid.uuid4().hex[:6], access=RW | 0x000E0000)
    sd = query_sd(f)
    owner = str(sd.get_owner())
    assert owner.startswith("S-1-"), owner
    dacl = sd.get_dacl()
    assert dacl is not None and len(dacl["aces"].get_value()) >= 1
    # Set a new owner and read it back.
    sd2 = SMB2CreateSDBuffer()
    sd2["control"].set_flag(0x8000)
    from smbprotocol.security_descriptor import SIDPacket
    sid = SIDPacket()
    sid.from_string("S-1-5-21-1-2-3-1001")
    sd2.set_owner(sid)
    si = SMB2SetInfoRequest()
    si["info_type"] = 3
    si["file_info_class"] = 0
    si["additional_information"] = 0x1
    si["file_id"] = f.file_id
    si["buffer"] = sd2
    c.receive(c.send(si, s.session_id, t.tree_connect_id))
    assert str(query_sd(f).get_owner()) == "S-1-5-21-1-2-3-1001"
    f.close()
run("security descriptor: query owner/DACL, set owner", security)

# srvsvc share enumeration over IPC$
NDR = bytes.fromhex("045d888aeb1cc9119fe808002b104860") + struct.pack("<HH", 2, 0)
SRVSVC = bytes.fromhex("c84f324b7016d30112785a47bf6ee188") + struct.pack("<HH", 3, 0)


def rpc_hdr(ptype, body, call_id):
    return struct.pack("<BBBBIHHI", 5, 0, ptype, 3, 0x10, 16 + len(body), 0, call_id) + body


def ndr_str(sv):
    u = (sv + "\0").encode("utf-16-le")
    n = len(u) // 2
    b = struct.pack("<III", n, 0, n) + u
    return b + b"\0" * ((4 - len(b) % 4) % 4)


def share_enum():
    ipc = TreeConnect(s, r"\\%s\IPC$" % HOST)
    ipc.connect()
    pipe = Open(ipc, "srvsvc")
    pipe.create(ImpersonationLevel.Impersonation, FilePipePrinterAccessMask.GENERIC_READ |
                FilePipePrinterAccessMask.GENERIC_WRITE, 0, ShareAccess.FILE_SHARE_READ |
                ShareAccess.FILE_SHARE_WRITE, CreateDisposition.FILE_OPEN, 0)
    bind = struct.pack("<HHIBBH", 4280, 4280, 0, 1, 0, 0) + struct.pack("<HBB", 0, 1, 0) + SRVSVC + NDR
    pipe.write(rpc_hdr(11, bind, 1), 0)
    ack = pipe.read(0, 4280)
    assert ack[2] == 12, "no bind_ack: %r" % ack[:4]
    stub = struct.pack("<I", 0x20000) + ndr_str("\\\\" + HOST)
    stub += struct.pack("<IIIII", 1, 1, 0x20004, 0, 0) + struct.pack("<II", 0xFFFFFFFF, 0)
    req = struct.pack("<IHH", len(stub), 0, 15) + stub
    from smbprotocol.ioctl import CtlCode, IOCTLFlags, SMB2IOCTLRequest, SMB2IOCTLResponse
    io = SMB2IOCTLRequest()
    io["ctl_code"] = CtlCode.FSCTL_PIPE_TRANSCEIVE
    io["file_id"] = pipe.file_id
    io["max_output_response"] = 65536
    io["flags"] = IOCTLFlags.SMB2_0_IOCTL_IS_FSCTL
    io["buffer"] = rpc_hdr(0, req, 2)
    resp = c.receive(c.send(io, s.session_id, ipc.tree_connect_id))
    r = SMB2IOCTLResponse()
    r.unpack(resp["data"].get_value())
    out = r["buffer"].get_value()
    assert out[2] == 2, "not a response PDU: %r" % out[:4]
    text = out[24:].decode("utf-16-le", "ignore")
    pipe.close()
    ipc.disconnect()
    for want in (SHARE, RO_SHARE, "IPC$"):
        assert want in text, "%s missing from %r" % (want, text)
run("srvsvc NetrShareEnum lists the shares (DCE/RPC over IPC$)", share_enum)

t.disconnect()
s.disconnect()
c.disconnect()
smbclient.reset_connection_cache()

finish()
