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
