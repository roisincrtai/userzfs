// main.swift — userzfs-ui-probe: exercises UserZFSKit against a running
// userzfsd (used by the product tests).
//
//   userzfs-ui-probe <control-socket>

import Foundation
import UserZFSKit

var failures = 0
func check(_ ok: Bool, _ what: String) {
    print("\(ok ? "ok  " : "FAIL") - \(what)")
    if !ok { failures += 1 }
}

guard CommandLine.arguments.count == 2 else {
    FileHandle.standardError.write("usage: userzfs-ui-probe <control-socket>\n".data(using: .utf8)!)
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
    check(out.contains("\"ok\" : true"), "UserZFSKit: console runs 'zpool status'")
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
