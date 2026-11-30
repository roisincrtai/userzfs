// ZfsOps.swift — pool, dataset and device operations of the UserZFS app.
//
// Each operation is sent to userzfsd as a zpool/zfs request with the same
// arguments the command-line tools take, so the app and userzfs_cli share one
// code path in the daemon.

import Foundation

// MARK: - listings

/// An imported pool as reported by `zpool list` (fields fill in as the engine provides them).
public struct PoolInfo: Decodable, Sendable, Equatable, Identifiable {
    public let name: String
    public let health: String?
    public let size: Int64?
    public let allocated: Int64?
    public let free: Int64?
    public let fragmentation: Int?
    public let readonly: Bool?
    public let scan: String?
    public var id: String { name }
}

public struct PoolListing: Decodable, Sendable, Equatable {
    public var pools: [PoolInfo] = []
    public var configuredNotImported: [String] = []

    public init() {}

    enum CodingKeys: String, CodingKey { case pools, configuredNotImported }
    public init(from decoder: Decoder) throws {
        let c = try decoder.container(keyedBy: CodingKeys.self)
        pools = (try? c.decode([PoolInfo].self, forKey: .pools)) ?? []
        configuredNotImported = (try? c.decode([String].self, forKey: .configuredNotImported)) ?? []
    }
}

public enum DatasetType: String, Decodable, Sendable {
    case filesystem, volume, snapshot, bookmark
}

/// A dataset as reported by `zfs list` (pool/fs, pool/vol, pool/fs@snap).
public struct DatasetInfo: Decodable, Sendable, Equatable, Identifiable, Hashable {
    public let name: String
    public let type: DatasetType
    public let used: Int64?
    public let available: Int64?
    public let referenced: Int64?
    public let volsize: Int64?
    public let origin: String?
    public let mountpoint: String?
    public var id: String { name }

    public var pool: String { String(name.split(separator: "/").first?.split(separator: "@").first ?? "") }
    public var parent: String? {
        if let at = name.firstIndex(of: "@") { return String(name[..<at]) }
        guard let slash = name.lastIndex(of: "/") else { return nil }
        return String(name[..<slash])
    }
    public var shortName: String {
        if let at = name.firstIndex(of: "@") { return String(name[name.index(after: at)...]) }
        return String(name.split(separator: "/").last ?? Substring(name))
    }
}

public struct DatasetListing: Decodable, Sendable, Equatable {
    public var datasets: [DatasetInfo] = []
    public init() {}
    enum CodingKeys: String, CodingKey { case datasets }
    public init(from decoder: Decoder) throws {
        let c = try decoder.container(keyedBy: CodingKeys.self)
        datasets = (try? c.decode([DatasetInfo].self, forKey: .datasets)) ?? []
    }
}

public struct DeviceEntry: Decodable, Sendable, Equatable, Identifiable, Hashable {
    public let name: String
    public let kind: String
    public let size: Int64
    public let logicalSector: Int
    public let bytesRead: Int64?
    public let bytesWritten: Int64?
    public let zfsLabel: String?
    public var id: String { name }
}

public struct RamDiskListing: Decodable, Sendable, Equatable { public let ramdisks: [DeviceEntry] }

public struct ScanResult: Decodable, Sendable, Equatable {
    public struct Failure: Decodable, Sendable, Equatable, Identifiable, Hashable {
        public let path: String
        public let error: String
        public var id: String { path }
    }
    public let scanned: [String]
    public let devices: [DeviceEntry]
    public let errors: [Failure]
}

/// One dataset with its children, for the tree view.
public struct DatasetNode: Identifiable, Sendable, Equatable {
    public let info: DatasetInfo
    public var children: [DatasetNode]
    public var id: String { info.name }

    /// Builds per-pool trees: filesystems and volumes nest by path; snapshots
    /// hang under the dataset they belong to (listed after its children).
    public static func trees(_ all: [DatasetInfo]) -> [String: [DatasetNode]] {
        let byParent = Dictionary(grouping: all.filter { $0.parent != nil }, by: { $0.parent! })
        func build(_ d: DatasetInfo) -> DatasetNode {
            let kids = (byParent[d.name] ?? []).sorted { a, b in
                (a.type == .snapshot ? 1 : 0, a.name) < (b.type == .snapshot ? 1 : 0, b.name)
            }
            return DatasetNode(info: d, children: kids.map(build))
        }
        var out: [String: [DatasetNode]] = [:]
        for root in all where root.parent == nil {
            out[root.name] = (byParent[root.name] ?? []).sorted { a, b in
                (a.type == .snapshot ? 1 : 0, a.name) < (b.type == .snapshot ? 1 : 0, b.name)
            }.map(build)
        }
        return out
    }
}

// MARK: - operations

public struct ZfsOperation: Sendable, Equatable {
    public let group: String      // "zpool" or "zfs"
    public let sub: String
    public let argv: [String]
    public let summary: String

    public var command: String { "\(group).\(sub)" }
    public var commandLine: String { ([group, sub] + argv).joined(separator: " ") }

    // Pools
    public static func createPool(_ name: String, layout: AppConfig.PoolLayout, devices: [String],
                                  properties: [String: String] = [:]) -> ZfsOperation {
        var argv: [String] = []
        for (k, v) in properties.sorted(by: { $0.key < $1.key }) { argv += ["-o", "\(k)=\(v)"] }
        argv.append(name)
        if let kw = layout.keyword { argv.append(kw) }
        argv += devices
        return ZfsOperation(group: "zpool", sub: "create", argv: argv, summary: "Create pool \(name)")
    }
    public static func destroyPool(_ name: String, force: Bool = false) -> ZfsOperation {
        ZfsOperation(group: "zpool", sub: "destroy", argv: (force ? ["-f"] : []) + [name], summary: "Destroy pool \(name)")
    }
    public static func importPool(_ name: String?, searchDirectories: [String], readOnly: Bool = false) -> ZfsOperation {
        var argv = searchDirectories.flatMap { ["-d", $0] }
        if readOnly { argv += ["-o", "readonly=on"] }
        if let name { argv.append(name) }
        return ZfsOperation(group: "zpool", sub: "import", argv: argv, summary: name.map { "Import pool \($0)" } ?? "Find importable pools")
    }
    public static func exportPool(_ name: String) -> ZfsOperation {
        ZfsOperation(group: "zpool", sub: "export", argv: [name], summary: "Export pool \(name)")
    }
    public static func scrub(_ name: String, stop: Bool = false, pause: Bool = false) -> ZfsOperation {
        ZfsOperation(group: "zpool", sub: "scrub", argv: (stop ? ["-s"] : pause ? ["-p"] : []) + [name],
                     summary: stop ? "Stop checking \(name)" : pause ? "Pause checking \(name)" : "Check (scrub) \(name)")
    }
    public static func trim(_ name: String) -> ZfsOperation {
        ZfsOperation(group: "zpool", sub: "trim", argv: [name], summary: "Trim \(name)")
    }
    public static func clearErrors(_ name: String) -> ZfsOperation {
        ZfsOperation(group: "zpool", sub: "clear", argv: [name], summary: "Clear errors of \(name)")
    }
    public static func upgradePool(_ name: String) -> ZfsOperation {
        ZfsOperation(group: "zpool", sub: "upgrade", argv: [name], summary: "Enable all features on \(name)")
    }
    public static func poolStatus(_ name: String) -> ZfsOperation {
        ZfsOperation(group: "zpool", sub: "status", argv: ["-v", name], summary: "Status of \(name)")
    }
    public static func poolProperties(_ name: String) -> ZfsOperation {
        ZfsOperation(group: "zpool", sub: "get", argv: ["-p", "all", name], summary: "Properties of \(name)")
    }
    public static func setPoolProperty(_ name: String, _ key: String, _ value: String) -> ZfsOperation {
        ZfsOperation(group: "zpool", sub: "set", argv: ["\(key)=\(value)", name], summary: "Set \(key) on \(name)")
    }
    public static func poolHistory(_ name: String) -> ZfsOperation {
        ZfsOperation(group: "zpool", sub: "history", argv: [name], summary: "History of \(name)")
    }

    // Datasets
    public static func createFilesystem(_ name: String, properties: [String: String] = [:]) -> ZfsOperation {
        var argv = ["-p"]
        for (k, v) in properties.sorted(by: { $0.key < $1.key }) { argv += ["-o", "\(k)=\(v)"] }
        return ZfsOperation(group: "zfs", sub: "create", argv: argv + [name], summary: "Create filesystem \(name)")
    }
    public static func createVolume(_ name: String, size: String, blockSize: String? = nil, sparse: Bool = false,
                                    properties: [String: String] = [:]) -> ZfsOperation {
        var argv = ["-p"]
        if sparse { argv.append("-s") }
        if let blockSize { argv += ["-b", blockSize] }
        for (k, v) in properties.sorted(by: { $0.key < $1.key }) { argv += ["-o", "\(k)=\(v)"] }
        argv += ["-V", size, name]
        return ZfsOperation(group: "zfs", sub: "create", argv: argv, summary: "Create volume \(name)")
    }
    public static func destroy(_ name: String, recursive: Bool = false) -> ZfsOperation {
        ZfsOperation(group: "zfs", sub: "destroy", argv: (recursive ? ["-r"] : []) + [name], summary: "Destroy \(name)")
    }
    public static func snapshot(_ dataset: String, name: String, recursive: Bool = false) -> ZfsOperation {
        ZfsOperation(group: "zfs", sub: "snapshot", argv: (recursive ? ["-r"] : []) + ["\(dataset)@\(name)"],
                     summary: "Snapshot \(dataset)@\(name)")
    }
    public static func rollback(_ snapshot: String, destroyLater: Bool = false) -> ZfsOperation {
        ZfsOperation(group: "zfs", sub: "rollback", argv: (destroyLater ? ["-r"] : []) + [snapshot], summary: "Roll back to \(snapshot)")
    }
    public static func clone(_ snapshot: String, to target: String) -> ZfsOperation {
        ZfsOperation(group: "zfs", sub: "clone", argv: ["-p", snapshot, target], summary: "Clone \(snapshot) to \(target)")
    }
    public static func promote(_ clone: String) -> ZfsOperation {
        ZfsOperation(group: "zfs", sub: "promote", argv: [clone], summary: "Promote \(clone)")
    }
    public static func rename(_ from: String, to: String) -> ZfsOperation {
        ZfsOperation(group: "zfs", sub: "rename", argv: [from, to], summary: "Rename \(from) to \(to)")
    }
    public static func properties(_ name: String) -> ZfsOperation {
        ZfsOperation(group: "zfs", sub: "get", argv: ["-p", "all", name], summary: "Properties of \(name)")
    }
    public static func setProperty(_ name: String, _ key: String, _ value: String) -> ZfsOperation {
        ZfsOperation(group: "zfs", sub: "set", argv: ["\(key)=\(value)", name], summary: "Set \(key) on \(name)")
    }
    public static func inherit(_ name: String, _ key: String) -> ZfsOperation {
        ZfsOperation(group: "zfs", sub: "inherit", argv: [key, name], summary: "Inherit \(key) on \(name)")
    }
    public static func hold(_ snapshot: String, tag: String) -> ZfsOperation {
        ZfsOperation(group: "zfs", sub: "hold", argv: [tag, snapshot], summary: "Hold \(snapshot)")
    }
    public static func release(_ snapshot: String, tag: String) -> ZfsOperation {
        ZfsOperation(group: "zfs", sub: "release", argv: [tag, snapshot], summary: "Release \(snapshot)")
    }
}

public struct OperationOutcome: Sendable, Equatable {
    public let ok: Bool
    public let message: String
    public init(ok: Bool, message: String) { self.ok = ok; self.message = message }
}

extension ControlClient {
    public func perform(_ op: ZfsOperation) -> OperationOutcome {
        do {
            let obj = try requestRaw(op.command, args: ["argv": op.argv])
            if (obj["ok"] as? Bool) == true {
                return OperationOutcome(ok: true, message: "\(op.summary): done")
            }
            return OperationOutcome(ok: false, message: obj["error"] as? String ?? "\(op.summary) failed")
        } catch {
            return OperationOutcome(ok: false, message: "\(error)")
        }
    }

    public func poolListing() throws -> PoolListing { try call("zpool.list", args: ["argv": [String]()]) }
    public func datasetListing() throws -> DatasetListing { try call("zfs.list", args: ["argv": ["-t", "all"]]) }
    public func ramDisks() throws -> [DeviceEntry] { try call("ramdisk.list", as: RamDiskListing.self).ramdisks }

    public func createRamDisk(name: String, size: String, sectorSize: Int) -> OperationOutcome {
        simple("ramdisk.create", ["name": name, "size": size, "sector_size": sectorSize], "Create RAM disk \(name)")
    }
    public func destroyRamDisk(name: String) -> OperationOutcome {
        simple("ramdisk.destroy", ["name": name], "Delete RAM disk \(name)")
    }
    public func makeFile(path: String, size: String) -> OperationOutcome {
        simple("device.mkfile", ["path": path, "size": size], "Create \(path)")
    }
    public func scan(paths: [String]) throws -> ScanResult { try call("device.scan", args: ["paths": paths]) }

    private func simple(_ cmd: String, _ args: [String: Any], _ summary: String) -> OperationOutcome {
        do {
            let obj = try requestRaw(cmd, args: args)
            if (obj["ok"] as? Bool) == true { return OperationOutcome(ok: true, message: "\(summary): done") }
            return OperationOutcome(ok: false, message: obj["error"] as? String ?? "\(summary) failed")
        } catch {
            return OperationOutcome(ok: false, message: "\(error)")
        }
    }
}
