// UserZFSKitTests.swift — framing, decoding and the client against a fake daemon.

import Foundation
import XCTest
@testable import UserZFSKit

final class UserZFSKitTests: XCTestCase {
    func testFrameEncoding() {
        let body = Data("{\"cmd\":\"daemon.ping\"}".utf8)
        let frame = Frame.encode(body)
        XCTAssertEqual(frame.count, body.count + 4)
        XCTAssertEqual(Array(frame.prefix(4)), [0, 0, 0, UInt8(body.count)])
        XCTAssertEqual(Frame.length(of: frame), body.count)
        XCTAssertEqual(Frame.length(of: Data([0x01, 0x02, 0x03, 0x04])), 0x01020304)
    }

    func testDecodeDaemonStatus() throws {
        let json: [String: Any] = [
            "ok": true,
            "result": [
                "pid": 42, "uptime_seconds": 7, "mode": "foreground", "config": "/etc/userzfs/userzfs.yaml",
                "control_socket": "/var/run/userzfs/userzfsd.sock", "log_level": "INFO",
                "engine": "initialised",
                "pools": [["name": "tank", "devices": 2, "state": "not imported"]],
                "services": [
                    "iscsi": ["enabled": true, "running": true, "portal": "0.0.0.0:3260", "targets": 1],
                    "nbd": ["enabled": false, "running": false, "exports": 0],
                    "smb": ["enabled": true, "running": false, "error": "not implemented", "shares": 1],
                ],
            ],
        ]
        let s = try ControlClient.decodeResult(json, as: DaemonStatus.self)
        XCTAssertEqual(s.pid, 42)
        XCTAssertEqual(s.pools.first?.name, "tank")
        XCTAssertEqual(s.services.iscsi.stateText, "running on 0.0.0.0:3260")
        XCTAssertEqual(s.services.nbd?.stateText, "disabled")
        XCTAssertEqual(s.services.smb.stateText, "not running: not implemented")
    }

    func testDecodeDaemonStatusCache() throws {
        let json: [String: Any] = [
            "ok": true,
            "result": [
                "pid": 1, "uptime_seconds": 1, "mode": "subprocess", "config": "c", "control_socket": "s",
                "log_level": "info", "engine": "running", "pools": [],
                "services": [
                    "iscsi": ["enabled": false, "running": false],
                    "smb": ["enabled": false, "running": false],
                ],
                "cache": ["size": 1048576, "c": 4194304, "c_min": 1048576, "c_max": 8388608, "p": 2097152,
                          "hits": 90, "misses": 10, "hit_ratio": 90.0, "mru_size": 524288, "mfu_size": 524288,
                          "l2_asize": 0, "l2_hits": 0, "l2_misses": 0],
            ],
        ]
        let s = try ControlClient.decodeResult(json, as: DaemonStatus.self)
        XCTAssertEqual(s.cache?.cMax, 8388608)
        XCTAssertEqual(s.cache?.hitRatio, 90.0)
        XCTAssertEqual(s.cache?.mfuSize, 524288)
    }

    func testDaemonErrorIsThrown() {
        let json: [String: Any] = ["ok": false, "error": "zpool create: not implemented yet", "code": -7]
        XCTAssertThrowsError(try ControlClient.decodeResult(json, as: Ping.self)) { error in
            XCTAssertEqual(error as? ControlError, .daemon(message: "zpool create: not implemented yet", code: -7))
        }
    }

    func testFormatting() {
        XCTAssertEqual(Format.bytes(512), "512B")
        XCTAssertEqual(Format.bytes(16 << 20), "16.0M")
        XCTAssertEqual(Format.bytes(3 << 30), "3.00G")
        XCTAssertEqual(Format.duration(59), "59s")
        XCTAssertEqual(Format.duration(3661), "1h 1m")
        XCTAssertEqual(Format.duration(90061), "1d 1h")
    }

    func testClientAgainstFakeDaemon() throws {
        let path = NSTemporaryDirectory() + "uzk-\(getpid()).sock"
        unlink(path)
        let server = try FakeDaemon(path: path)
        defer { server.stop(); unlink(path) }
        let client = ControlClient(socketPath: path)
        XCTAssertTrue(try client.ping())
        XCTAssertEqual(server.lastCommand, "daemon.ping")
        XCTAssertThrowsError(try client.call("fail", as: Ping.self))
    }

    func testManagedConfigMovesDaemonPaths() {
        let paths = ManagedDaemon.Paths(supportDirectory: URL(fileURLWithPath: "/tmp/uz-support"))
        let template = "daemon:\n  control_socket: /var/run/userzfs/userzfsd.sock\n  pid_file: /var/run/userzfs/userzfsd.pid\n  state_dir: /var/lib/userzfs\n"
        let cfg = ManagedDaemon.makeConfig(template: template, paths: paths)
        XCTAssertTrue(cfg.contains("control_socket: /tmp/uz-support/run/userzfsd.sock"))
        XCTAssertTrue(cfg.contains("pid_file: /tmp/uz-support/run/userzfsd.pid"))
        XCTAssertTrue(cfg.contains("state_dir: /tmp/uz-support/state"))
        XCTAssertFalse(cfg.contains("/var/"))
        XCTAssertTrue(ManagedDaemon.makeConfig(template: nil, paths: paths).contains("/tmp/uz-support/run/userzfsd.sock"))
    }

    func testManagedDaemonMissingExecutable() {
        let dir = URL(fileURLWithPath: NSTemporaryDirectory()).appendingPathComponent("uzm-\(getpid())")
        let d = ManagedDaemon(executable: URL(fileURLWithPath: "/nonexistent/UserZFS"), paths: .init(supportDirectory: dir))
        XCTAssertThrowsError(try d.start())
        if case .failed = d.state {} else { XCTFail("expected failed state, got \(d.state)") }
        try? FileManager.default.removeItem(at: dir)
    }

    func testDaemonEntryIgnoresNormalLaunch() {
        DaemonEntry.runIfRequested(arguments: ["UserZFS"])  // returns: not the daemon subprocess
        DaemonEntry.runIfRequested(arguments: ["UserZFS", "-NSDocumentRevisionsDebugMode", "YES"])
        XCTAssertFalse(DaemonEntry.libraryCandidates().isEmpty)
    }

    func testSizes() {
        XCTAssertEqual(AppConfig.bytes("4096"), 4096)
        XCTAssertEqual(AppConfig.bytes("64M"), 64 << 20)
        XCTAssertEqual(AppConfig.bytes("1g"), 1 << 30)
        XCTAssertEqual(AppConfig.bytes("2GiB"), 2 << 30)
        XCTAssertEqual(AppConfig.bytes("1KB"), 1024)
        XCTAssertNil(AppConfig.bytes(""))
        XCTAssertNil(AppConfig.bytes("1.5G"))
        XCTAssertNil(AppConfig.bytes("99999999999P"))
    }

    func testAppConfigValidation() {
        var c = AppConfig()
        XCTAssertTrue(c.validate().isEmpty)
        c.ramdisks = [.init(name: "r0", size: "64M"), .init(name: "r0", size: "1M"), .init(name: "bad name", size: "64M")]
        c.pools = [.init(name: "m", layout: .mirror, devices: ["ram:r0"]), .init(name: "z", layout: .raidz2, devices: ["a", "b"])]
        var t = AppConfig.Target(iqn: "target")
        t.auth = "mutual_chap"
        t.chapUser = "u"
        t.chapSecret = "123456789012"
        t.luns = [.init(lun: 0), .init(lun: 0)]
        c.iscsi.targets = [t]
        var e = AppConfig.Export(name: "e")
        e.backend = .file
        e.blockSize = 1024
        c.nbd.exports = [e]
        c.nbd.port = 0
        let p = c.validate().joined(separator: "\n")
        for needle in ["defined twice", "invalid name", "at least 64M", "mirror needs at least 2", "raidz2 needs at least",
                       "not an iqn.", "mutual CHAP", "LUN 0 is defined twice", "needs a path", "block size", "ports"] {
            XCTAssertTrue(p.contains(needle), "missing problem '\(needle)' in:\n\(p)")
        }
        XCTAssertFalse(p.contains("target 'target': CHAP needs"))
    }

    func testAppConfigYaml() throws {
        let paths = ManagedDaemon.Paths(supportDirectory: URL(fileURLWithPath: "/tmp/uz app"))
        var c = AppConfig()
        c.ramdisks = [.init(name: "r0", size: "1G", sectorSize: 4096)]
        c.scan = ["/tmp/pools"]
        c.pools = [.init(name: "tank", layout: .mirror, devices: ["ram:r0", "/tmp/pools/a.img"])]
        var t = AppConfig.Target(iqn: "iqn.2026-11.com.example:t")
        t.alias = "say \"hi\"\\"
        var l = AppConfig.Lun(lun: 3)
        l.backend = .volume
        l.volume = "tank/vol"
        t.luns = [l]
        c.iscsi.targets = [t]
        c.smb.shares = [.init(name: "s", dataset: "tank/fs")]
        let y = c.yaml(paths: paths)
        XCTAssertTrue(y.contains("control_socket: \"/tmp/uz app/run/userzfsd.sock\""))
        XCTAssertTrue(y.contains("  - name: \"r0\"\n    size: \"1G\"\n    sector_size: 4096\n"))
        XCTAssertTrue(y.contains("scan:\n  - \"/tmp/pools\"\n"))
        XCTAssertTrue(y.contains("      - \"ram:r0\"\n      - \"/tmp/pools/a.img\"\n"))
        XCTAssertTrue(y.contains("alias: \"say \\\"hi\\\"\\\\\""))
        XCTAssertTrue(y.contains("backend: volume\n          volume: \"tank/vol\""))
        XCTAssertTrue(y.contains("exports: []"))
        XCTAssertTrue(y.contains("dataset: \"tank/fs\""))
        XCTAssertFalse(y.contains("\t"))
        // round trip through the app's JSON store
        let url = URL(fileURLWithPath: NSTemporaryDirectory()).appendingPathComponent("uzcfg-\(getpid()).json")
        try c.save(to: url)
        XCTAssertEqual(AppConfig.load(from: url), c)
        try? FileManager.default.removeItem(at: url)
        XCTAssertEqual(AppConfig.load(from: URL(fileURLWithPath: "/nonexistent.json")), AppConfig())
    }

    func testDatasetTrees() throws {
        let json = """
        {"datasets": [
          {"name": "tank", "type": "filesystem", "used": 100},
          {"name": "tank@base", "type": "snapshot"},
          {"name": "tank/vol", "type": "volume", "volsize": 1073741824},
          {"name": "tank/fs", "type": "filesystem"},
          {"name": "tank/fs/child", "type": "filesystem", "origin": "tank/fs@s1"},
          {"name": "tank/fs@s1", "type": "snapshot"},
          {"name": "tank/fs@s0", "type": "snapshot"},
          {"name": "other", "type": "filesystem"}
        ]}
        """
        let d = JSONDecoder()
        d.keyDecodingStrategy = .convertFromSnakeCase
        let listing = try d.decode(DatasetListing.self, from: Data(json.utf8))
        let trees = DatasetNode.trees(listing.datasets)
        XCTAssertEqual(Set(trees.keys), ["tank", "other"])
        XCTAssertEqual(trees["tank"]?.map(\.id), ["tank/fs", "tank/vol", "tank@base"])
        let fs = try XCTUnwrap(trees["tank"]?.first)
        XCTAssertEqual(fs.children.map(\.id), ["tank/fs/child", "tank/fs@s0", "tank/fs@s1"])
        XCTAssertEqual(fs.children[1].info.shortName, "s0")
        XCTAssertEqual(fs.children[0].info.parent, "tank/fs")
        XCTAssertEqual(fs.children[0].info.pool, "tank")
        XCTAssertEqual(trees["other"]?.count, 0)
    }

    func testOperations() {
        XCTAssertEqual(ZfsOperation.createPool("tank", layout: .raidz1, devices: ["a", "b", "c"], properties: ["ashift": "12"]).commandLine,
                       "zpool create -o ashift=12 tank raidz1 a b c")
        XCTAssertEqual(ZfsOperation.createPool("t", layout: .stripe, devices: ["a"]).argv, ["t", "a"])
        XCTAssertEqual(ZfsOperation.importPool("t", searchDirectories: ["/p"], readOnly: true).argv, ["-d", "/p", "-o", "readonly=on", "t"])
        XCTAssertEqual(ZfsOperation.importPool(nil, searchDirectories: ["/p", "/q"]).argv, ["-d", "/p", "-d", "/q"])
        XCTAssertEqual(ZfsOperation.scrub("t", stop: true).argv, ["-s", "t"])
        XCTAssertEqual(ZfsOperation.scrub("t", pause: true).argv, ["-p", "t"])
        XCTAssertEqual(ZfsOperation.createVolume("t/v", size: "10G", blockSize: "16K", sparse: true, properties: ["compression": "lz4"]).commandLine,
                       "zfs create -p -s -b 16K -o compression=lz4 -V 10G t/v")
        XCTAssertEqual(ZfsOperation.createFilesystem("t/f", properties: ["casesensitivity": "insensitive", "compression": "zstd"]).argv,
                       ["-p", "-o", "casesensitivity=insensitive", "-o", "compression=zstd", "t/f"])
        XCTAssertEqual(ZfsOperation.snapshot("t", name: "s", recursive: true).command, "zfs.snapshot")
        XCTAssertEqual(ZfsOperation.snapshot("t", name: "s", recursive: true).argv, ["-r", "t@s"])
        XCTAssertEqual(ZfsOperation.clone("t@s", to: "t/c").argv, ["-p", "t@s", "t/c"])
        XCTAssertEqual(ZfsOperation.hold("t@s", tag: "k").argv, ["k", "t@s"])
        XCTAssertEqual(ZfsOperation.setProperty("t", "atime", "off").argv, ["atime=off", "t"])
        XCTAssertEqual(ZfsOperation.destroy("t/f", recursive: true).commandLine, "zfs destroy -r t/f")
    }

    func testUnreachableSocket() {
        let client = ControlClient(socketPath: "/nonexistent/userzfsd.sock")
        XCTAssertThrowsError(try client.ping()) { error in
            guard case ControlError.connect = error else { return XCTFail("expected connect error, got \(error)") }
        }
    }
}

/// Minimal control-socket server answering ping and failing everything else.
final class FakeDaemon: @unchecked Sendable {
    private let fd: Int32
    private let lock = NSLock()
    private var _lastCommand = ""
    var lastCommand: String { lock.lock(); defer { lock.unlock() }; return _lastCommand }

    init(path: String) throws {
        fd = socket(AF_UNIX, SOCK_STREAM, 0)
        var addr = sockaddr_un()
        addr.sun_family = sa_family_t(AF_UNIX)
        let bytes = Array(path.utf8)
        withUnsafeMutableBytes(of: &addr.sun_path) { $0.copyBytes(from: bytes); $0[bytes.count] = 0 }
        let len = socklen_t(MemoryLayout<sockaddr_un>.size)
        let rc = withUnsafePointer(to: &addr) { $0.withMemoryRebound(to: sockaddr.self, capacity: 1) { bind(fd, $0, len) } }
        guard rc == 0, listen(fd, 4) == 0 else { throw ControlError.connect("fake daemon bind failed") }
        Thread.detachNewThread { [self] in self.loop() }
    }

    func stop() { close(fd) }

    private func loop() {
        while true {
            let c = accept(fd, nil, nil)
            if c < 0 { return }
            var hdr = [UInt8](repeating: 0, count: 4)
            guard read(c, &hdr, 4) == 4 else { close(c); continue }
            let n = Int(hdr[0]) << 24 | Int(hdr[1]) << 16 | Int(hdr[2]) << 8 | Int(hdr[3])
            var body = [UInt8](repeating: 0, count: n)
            var got = 0
            while got < n { let r = body.withUnsafeMutableBytes { read(c, $0.baseAddress!.advanced(by: got), n - got) }; if r <= 0 { break }; got += r }
            let req = (try? JSONSerialization.jsonObject(with: Data(body))) as? [String: Any]
            let cmd = req?["cmd"] as? String ?? ""
            lock.lock(); _lastCommand = cmd; lock.unlock()
            let reply: [String: Any] = cmd == "daemon.ping" ? ["ok": true, "result": ["pong": true]]
                                                            : ["ok": false, "error": "unknown command '\(cmd)'", "code": -1]
            let out = Frame.encode(try! JSONSerialization.data(withJSONObject: reply))
            _ = out.withUnsafeBytes { write(c, $0.baseAddress!, out.count) }
            close(c)
        }
    }
}
