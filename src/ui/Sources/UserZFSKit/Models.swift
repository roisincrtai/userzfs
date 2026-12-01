// Models.swift — results of userzfsd control commands (see doc/design/daemon.md).

import Foundation

public struct Ping: Decodable, Sendable { public let pong: Bool }

public struct VersionInfo: Decodable, Sendable, Equatable {
    public let userzfsd: String
    public let libuserzfs: String
    public let abi: Int
    public let poolVersion: Int
}

public struct LogLevel: Decodable, Sendable { public let level: String }

public struct DaemonStatus: Decodable, Sendable, Equatable {
    public struct Pool: Decodable, Sendable, Equatable, Identifiable {
        public struct Device: Decodable, Sendable, Equatable, Identifiable {
            public let spec: String
            public let state: String
            public let size: Int64?
            public let error: String?
            public var id: String { spec }
        }
        public let name: String
        public let devices: Int
        public let state: String
        public let deviceStatus: [Device]?
        public var id: String { name }
    }

    public struct Service: Decodable, Sendable, Equatable {
        public let enabled: Bool
        public let running: Bool
        public let portal: String?
        public let error: String?

        public var stateText: String {
            if !enabled { return "disabled" }
            if running { return portal.map { "running on \($0)" } ?? "running" }
            return error.map { "not running: \($0)" } ?? "not running"
        }
    }

    public struct Services: Decodable, Sendable, Equatable {
        public let iscsi: Service
        public let nbd: Service?
        public let smb: Service
    }

    public let pid: Int
    public let uptimeSeconds: Int
    public let mode: String
    public let config: String
    public let controlSocket: String
    public let logLevel: String
    public let engine: String
    public let pools: [Pool]
    public let services: Services
    public let cache: Cache?

    /// The ARC summary of daemon.status ("cache"; arcstats names).
    public struct Cache: Decodable, Sendable, Equatable {
        public let size: Int64
        public let c: Int64
        public let cMin: Int64?
        public let cMax: Int64
        public let p: Int64?
        public let hits: Int64
        public let misses: Int64
        public let hitRatio: Double
        public let dataSize: Int64?
        public let metadataSize: Int64?
        public let mruSize: Int64?
        public let mfuSize: Int64?
        public let demandHitPredictivePrefetch: Int64?
        public let evictions: Int64?
        public let l2Asize: Int64?
        public let l2Hits: Int64?
        public let l2Misses: Int64?
    }
}

public struct IscsiStatus: Decodable, Sendable, Equatable {
    public struct Lun: Decodable, Sendable, Equatable, Identifiable {
        public let lun: Int
        public let backend: String
        public let source: String
        public let size: Int64
        public let blockSize: Int
        public let readonly: Bool
        public let online: Bool
        public let error: String?
        public var id: Int { lun }
    }

    public struct Session: Decodable, Sendable, Equatable, Identifiable {
        public let initiator: String
        public let address: String
        public let bytesRead: Int64
        public let bytesWritten: Int64
        public let connectedSeconds: Double
        public var id: String { initiator + address }
    }

    public struct Target: Decodable, Sendable, Equatable, Identifiable {
        public let iqn: String
        public let alias: String
        public let luns: [Lun]
        public let sessions: [Session]
        public var id: String { iqn }
    }

    public let enabled: Bool
    public let running: Bool
    public let address: String
    public let port: Int
    public let error: String?
    public let targets: [Target]
}

public struct NbdStatus: Decodable, Sendable, Equatable {
    public struct Export: Decodable, Sendable, Equatable, Identifiable {
        public let name: String
        public let backend: String
        public let source: String
        public let size: Int64
        public let blockSize: Int
        public let readonly: Bool
        public let online: Bool
        public let error: String?
        public var id: String { name }
    }

    public let enabled: Bool
    public let running: Bool
    public let address: String
    public let port: Int
    public let unixSocket: String
    public let error: String?
    public let connections: Int
    public let bytesRead: Int64
    public let bytesWritten: Int64
    public let exports: [Export]
}

public struct SmbStatus: Decodable, Sendable, Equatable {
    public struct Share: Decodable, Sendable, Equatable, Identifiable {
        public let name: String
        public let dataset: String
        public let readonly: Bool
        public let online: Bool
        public let error: String?
        public var id: String { name }
    }

    public let enabled: Bool
    public let running: Bool
    public let address: String
    public let port: Int
    public let error: String?
    public let shares: [Share]
}

/// Result of `zpool list`. Pool entries are reported once the engine imports pools.
public struct ZpoolList: Decodable, Sendable, Equatable {
    public let configuredNotImported: [String]
}

/// Result of `zfs list`.
public struct ZfsList: Decodable, Sendable, Equatable {}

public enum Format {
    public static func bytes(_ value: Int64) -> String {
        let units = ["B", "K", "M", "G", "T", "P"]
        var v = Double(value)
        var u = 0
        while v >= 1024, u < units.count - 1 {
            v /= 1024
            u += 1
        }
        if u == 0 { return "\(value)B" }
        return String(format: v < 10 ? "%.2f%@" : (v < 100 ? "%.1f%@" : "%.0f%@"), v, units[u])
    }

    public static func duration(_ seconds: Int) -> String {
        let d = seconds / 86400, h = seconds % 86400 / 3600, m = seconds % 3600 / 60, s = seconds % 60
        if d > 0 { return "\(d)d \(h)h" }
        if h > 0 { return "\(h)h \(m)m" }
        if m > 0 { return "\(m)m \(s)s" }
        return "\(s)s"
    }
}

// MARK: - performance statistics

public struct IoCounters: Decodable, Sendable, Equatable {
    public var reads: Int64
    public var writes: Int64
    public var bytesRead: Int64
    public var bytesWritten: Int64

    public init(reads: Int64 = 0, writes: Int64 = 0, bytesRead: Int64 = 0, bytesWritten: Int64 = 0) {
        self.reads = reads
        self.writes = writes
        self.bytesRead = bytesRead
        self.bytesWritten = bytesWritten
    }

    public static func + (a: IoCounters, b: IoCounters) -> IoCounters {
        IoCounters(reads: a.reads + b.reads, writes: a.writes + b.writes,
                   bytesRead: a.bytesRead + b.bytesRead, bytesWritten: a.bytesWritten + b.bytesWritten)
    }
}

/// Result of `daemon.stats`: cumulative counters and the daemon's clock.
public struct DaemonStats: Decodable, Sendable, Equatable {
    public let timeMs: Int64
    public let iscsi: IoCounters
    public let nbd: IoCounters
    public let devices: IoCounters
    /// Per-object counters keyed "kind:name" (pool:, dataset:, device:, lun:, export:, share:, service:).
    public let objects: [String: IoCounters]

    public init(timeMs: Int64, iscsi: IoCounters = .init(), nbd: IoCounters = .init(), devices: IoCounters = .init(),
                objects: [String: IoCounters] = [:]) {
        self.timeMs = timeMs
        self.iscsi = iscsi
        self.nbd = nbd
        self.devices = devices
        self.objects = objects
    }

    struct Entry: Decodable {
        let id: String
        let reads, writes, bytesRead, bytesWritten: Int64
    }
    enum CodingKeys: String, CodingKey { case timeMs, iscsi, nbd, devices, objects }
    public init(from decoder: Decoder) throws {
        let c = try decoder.container(keyedBy: CodingKeys.self)
        timeMs = try c.decode(Int64.self, forKey: .timeMs)
        iscsi = (try? c.decode(IoCounters.self, forKey: .iscsi)) ?? .init()
        nbd = (try? c.decode(IoCounters.self, forKey: .nbd)) ?? .init()
        devices = (try? c.decode(IoCounters.self, forKey: .devices)) ?? .init()
        let entries = (try? c.decode([Entry].self, forKey: .objects)) ?? []
        var o: [String: IoCounters] = [:]
        for e in entries { o[e.id] = IoCounters(reads: e.reads, writes: e.writes, bytesRead: e.bytesRead, bytesWritten: e.bytesWritten) }
        objects = o
    }

    /// Counters of one object ("all" is every iSCSI and NBD request).
    public func counters(for key: String) -> IoCounters? {
        key == StatsKey.all ? iscsi + nbd : objects[key]
    }
}

/// Keys of the objects whose I/O the app plots.
public enum StatsKey {
    public static let all = "all"
    public static func pool(_ n: String) -> String { "pool:" + n }
    public static func dataset(_ n: String) -> String { "dataset:" + n }
    public static func device(_ spec: String) -> String { "device:" + spec }
    public static func lun(_ iqn: String, _ lun: Int) -> String { "lun:\(iqn)/\(lun)" }
    public static func export(_ n: String) -> String { "export:" + n }
    public static func share(_ n: String) -> String { "share:" + n }
    public static func service(_ n: String) -> String { "service:" + n }
}

/// Rates between two samples (per second). Counters that went backwards
/// (a restarted daemon or a removed LUN) give zero.
public struct IoRates: Sendable, Equatable {
    public var readIops = 0.0, writeIops = 0.0, readMBps = 0.0, writeMBps = 0.0

    public init() {}

    public init(from a: DaemonStats, to b: DaemonStats, key: String) {
        let dt = Double(b.timeMs - a.timeMs) / 1000
        guard dt > 0, let y = b.counters(for: key) else { return }
        let x = a.counters(for: key) ?? IoCounters()
        func rate(_ p: Int64, _ q: Int64) -> Double { q >= p ? Double(q - p) / dt : 0 }
        readIops = rate(x.reads, y.reads)
        writeIops = rate(x.writes, y.writes)
        readMBps = rate(x.bytesRead, y.bytesRead) / 1_048_576
        writeMBps = rate(x.bytesWritten, y.bytesWritten) / 1_048_576
    }
}
