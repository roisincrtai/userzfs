// AppConfig.swift — the UserZFS app's own configuration.
//
// The app keeps its configuration as a model (config.json in its data
// folder) and writes userzfs.yaml from it in the same format the userzfsd
// command line reads. The app never reads the shipped sample configuration.

import Foundation

public struct AppConfig: Codable, Equatable, Sendable {
    public struct RamDisk: Codable, Equatable, Sendable, Identifiable, Hashable {
        public var name: String
        public var size: String          // e.g. "1G"
        public var sectorSize: Int = 512
        public var id: String { name }
        public init(name: String, size: String, sectorSize: Int = 512) {
            self.name = name
            self.size = size
            self.sectorSize = sectorSize
        }
    }

    public enum PoolLayout: String, Codable, CaseIterable, Sendable {
        case stripe, mirror, raidz1, raidz2, raidz3
        public var minimumDevices: Int {
            switch self {
            case .stripe: return 1
            case .mirror: return 2
            case .raidz1: return 2
            case .raidz2: return 3
            case .raidz3: return 4
            }
        }
        /// zpool create vdev keyword (none for a plain stripe).
        public var keyword: String? { self == .stripe ? nil : rawValue }
    }

    public struct Pool: Codable, Equatable, Sendable, Identifiable, Hashable {
        public var name: String
        public var layout: PoolLayout = .stripe
        public var devices: [String]
        public var importAtStart = true
        public var readOnly = false
        /// Folder holding the pool's file devices, when the app created them there.
        public var fileFolder: String?
        public var id: String { name }
        public init(name: String, layout: PoolLayout = .stripe, devices: [String], fileFolder: String? = nil) {
            self.name = name
            self.layout = layout
            self.devices = devices
            self.fileFolder = fileFolder
        }
    }

    public enum Backend: String, Codable, CaseIterable, Sendable {
        case ram, file, volume
    }

    public struct Lun: Codable, Equatable, Sendable, Identifiable, Hashable {
        public var lun: Int
        public var backend: Backend = .ram
        public var path = ""
        public var volume = ""
        public var size = "1G"
        public var blockSize = 512
        public var readOnly = false
        public var id: Int { lun }
        public init(lun: Int) { self.lun = lun }
    }

    public struct Target: Codable, Equatable, Sendable, Identifiable, Hashable {
        public var iqn: String
        public var alias = ""
        public var auth = "none"          // none, chap, mutual_chap
        public var chapUser = ""
        public var chapSecret = ""
        public var mutualUser = ""
        public var mutualSecret = ""
        public var luns: [Lun] = []
        public var id: String { iqn }
        public init(iqn: String) { self.iqn = iqn }
    }

    public struct Iscsi: Codable, Equatable, Sendable {
        public var enabled = false
        /// Advertise over Bonjour (nil in configs saved before the setting existed: on).
        public var bonjour: Bool?
        public var advertise: Bool { get { bonjour ?? true } set { bonjour = newValue } }
        public var address = "0.0.0.0"
        public var port = 3260
        public var headerDigest = false
        public var dataDigest = false
        public var targets: [Target] = []
        public init() {}
    }

    public struct Export: Codable, Equatable, Sendable, Identifiable, Hashable {
        public var name: String
        public var description = ""
        public var backend: Backend = .ram
        public var path = ""
        public var volume = ""
        public var size = "1G"
        public var blockSize = 512
        public var readOnly = false
        public var id: String { name }
        public init(name: String) { self.name = name }
    }

    public struct Nbd: Codable, Equatable, Sendable {
        public var enabled = false
        /// Advertise over Bonjour (nil in configs saved before the setting existed: on).
        public var bonjour: Bool?
        public var advertise: Bool { get { bonjour ?? true } set { bonjour = newValue } }
        public var address = "127.0.0.1"
        public var port = 10809
        public var unixSocket = ""
        public var exports: [Export] = []
        public init() {}
    }

    public struct Share: Codable, Equatable, Sendable, Identifiable, Hashable {
        public var name: String
        public var dataset: String
        public var comment = ""
        public var readOnly = false
        public var browseable = true
        public var id: String { name }
        public init(name: String, dataset: String) {
            self.name = name
            self.dataset = dataset
        }
    }

    public struct Smb: Codable, Equatable, Sendable {
        public var enabled = false
        /// Advertise over Bonjour (nil in configs saved before the setting existed: on).
        public var bonjour: Bool?
        public var advertise: Bool { get { bonjour ?? true } set { bonjour = newValue } }
        public var address = "0.0.0.0"
        public var port = 445
        public var serverName = "USERZFS"
        public var workgroup = "WORKGROUP"
        public var minDialect = "2.1"
        public var maxDialect = "3.1.1"
        public var requireSigning = false
        public var requireEncryption = false
        public var shares: [Share] = []
        public init() {}
    }

    public var logLevel = "info"
    public var memoryLimit = "0"
    public var ramdisks: [RamDisk] = []
    public var scan: [String] = []
    public var pools: [Pool] = []
    public var iscsi = Iscsi()
    public var nbd = Nbd()
    public var smb = Smb()

    public init() {}

    public static let logLevels = ["trace", "debug", "info", "warn", "error"]
    public static let dialects = ["1.0", "2.0.2", "2.1", "3.0", "3.0.2", "3.1.1"]

    // MARK: - persistence

    public static func load(from url: URL) -> AppConfig {
        guard let data = try? Data(contentsOf: url),
              let cfg = try? JSONDecoder().decode(AppConfig.self, from: data) else { return AppConfig() }
        return cfg
    }

    public func save(to url: URL) throws {
        let enc = JSONEncoder()
        enc.outputFormatting = [.prettyPrinted, .sortedKeys]
        try FileManager.default.createDirectory(at: url.deletingLastPathComponent(), withIntermediateDirectories: true)
        try enc.encode(self).write(to: url, options: .atomic)
    }

    // MARK: - validation

    /// Parses a size such as "512M", "1G", "4096" into bytes (powers of 1024).
    public static func bytes(_ size: String) -> UInt64? {
        var s = size.trimmingCharacters(in: .whitespaces).uppercased()
        guard !s.isEmpty else { return nil }
        if s.hasSuffix("IB") { s.removeLast(2) } else if s.count > 1, s.hasSuffix("B") { s.removeLast() }
        let shifts: [Character: UInt64] = ["K": 10, "M": 20, "G": 30, "T": 40, "P": 50]
        var shift: UInt64 = 0
        if let last = s.last, let sh = shifts[last] {
            shift = sh
            s.removeLast()
        }
        guard let n = UInt64(s), shift == 0 || n <= (UInt64.max >> shift) else { return nil }
        return n << shift
    }

    static func validName(_ s: String) -> Bool {
        !s.isEmpty && s.rangeOfCharacter(from: CharacterSet(charactersIn: " /:\"'")) == nil
    }

    /// Problems that would make userzfsd reject the configuration.
    public func validate() -> [String] {
        var problems: [String] = []
        var seen = Set<String>()
        for r in ramdisks {
            if !Self.validName(r.name) { problems.append("RAM disk '\(r.name)': invalid name") }
            if !seen.insert(r.name).inserted { problems.append("RAM disk '\(r.name)' is defined twice") }
            guard let b = Self.bytes(r.size), b >= 64 << 20, b % UInt64(r.sectorSize) == 0 else {
                problems.append("RAM disk '\(r.name)': size must be at least 64M and a multiple of the sector size")
                continue
            }
        }
        seen.removeAll()
        for p in pools {
            if !Self.validName(p.name) { problems.append("pool '\(p.name)': invalid name") }
            if !seen.insert(p.name).inserted { problems.append("pool '\(p.name)' is defined twice") }
            if p.devices.count < p.layout.minimumDevices {
                problems.append("pool '\(p.name)': \(p.layout.rawValue) needs at least \(p.layout.minimumDevices) device(s)")
            }
        }
        seen.removeAll()
        for t in iscsi.targets {
            if !t.iqn.hasPrefix("iqn.") && !t.iqn.hasPrefix("eui.") { problems.append("target '\(t.iqn)': not an iqn./eui. name") }
            if !seen.insert(t.iqn).inserted { problems.append("target '\(t.iqn)' is defined twice") }
            if t.auth != "none" && (t.chapUser.isEmpty || t.chapSecret.count < 12) {
                problems.append("target '\(t.iqn)': CHAP needs a user and a secret of at least 12 characters")
            }
            if t.auth == "mutual_chap" && (t.mutualUser.isEmpty || t.mutualSecret.count < 12) {
                problems.append("target '\(t.iqn)': mutual CHAP needs a user and a secret of at least 12 characters")
            }
            var luns = Set<Int>()
            for l in t.luns {
                if !luns.insert(l.lun).inserted { problems.append("target '\(t.iqn)': LUN \(l.lun) is defined twice") }
                problems += Self.checkBackend("LUN \(l.lun) of \(t.iqn)", l.backend, l.path, l.volume, l.size, l.blockSize)
            }
        }
        seen.removeAll()
        for e in nbd.exports {
            if e.name.isEmpty { problems.append("NBD export without a name") }
            if !seen.insert(e.name).inserted { problems.append("NBD export '\(e.name)' is defined twice") }
            problems += Self.checkBackend("NBD export '\(e.name)'", e.backend, e.path, e.volume, e.size, e.blockSize)
        }
        seen.removeAll()
        for s in smb.shares {
            if s.name.isEmpty || s.dataset.isEmpty { problems.append("SMB share needs a name and a dataset") }
            if !seen.insert(s.name).inserted { problems.append("SMB share '\(s.name)' is defined twice") }
        }
        if !(1...65535).contains(iscsi.port) || !(1...65535).contains(nbd.port) || !(1...65535).contains(smb.port) {
            problems.append("ports must be between 1 and 65535")
        }
        return problems
    }

    static func checkBackend(_ what: String, _ b: Backend, _ path: String, _ volume: String, _ size: String,
                             _ blockSize: Int) -> [String] {
        var p: [String] = []
        if blockSize != 512 && blockSize != 4096 { p.append("\(what): block size must be 512 or 4096") }
        switch b {
        case .ram:
            if (bytes(size) ?? 0) == 0 { p.append("\(what): a RAM backend needs a size") }
        case .file:
            if path.isEmpty { p.append("\(what): a file backend needs a path") }
        case .volume:
            if volume.isEmpty { p.append("\(what): a volume backend needs pool/volume") }
        }
        if let n = bytes(size), n % UInt64(blockSize) != 0, b != .volume {
            p.append("\(what): size must be a multiple of the block size")
        }
        return p
    }

    // MARK: - YAML

    static func q(_ s: String) -> String {
        var out = "\""
        for c in s {
            switch c {
            case "\"": out += "\\\""
            case "\\": out += "\\\\"
            case "\n": out += "\\n"
            case "\t": out += "\\t"
            default: out.append(c)
            }
        }
        return out + "\""
    }

    /// userzfs.yaml in the userzfsd format, with the daemon's paths in `paths`.
    public func yaml(paths: ManagedDaemon.Paths) -> String {
        var y = "# userzfs.yaml — written by the UserZFS app. Edit in the app; changes here are replaced.\n\n"
        y += "daemon:\n"
        y += "  control_socket: \(Self.q(paths.socket.path))\n"
        y += "  pid_file: \(Self.q(paths.pidFile.path))\n"
        y += "  log_file: \"\"\n"
        y += "  log_level: \(logLevel)\n"
        y += "  state_dir: \(Self.q(paths.stateDirectory.path))\n\n"
        y += "engine:\n  memory_limit: \(Self.q(memoryLimit))\n\n"

        y += ramdisks.isEmpty ? "ramdisks: []\n\n" : "ramdisks:\n"
        for r in ramdisks { y += "  - name: \(Self.q(r.name))\n    size: \(Self.q(r.size))\n    sector_size: \(r.sectorSize)\n" }
        if !ramdisks.isEmpty { y += "\n" }

        y += scan.isEmpty ? "scan: []\n\n" : "scan:\n" + scan.map { "  - \(Self.q($0))\n" }.joined() + "\n"

        y += pools.isEmpty ? "pools: []\n\n" : "pools:\n"
        for p in pools {
            y += "  - name: \(Self.q(p.name))\n    devices:\n"
            y += p.devices.map { "      - \(Self.q($0))\n" }.joined()
            y += "    import: \(p.importAtStart)\n    readonly: \(p.readOnly)\n    layout: \(p.layout.rawValue)\n"
        }
        if !pools.isEmpty { y += "\n" }

        y += "iscsi:\n  enabled: \(iscsi.enabled)\n  bonjour: \(iscsi.advertise)\n  portal:\n    address: \(Self.q(iscsi.address))\n    port: \(iscsi.port)\n"
        y += "  negotiation:\n    header_digest: \(iscsi.headerDigest ? "crc32c" : "none")\n    data_digest: \(iscsi.dataDigest ? "crc32c" : "none")\n"
        y += iscsi.targets.isEmpty ? "  targets: []\n" : "  targets:\n"
        for t in iscsi.targets {
            y += "    - iqn: \(Self.q(t.iqn))\n      alias: \(Self.q(t.alias))\n      auth:\n        method: \(t.auth)\n"
            if t.auth != "none" { y += "        user: \(Self.q(t.chapUser))\n        secret: \(Self.q(t.chapSecret))\n" }
            if t.auth == "mutual_chap" { y += "        mutual_user: \(Self.q(t.mutualUser))\n        mutual_secret: \(Self.q(t.mutualSecret))\n" }
            y += t.luns.isEmpty ? "      luns: []\n" : "      luns:\n"
            for l in t.luns {
                y += "        - lun: \(l.lun)\n          backend: \(l.backend.rawValue)\n"
                y += Self.backendFields(l.backend, l.path, l.volume, l.size, indent: "          ")
                y += "          block_size: \(l.blockSize)\n          readonly: \(l.readOnly)\n"
            }
        }
        y += "\n"

        y += "nbd:\n  enabled: \(nbd.enabled)\n  bonjour: \(nbd.advertise)\n  listen:\n    address: \(Self.q(nbd.address))\n    port: \(nbd.port)\n"
        y += "  unix_socket: \(Self.q(nbd.unixSocket))\n"
        y += nbd.exports.isEmpty ? "  exports: []\n" : "  exports:\n"
        for e in nbd.exports {
            y += "    - name: \(Self.q(e.name))\n      description: \(Self.q(e.description))\n      backend: \(e.backend.rawValue)\n"
            y += Self.backendFields(e.backend, e.path, e.volume, e.size, indent: "      ")
            y += "      block_size: \(e.blockSize)\n      readonly: \(e.readOnly)\n"
        }
        y += "\n"

        y += "smb:\n  enabled: \(smb.enabled)\n  bonjour: \(smb.advertise)\n  listen:\n    address: \(Self.q(smb.address))\n    port: \(smb.port)\n"
        y += "  server_name: \(Self.q(smb.serverName))\n  workgroup: \(Self.q(smb.workgroup))\n"
        y += "  min_dialect: \(Self.q(smb.minDialect))\n  max_dialect: \(Self.q(smb.maxDialect))\n"
        y += "  require_signing: \(smb.requireSigning)\n  require_encryption: \(smb.requireEncryption)\n"
        y += smb.shares.isEmpty ? "  shares: []\n" : "  shares:\n"
        for s in smb.shares {
            y += "    - name: \(Self.q(s.name))\n      dataset: \(Self.q(s.dataset))\n      comment: \(Self.q(s.comment))\n"
            y += "      readonly: \(s.readOnly)\n      browseable: \(s.browseable)\n"
        }
        return y
    }

    static func backendFields(_ b: Backend, _ path: String, _ volume: String, _ size: String, indent: String) -> String {
        switch b {
        case .ram: return "\(indent)size: \(q(size))\n"
        case .file: return "\(indent)path: \(q(path))\n\(indent)size: \(q(size))\n"
        case .volume: return "\(indent)volume: \(q(volume))\n"
        }
    }

    /// A default iSCSI qualified name for a new target.
    public static func defaultIqn(_ suffix: String) -> String {
        let f = DateFormatter()
        f.dateFormat = "yyyy-MM"
        f.locale = Locale(identifier: "en_US_POSIX")
        return "iqn.\(f.string(from: Date())).com.cetuslab.userzfs:\(suffix)"
    }
}
