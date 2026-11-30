// main.swift — userzfs-ui-probe: exercises UserZFSKit against a running
// userzfsd (used by the product tests).
//
//   userzfs-ui-probe <control-socket>
//   userzfs-ui-probe --managed <app-executable> <support-dir>   start/stop the app's daemon subprocess
//   userzfs-ui-probe --orphan <app-executable> <support-dir>    start one, then exit without stopping it
//   userzfs-ui-probe --app-config <app-executable> <support-dir> write a full app configuration, run the
//                                                                daemon with it and check what it set up

import Foundation
import UserZFSKit

DaemonEntry.runIfRequested()

var failures = 0
func check(_ ok: Bool, _ what: String) {
    print("\(ok ? "ok  " : "FAIL") - \(what)")
    if !ok { failures += 1 }
}

let args = CommandLine.arguments

/// A configuration using every section the app edits.
func sampleConfig(_ dir: URL) -> AppConfig {
    var c = AppConfig()
    c.logLevel = "debug"
    c.ramdisks = [.init(name: "r0", size: "64M"), .init(name: "r1", size: "128M", sectorSize: 4096)]
    c.scan = [dir.appendingPathComponent("pool-files").path]
    c.pools = [.init(name: "tank", layout: .mirror, devices: ["ram:r0", "ram:r1"]),
               .init(name: "files", devices: [dir.appendingPathComponent("pool-files/files-0.img").path],
                     fileFolder: dir.appendingPathComponent("pool-files").path)]
    c.pools[1].importAtStart = false
    var t = AppConfig.Target(iqn: AppConfig.defaultIqn("probe"))
    t.alias = "probe \"target\""
    t.auth = "chap"
    t.chapUser = "user"
    t.chapSecret = "secret-of-12+chars"
    var l0 = AppConfig.Lun(lun: 0)
    l0.size = "16M"
    var l1 = AppConfig.Lun(lun: 1)
    l1.backend = .volume
    l1.volume = "tank/vol"
    t.luns = [l0, l1]
    c.iscsi.targets = [t]
    c.iscsi.enabled = true
    c.iscsi.address = "127.0.0.1"
    c.iscsi.port = 20000 + Int(getpid() % 20000)
    c.nbd.enabled = true
    c.nbd.port = 20000 + Int((getpid() + 7) % 20000)
    var e = AppConfig.Export(name: "e0")
    e.size = "8M"
    var f = AppConfig.Export(name: "f0")
    f.backend = .file
    f.path = dir.appendingPathComponent("exports/f0.img").path
    f.size = "16M"
    f.blockSize = 4096
    c.nbd.exports = [e, f]
    c.smb.shares = [.init(name: "data", dataset: "tank/data")]
    return c
}

if args.count == 4, args[1] == "--app-config" {
    let dir = URL(fileURLWithPath: args[3])
    let cfg = sampleConfig(dir)
    check(cfg.validate().isEmpty, "AppConfig: sample configuration validates \(cfg.validate())")
    var broken = cfg
    broken.ramdisks.append(.init(name: "r0", size: "1M"))
    broken.iscsi.targets[0].chapSecret = "short"
    check(broken.validate().count >= 3, "AppConfig: problems are reported before the daemon sees them")
    let daemon = ManagedDaemon(executable: URL(fileURLWithPath: args[2]), paths: .init(supportDirectory: dir))
    daemon.configText = cfg.yaml(paths: daemon.paths)
    do {
        try daemon.start()
    } catch {
        check(false, "AppConfig: daemon starts with the app's YAML (\(error)); output: \(daemon.output.suffix(5).joined(separator: " | "))")
        exit(1)
    }
    defer { daemon.stop() }
    let written = (try? String(contentsOf: daemon.paths.config, encoding: .utf8)) ?? ""
    check(written.hasPrefix("# userzfs.yaml — written by the UserZFS app"), "AppConfig: the app writes its own userzfs.yaml")
    check(written.contains(dir.path), "AppConfig: daemon paths are in the app's support directory")
    let rams = (try? daemon.client.ramDisks()) ?? []
    check(rams.map(\.name).sorted() == ["r0", "r1"] && rams.first { $0.name == "r1" }?.logicalSector == 4096,
          "AppConfig: RAM disks from the app configuration exist")
    let st = try? daemon.client.status()
    check(st?.pools.map(\.name).sorted() == ["files", "tank"], "AppConfig: pools from the app configuration are known")
    let n = try? daemon.client.nbdStatus()
    check(n?.running == true && n?.exports.map(\.name).sorted() == ["e0", "f0"], "AppConfig: NBD exports from the app configuration")
    check(FileManager.default.fileExists(atPath: dir.appendingPathComponent("exports/f0.img").path), "AppConfig: file export created")
    let i = try? daemon.client.iscsiStatus()
    check(i?.targets.first?.luns.count == 2, "AppConfig: iSCSI target and LUNs from the app configuration")
    let m = try? daemon.client.smbStatus()
    check(m != nil, "AppConfig: SMB section accepted")
    // operations the app sends, as the daemon sees them
    let folder = dir.appendingPathComponent("pool-files")
    check(daemon.client.makeFile(path: folder.appendingPathComponent("files-0.img").path, size: "64M").ok, "App: create a pool file")
    let scan = try? daemon.client.scan(paths: [])
    check(scan?.devices.contains { $0.name.hasSuffix("files-0.img") } == true, "App: scan finds the pool file in the scan folder")
    check(daemon.client.createRamDisk(name: "r2", size: "64M", sectorSize: 512).ok, "App: create a RAM disk live")
    check(daemon.client.destroyRamDisk(name: "r2").ok, "App: delete a RAM disk live")
    check((try? daemon.client.poolListing()) != nil, "App: pool listing decodes")
    check((try? daemon.client.datasetListing()) != nil, "App: dataset listing decodes")
    // The daemon is the app relaunched, so it runs in the app sandbox: a file
    // outside the container that the user never chose is out of its reach.
    let outside = "/tmp/userzfs-sandbox-\(getpid()).img"
    FileManager.default.createFile(atPath: outside, contents: nil)
    if let h = FileHandle(forWritingAtPath: outside) { try? h.truncate(atOffset: 64 << 20); try? h.close() }
    let probe = try? daemon.client.requestRaw("device.probe", args: ["spec": outside])
    let reachable = (probe?["ok"] as? Bool) == true
    check(!reachable, "Sandbox: the daemon cannot open a file outside the container the user did not choose")
    unlink(outside)
    let outcome = daemon.client.perform(.snapshot("tank", name: "s1", recursive: true))
    check(!outcome.message.isEmpty, "App: an operation returns an outcome (\(outcome.message))")
    exit(failures == 0 ? 0 : 1)
}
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
    FileHandle.standardError.write("usage: userzfs-ui-probe <control-socket> | --managed|--orphan|--app-config <app-executable> <support-dir>\n".data(using: .utf8)!)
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
