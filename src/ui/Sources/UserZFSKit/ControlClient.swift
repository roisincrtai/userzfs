// ControlClient.swift — userzfsd control protocol client.
//
// Transport: Unix-domain stream socket. Each message is a 4-byte big-endian
// length followed by UTF-8 JSON. Requests are {"cmd": ..., "args": {...}};
// responses are {"ok": true, "result": ...} or {"ok": false, "error": ..., "code": ...}.

import Foundation

public enum ControlError: Error, Equatable, CustomStringConvertible {
    case connect(String)
    case transport(String)
    case protocolError(String)
    case daemon(message: String, code: Int)

    public var description: String {
        switch self {
        case .connect(let m): return "cannot reach userzfsd: \(m)"
        case .transport(let m): return "connection error: \(m)"
        case .protocolError(let m): return "protocol error: \(m)"
        case .daemon(let m, _): return m
        }
    }
}

public enum Frame {
    public static let maxLength = 16 << 20

    public static func encode(_ body: Data) -> Data {
        var out = Data(capacity: 4 + body.count)
        let n = UInt32(body.count)
        out.append(contentsOf: [UInt8(n >> 24 & 0xff), UInt8(n >> 16 & 0xff), UInt8(n >> 8 & 0xff), UInt8(n & 0xff)])
        out.append(body)
        return out
    }

    public static func length(of header: Data) -> Int {
        let b = [UInt8](header.prefix(4))
        return Int(b[0]) << 24 | Int(b[1]) << 16 | Int(b[2]) << 8 | Int(b[3])
    }
}

/// A connection to userzfsd. Each call opens a short-lived connection, so
/// the client can be used from any thread.
public final class ControlClient: @unchecked Sendable {
    public static let defaultSocketPath = "/var/run/userzfs/userzfsd.sock"

    public let socketPath: String
    public var timeout: TimeInterval = 10

    public init(socketPath: String = ControlClient.defaultSocketPath) {
        self.socketPath = socketPath
    }

    /// Sends a raw request and returns the decoded JSON response object.
    public func requestRaw(_ cmd: String, args: [String: Any] = [:]) throws -> [String: Any] {
        let body = try JSONSerialization.data(withJSONObject: ["cmd": cmd, "args": args])
        let fd = try connect()
        defer { close(fd) }
        try writeAll(fd, Frame.encode(body))
        let header = try readExactly(fd, 4)
        let length = Frame.length(of: header)
        guard length > 0, length <= Frame.maxLength else {
            throw ControlError.protocolError("bad frame length \(length)")
        }
        let payload = try readExactly(fd, length)
        guard let obj = try JSONSerialization.jsonObject(with: payload) as? [String: Any] else {
            throw ControlError.protocolError("response is not a JSON object")
        }
        return obj
    }

    /// Sends a request and decodes `result` as `T`; daemon errors throw.
    public func call<T: Decodable>(_ cmd: String, args: [String: Any] = [:], as type: T.Type = T.self) throws -> T {
        let obj = try requestRaw(cmd, args: args)
        return try Self.decodeResult(obj, as: type)
    }

    public static func decodeResult<T: Decodable>(_ obj: [String: Any], as type: T.Type = T.self) throws -> T {
        guard (obj["ok"] as? Bool) == true else {
            throw ControlError.daemon(message: obj["error"] as? String ?? "unknown error",
                                      code: obj["code"] as? Int ?? -1)
        }
        let result = obj["result"] ?? [String: Any]()
        let data = try JSONSerialization.data(withJSONObject: result, options: [.fragmentsAllowed])
        let decoder = JSONDecoder()
        decoder.keyDecodingStrategy = .convertFromSnakeCase
        do {
            return try decoder.decode(T.self, from: data)
        } catch {
            throw ControlError.protocolError("cannot decode result: \(error)")
        }
    }

    // MARK: - convenience

    public func ping() throws -> Bool { try call("daemon.ping", as: Ping.self).pong }
    public func version() throws -> VersionInfo { try call("daemon.version") }
    public func status() throws -> DaemonStatus { try call("daemon.status") }
    public func stats() throws -> DaemonStats { try call("daemon.stats") }
    public func iscsiStatus() throws -> IscsiStatus { try call("iscsi.status") }
    public func nbdStatus() throws -> NbdStatus { try call("nbd.status") }
    public func smbStatus() throws -> SmbStatus { try call("smb.status") }
    public func zpoolList() throws -> ZpoolList { try call("zpool.list", args: ["argv": [String]()]) }
    public func zfsList() throws -> ZfsList { try call("zfs.list", args: ["argv": [String]()]) }
    public func setLogLevel(_ level: String) throws -> LogLevel { try call("daemon.log_level", args: ["level": level]) }

    /// Runs a zpool/zfs command line such as "zpool status -v" and returns the
    /// pretty-printed JSON response.
    public func runCommandLine(_ line: String) throws -> String {
        var words = line.split(separator: " ").map(String.init)
        guard words.count >= 2, words[0] == "zpool" || words[0] == "zfs" else {
            throw ControlError.protocolError("commands start with 'zpool' or 'zfs' and a subcommand")
        }
        let group = words.removeFirst()
        var sub = words.removeFirst()
        if sub == "recv" { sub = "receive" }
        if sub == "snap" { sub = "snapshot" }
        if sub == "umount" { sub = "unmount" }
        let obj = try requestRaw("\(group).\(sub)", args: ["argv": words])
        let data = try JSONSerialization.data(withJSONObject: obj, options: [.prettyPrinted, .sortedKeys])
        return String(decoding: data, as: UTF8.self)
    }

    // MARK: - socket I/O

    private func connect() throws -> Int32 {
        let fd = socket(AF_UNIX, SOCK_STREAM, 0)
        guard fd >= 0 else { throw ControlError.connect(String(cString: strerror(errno))) }
        var one: Int32 = 1
        setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, socklen_t(MemoryLayout<Int32>.size))
        var tv = timeval(tv_sec: Int(timeout), tv_usec: 0)
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, socklen_t(MemoryLayout<timeval>.size))
        setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, socklen_t(MemoryLayout<timeval>.size))

        var addr = sockaddr_un()
        addr.sun_family = sa_family_t(AF_UNIX)
        let pathBytes = Array(socketPath.utf8)
        let capacity = MemoryLayout.size(ofValue: addr.sun_path)
        guard pathBytes.count < capacity else {
            close(fd)
            throw ControlError.connect("socket path longer than \(capacity - 1) bytes: \(socketPath)")
        }
        withUnsafeMutableBytes(of: &addr.sun_path) { raw in
            raw.copyBytes(from: pathBytes)
            raw[pathBytes.count] = 0
        }
        let len = socklen_t(MemoryLayout<sockaddr_un>.size)
        let rc = withUnsafePointer(to: &addr) {
            $0.withMemoryRebound(to: sockaddr.self, capacity: 1) { Darwin.connect(fd, $0, len) }
        }
        guard rc == 0 else {
            let msg = String(cString: strerror(errno))
            close(fd)
            throw ControlError.connect("\(socketPath): \(msg)")
        }
        return fd
    }

    private func writeAll(_ fd: Int32, _ data: Data) throws {
        try data.withUnsafeBytes { (raw: UnsafeRawBufferPointer) in
            var offset = 0
            while offset < raw.count {
                let n = Darwin.write(fd, raw.baseAddress!.advanced(by: offset), raw.count - offset)
                if n < 0 {
                    if errno == EINTR { continue }
                    throw ControlError.transport(String(cString: strerror(errno)))
                }
                offset += n
            }
        }
    }

    private func readExactly(_ fd: Int32, _ count: Int) throws -> Data {
        var buffer = [UInt8](repeating: 0, count: count)
        var offset = 0
        while offset < count {
            let n = buffer.withUnsafeMutableBytes { Darwin.read(fd, $0.baseAddress!.advanced(by: offset), count - offset) }
            if n == 0 { throw ControlError.transport("connection closed") }
            if n < 0 {
                if errno == EINTR { continue }
                throw ControlError.transport(String(cString: strerror(errno)))
            }
            offset += n
        }
        return Data(buffer)
    }
}
