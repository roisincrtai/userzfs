// main.swift — userzfs-ui-probe: exercises UserZFSKit against a running
// userzfsd (used by the product tests).
//
//   userzfs-ui-probe <control-socket>
//   userzfs-ui-probe --managed <app-executable> <support-dir>   start/stop the app's daemon subprocess
//   userzfs-ui-probe --orphan <app-executable> <support-dir>    start one, then exit without stopping it

import Foundation
import UserZFSKit

DaemonEntry.runIfRequested()

var failures = 0
func check(_ ok: Bool, _ what: String) {
    print("\(ok ? "ok  " : "FAIL") - \(what)")
    if !ok { failures += 1 }
}

let args = CommandLine.arguments
if args.count == 4, args[1] == "--managed" || args[1] == "--orphan" {
    let daemon = ManagedDaemon(executable: URL(fileURLWithPath: args[2]),
                               paths: .init(supportDirectory: URL(fileURLWithPath: args[3])))
    do {
        try daemon.start()
    } catch {
        check(false, "ManagedDaemon: start (\(error)); output: \(daemon.output.suffix(5).joined(separator: " | "))")
        exit(1)
    }
    guard case .running(let pid) = daemon.state else { check(false, "ManagedDaemon: running"); exit(1) }
    if args[1] == "--orphan" {
        print("pid \(pid)")
        exit(0)  // like a crashed app: the child must notice and stop
    }
    check(true, "ManagedDaemon: app relaunched itself as the daemon subprocess (pid \(pid))")
    check(FileManager.default.fileExists(atPath: daemon.paths.config.path), "ManagedDaemon: config written to the support directory")
    let st = try? daemon.client.status()
    check(st?.mode == "subprocess", "ManagedDaemon: daemon runs in subprocess mode, not detached")
    check(st?.controlSocket == daemon.paths.socket.path, "ManagedDaemon: control socket in the support directory")
    check(daemon.output.contains { $0.contains("subprocess mode: will exit with parent") }, "ManagedDaemon: daemon watches its parent")
    daemon.stop()
    check(!daemon.isRunning && kill(pid, 0) != 0, "ManagedDaemon: stop ends the daemon")
    check(!FileManager.default.fileExists(atPath: daemon.paths.socket.path), "ManagedDaemon: socket removed after stop")
    try? daemon.start()
    check(daemon.isRunning, "ManagedDaemon: restarts after a stop")
    daemon.stop()
    exit(failures == 0 ? 0 : 1)
}

guard args.count == 2 else {
    FileHandle.standardError.write("usage: userzfs-ui-probe <control-socket> | --managed|--orphan <app-executable> <support-dir>\n".data(using: .utf8)!)
    exit(2)
}

let client = ControlClient(socketPath: CommandLine.arguments[1])
do {
    check(try client.ping(), "UserZFSKit: ping")
    let v = try client.version()
    check(v.poolVersion == 5000, "UserZFSKit: version decodes (pool version \(v.poolVersion))")
    let s = try client.status()
    check(s.pid > 0 && !s.controlSocket.isEmpty, "UserZFSKit: daemon status decodes (pid \(s.pid))")
    check(s.services.nbd != nil, "UserZFSKit: status includes the NBD service")
    let i = try client.iscsiStatus()
    check(i.targets.allSatisfy { !$0.iqn.isEmpty }, "UserZFSKit: iSCSI status decodes (\(i.targets.count) target(s))")
    let n = try client.nbdStatus()
    check(n.exports.allSatisfy { !$0.name.isEmpty }, "UserZFSKit: NBD status decodes (\(n.exports.count) export(s))")
    let m = try client.smbStatus()
    check(m.port > 0, "UserZFSKit: SMB status decodes")
    let p = try client.zpoolList()
    check(p.configuredNotImported == s.pools.map(\.name), "UserZFSKit: zpool list decodes")
    let out = try client.runCommandLine("zpool status")
    check(out.contains("\"ok\" : true"), "UserZFSKit: zpool command request round trip")
    do {
        _ = try client.call("no.such.command", as: Ping.self)
        check(false, "UserZFSKit: daemon errors are reported")
    } catch ControlError.daemon(let message, _) {
        check(message.contains("unknown command"), "UserZFSKit: daemon errors are reported")
    }
} catch {
    check(false, "UserZFSKit: \(error)")
}
exit(failures == 0 ? 0 : 1)
