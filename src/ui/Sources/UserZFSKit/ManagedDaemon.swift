// ManagedDaemon.swift — runs userzfsd as a child process of the app.
//
// The app owns the daemon: it launches itself as a subprocess
// (`APP --start-userzfs CONFIG`), which calls start_userzfs() from libuserzfsd
// in subprocess mode (see DaemonEntry). The daemon's configuration and
// control socket live in the app's support directory; the app stops the
// daemon when it quits, and the daemon stops by itself if the app dies.

import Foundation

public final class ManagedDaemon: @unchecked Sendable {
    public struct Paths: Sendable, Equatable {
        public var supportDirectory: URL
        public var config: URL { supportDirectory.appendingPathComponent("userzfs.yaml") }
        /// support/run, or — when a socket path there would be too long, as in
        /// the app sandbox's container — a short folder in the temporary directory.
        public var runDirectory: URL {
            let run = supportDirectory.appendingPathComponent("run")
            if run.appendingPathComponent("userzfsd.sock").path.utf8.count <= Self.maxSocketPath { return run }
            // stay in the same app container (the sandboxed daemon can reach nothing else)
            let p = supportDirectory.path
            if let c = p.range(of: "/Library/Containers/"), let data = p.range(of: "/Data/", range: c.upperBound..<p.endIndex) {
                return URL(fileURLWithPath: String(p[..<data.upperBound]) + "tmp/userzfs-run")
            }
            return URL(fileURLWithPath: NSTemporaryDirectory()).appendingPathComponent("userzfs-run")
        }
        /// sun_path holds 104 bytes including the terminating NUL.
        public static let maxSocketPath = 103
        /// Security-scoped bookmarks of folders and files the user chose.
        public var bookmarks: URL { supportDirectory.appendingPathComponent("bookmarks.plist") }
        public var socket: URL { runDirectory.appendingPathComponent("userzfsd.sock") }
        public var pidFile: URL { runDirectory.appendingPathComponent("userzfsd.pid") }
        public var stateDirectory: URL { supportDirectory.appendingPathComponent("state") }

        public init(supportDirectory: URL) { self.supportDirectory = supportDirectory }

        /// ~/Library/Application Support/UserZFS
        public static var standard: Paths {
            let base = FileManager.default.urls(for: .applicationSupportDirectory, in: .userDomainMask).first
                ?? URL(fileURLWithPath: NSHomeDirectory()).appendingPathComponent("Library/Application Support")
            return Paths(supportDirectory: base.appendingPathComponent("UserZFS"))
        }
    }

    public enum State: Equatable, Sendable {
        case stopped
        case starting
        case running(pid: Int32)
        case exited(status: Int32)
        case failed(String)
    }

    /// The program launched as the daemon subprocess (normally the app itself)
    /// and the arguments placed before the configuration path.
    public let executable: URL
    public let launchArguments: [String]
    public let paths: Paths
    public let template: String?
    /// When set, written as the configuration on every start (the app's own
    /// configuration); otherwise a missing configuration is made from `template`.
    public var configText: String?

    private let lock = NSLock()
    private var process: Process?
    private var _state: State = .stopped
    private var _output: [String] = []
    private var partialLine = ""
    private let maxOutputLines = 2000

    /// Called (on a background queue) when the state or output changes.
    public var onChange: (@Sendable () -> Void)?

    public init(executable: URL, launchArguments: [String] = [DaemonEntry.flag], paths: Paths = .standard,
                template: String? = nil) {
        self.executable = executable
        self.launchArguments = launchArguments
        self.paths = paths
        self.template = template
    }

    public var state: State { lock.lock(); defer { lock.unlock() }; return _state }
    public var output: [String] { lock.lock(); defer { lock.unlock() }; return _output }
    public var client: ControlClient { ControlClient(socketPath: paths.socket.path) }
    public var isRunning: Bool { if case .running = state { return true }; return false }

    // MARK: - configuration

    /// The configuration written on first start: the template (the shipped
    /// userzfs.yaml) with the daemon's paths moved into the support directory.
    public static func makeConfig(template: String?, paths: Paths) -> String {
        let base = template ?? """
            daemon:
              control_socket: /var/run/userzfs/userzfsd.sock
              pid_file: /var/run/userzfs/userzfsd.pid
              log_file: ""
              log_level: info
              state_dir: /var/lib/userzfs
            """
        return base
            .replacingOccurrences(of: "/var/run/userzfs/userzfsd.sock", with: paths.socket.path)
            .replacingOccurrences(of: "/var/run/userzfs/userzfsd.pid", with: paths.pidFile.path)
            .replacingOccurrences(of: "/var/lib/userzfs", with: paths.stateDirectory.path)
    }

    /// Creates the support directory and, if missing, the configuration file.
    public func prepare() throws {
        let fm = FileManager.default
        try fm.createDirectory(at: paths.runDirectory, withIntermediateDirectories: true)
        try fm.createDirectory(at: paths.stateDirectory, withIntermediateDirectories: true)
        if let configText {
            try configText.write(to: paths.config, atomically: true, encoding: .utf8)
        } else if !fm.fileExists(atPath: paths.config.path) {
            try Self.makeConfig(template: template, paths: paths).write(to: paths.config, atomically: true, encoding: .utf8)
        }
        if paths.socket.path.utf8.count > Paths.maxSocketPath {
            throw ControlError.connect("control socket path too long (\(paths.socket.path.utf8.count) bytes): \(paths.socket.path)")
        }
    }

    // MARK: - lifecycle

    /// Starts userzfsd and waits until it answers on its control socket.
    public func start(readyTimeout: TimeInterval = 15) throws {
        if isRunning { return }
        try prepare()
        let p = Process()
        p.executableURL = executable
        p.arguments = launchArguments + [paths.config.path]
        let pipe = Pipe()
        p.standardOutput = pipe
        p.standardError = pipe
        p.standardInput = FileHandle.nullDevice
        pipe.fileHandleForReading.readabilityHandler = { [weak self] h in
            let data = h.availableData
            if data.isEmpty { h.readabilityHandler = nil; return }
            self?.append(String(decoding: data, as: UTF8.self))
        }
        p.terminationHandler = { [weak self] proc in
            guard let self else { return }
            self.lock.lock()
            if self.process === proc { self.process = nil }
            self._state = .exited(status: proc.terminationStatus)
            self.lock.unlock()
            self.onChange?()
        }
        setState(.starting)
        do {
            try p.run()
        } catch {
            setState(.failed("cannot start \(executable.path): \(error.localizedDescription)"))
            throw ControlError.connect("cannot start the daemon subprocess: \(error.localizedDescription)")
        }
        lock.lock()
        process = p
        lock.unlock()

        let deadline = Date().addingTimeInterval(readyTimeout)
        while Date() < deadline {
            if !p.isRunning {
                let tail = output.suffix(5).joined(separator: "\n")
                setState(.failed("userzfsd exited during startup: \(tail)"))
                throw ControlError.connect("userzfsd exited during startup: \(tail)")
            }
            if (try? client.ping()) == true {
                setState(.running(pid: p.processIdentifier))
                return
            }
            Thread.sleep(forTimeInterval: 0.1)
        }
        p.terminate()
        setState(.failed("userzfsd did not become ready within \(Int(readyTimeout)) s"))
        throw ControlError.connect("userzfsd did not become ready")
    }

    /// Stops the daemon: an orderly shutdown request, then SIGTERM, then SIGKILL.
    public func stop(timeout: TimeInterval = 10) {
        lock.lock()
        let p = process
        lock.unlock()
        guard let p, p.isRunning else { return }
        _ = try? client.requestRaw("daemon.shutdown")
        if waitForExit(p, timeout) { return }
        p.terminate()  // SIGTERM
        if waitForExit(p, 3) { return }
        kill(p.processIdentifier, SIGKILL)
        _ = waitForExit(p, 2)
    }

    public func restart() throws {
        stop()
        try start()
    }

    // MARK: - helpers

    private func waitForExit(_ p: Process, _ seconds: TimeInterval) -> Bool {
        let deadline = Date().addingTimeInterval(seconds)
        while p.isRunning && Date() < deadline { Thread.sleep(forTimeInterval: 0.05) }
        return !p.isRunning
    }

    private func setState(_ s: State) {
        lock.lock()
        _state = s
        lock.unlock()
        onChange?()
    }

    private func append(_ text: String) {
        lock.lock()
        let combined = partialLine + text
        var lines = combined.components(separatedBy: "\n")
        partialLine = lines.removeLast()
        _output.append(contentsOf: lines)
        if _output.count > maxOutputLines { _output.removeFirst(_output.count - maxOutputLines) }
        lock.unlock()
        if !lines.isEmpty { onChange?() }
    }
}
