// AppModel.swift — state of the UserZFS app: its configuration, the daemon
// it runs, live status from the daemon, and every management operation.

import AppKit
import SwiftUI
import UserZFSKit

/// Sheets the app can show.
enum AppSheet: Identifiable, Equatable {
    case createPool
    case importPool
    case createRamDisk
    case createFilesystem(parent: String)
    case createVolume(parent: String)
    case snapshot(dataset: String)
    case clone(snapshot: String)
    case rename(dataset: String)
    case editTarget(index: Int?)
    case editLun(target: Int, index: Int?)
    case editExport(index: Int?)
    case editShare(index: Int?)

    var id: String {
        switch self {
        case .createPool: return "createPool"
        case .importPool: return "importPool"
        case .createRamDisk: return "createRamDisk"
        case .createFilesystem(let p): return "fs:" + p
        case .createVolume(let p): return "vol:" + p
        case .snapshot(let d): return "snap:" + d
        case .clone(let s): return "clone:" + s
        case .rename(let d): return "rename:" + d
        case .editTarget(let i): return "target:\(i ?? -1)"
        case .editLun(let t, let i): return "lun:\(t):\(i ?? -1)"
        case .editExport(let i): return "export:\(i ?? -1)"
        case .editShare(let i): return "share:\(i ?? -1)"
        }
    }
}

/// Destructive actions that need confirmation.
enum Confirmation: Identifiable, Equatable {
    case destroyPool(String)
    case removePool(String)
    case destroyDataset(String)
    case rollback(String)
    case deleteRamDisk(String)

    var id: String {
        switch self {
        case .destroyPool(let n): return "dp:" + n
        case .removePool(let n): return "rp:" + n
        case .destroyDataset(let n): return "dd:" + n
        case .rollback(let n): return "rb:" + n
        case .deleteRamDisk(let n): return "dr:" + n
        }
    }
}

@MainActor
@Observable
final class AppModel {
    // MARK: configuration (the app's own)

    let paths = ManagedDaemon.Paths.standard
    var configURL: URL { paths.supportDirectory.appendingPathComponent("config.json") }
    var config: AppConfig {
        didSet {
            guard config != oldValue else { return }
            try? config.save(to: configURL)
            needsApply = true
        }
    }
    /// The saved configuration differs from what the running daemon uses.
    private(set) var needsApply = false
    var configProblems: [String] { config.validate() }

    // MARK: daemon

    var useExternalDaemon: Bool = UserDefaults.standard.bool(forKey: "useExternalDaemon") {
        didSet { UserDefaults.standard.set(useExternalDaemon, forKey: "useExternalDaemon") }
    }
    var externalSocketPath: String = UserDefaults.standard.string(forKey: "controlSocket") ?? ControlClient.defaultSocketPath {
        didSet { UserDefaults.standard.set(externalSocketPath, forKey: "controlSocket") }
    }
    var refreshInterval: Double = 2

    /// The app's own daemon: this executable relaunched as a subprocess that
    /// calls start_userzfs() from the bundled libuserzfsd.
    let managedDaemon: ManagedDaemon?
    private(set) var daemonState: String = "not started"
    private(set) var daemonLog: [String] = []

    var socketPath: String {
        if !useExternalDaemon, let d = managedDaemon { return d.paths.socket.path }
        return externalSocketPath
    }
    var client: ControlClient { ControlClient(socketPath: socketPath) }

    // MARK: live state

    private(set) var connected = false
    private(set) var lastError: String?
    private(set) var version: VersionInfo?
    private(set) var status: DaemonStatus?
    private(set) var iscsi: IscsiStatus?
    private(set) var nbd: NbdStatus?
    private(set) var smb: SmbStatus?
    private(set) var poolListing = PoolListing()
    private(set) var datasets: [DatasetInfo] = []
    private(set) var ramDisks: [DeviceEntry] = []
    private(set) var scanResult: ScanResult?
    var datasetTrees: [String: [DatasetNode]] { DatasetNode.trees(datasets) }
    /// Configured pools plus any pool the daemon reports.
    var poolNames: [String] {
        var names = config.pools.map(\.name)
        for p in poolListing.pools where !names.contains(p.name) { names.append(p.name) }
        return names
    }

    // MARK: UI state

    /// Sidebar selection; see `Sidebar` for the tags.
    var selection: String? = Sidebar.root
    var sheet: AppSheet?
    var confirmation: Confirmation?
    /// Result of the last operation, shown as an alert.
    var outcome: OperationOutcome?
    private(set) var busy = false

    // MARK: performance

    /// Live I/O plots of every object the daemon reports, so a selected pool,
    /// dataset or share shows its history at once.
    @ObservationIgnored private var plotSets: [String: PlotSet] = [:]
    private(set) var latestStats: DaemonStats?
    @ObservationIgnored private var previousStats: DaemonStats?
    @ObservationIgnored private var timer: Task<Void, Never>?

    func plots(_ key: String) -> PlotSet {
        if let p = plotSets[key] { return p }
        let p = PlotSet()
        plotSets[key] = p
        return p
    }

    init() {
        config = AppConfig.load(from: ManagedDaemon.Paths.standard.supportDirectory.appendingPathComponent("config.json"))
        if DaemonEntry.libraryURL != nil, let exe = Bundle.main.executableURL {
            managedDaemon = ManagedDaemon(executable: exe)
        } else {
            managedDaemon = nil
        }
    }

    // MARK: - lifecycle

    func start() {
        guard timer == nil else { return }
        FolderAccess.activateAll(in: paths.bookmarks)
        try? config.save(to: configURL)  // first launch: create the app's own configuration
        if let daemon = managedDaemon {
            daemon.onChange = { [weak self] in Task { @MainActor in self?.syncDaemon() } }
            if !useExternalDaemon { startManagedDaemon() }
        } else if !useExternalDaemon {
            daemonState = "libuserzfsd not found (running outside the app bundle?)"
        }
        timer = Task { [weak self] in
            while !Task.isCancelled {
                await self?.refresh()
                try? await Task.sleep(for: .seconds(self?.refreshInterval ?? 2))
            }
        }
    }

    func startManagedDaemon() {
        guard let daemon = managedDaemon else { return }
        daemon.configText = config.yaml(paths: daemon.paths)
        daemonState = "starting"
        needsApply = false
        Task.detached {
            do { try daemon.start() } catch {}
            await MainActor.run { [weak self] in self?.syncDaemon() }
            await self.refresh()
        }
    }

    /// Writes userzfs.yaml from the configuration and restarts the daemon with it.
    func apply() {
        guard configProblems.isEmpty else {
            outcome = OperationOutcome(ok: false, message: "Fix the configuration first:\n" + configProblems.joined(separator: "\n"))
            return
        }
        guard let daemon = managedDaemon, !useExternalDaemon else {
            outcome = OperationOutcome(ok: false, message: "An external userzfsd is managed outside the app.")
            return
        }
        daemon.configText = config.yaml(paths: daemon.paths)
        needsApply = false
        daemonState = "restarting"
        Task.detached {
            daemon.stop()
            do { try daemon.start() } catch {}
            await MainActor.run { [weak self] in self?.syncDaemon() }
            await self.refresh()
        }
    }

    func stopManagedDaemon() {
        guard let daemon = managedDaemon else { return }
        Task.detached {
            daemon.stop()
            await MainActor.run { [weak self] in self?.syncDaemon() }
            await self.refresh()
        }
    }

    private func syncDaemon() {
        guard let daemon = managedDaemon else { return }
        switch daemon.state {
        case .stopped: daemonState = "stopped"
        case .starting: daemonState = "starting"
        case .running(let pid): daemonState = "running (pid \(pid))"
        case .exited(let status): daemonState = "exited (status \(status))"
        case .failed(let message): daemonState = "failed: \(message)"
        }
        daemonLog = daemon.output
    }

    // MARK: - refresh

    func refresh() async {
        let client = self.client
        struct Snapshot: Sendable {
            var version: VersionInfo?
            var status: DaemonStatus?
            var iscsi: IscsiStatus?
            var nbd: NbdStatus?
            var smb: SmbStatus?
            var pools = PoolListing()
            var datasets: [DatasetInfo] = []
            var ramDisks: [DeviceEntry] = []
            var stats: DaemonStats?
            var error: String?
        }
        let snap = await Task.detached { () -> Snapshot in
            var s = Snapshot()
            do {
                s.version = try client.version()
                s.status = try client.status()
                s.iscsi = try? client.iscsiStatus()
                s.nbd = try? client.nbdStatus()
                s.smb = try? client.smbStatus()
                s.pools = (try? client.poolListing()) ?? PoolListing()
                s.datasets = (try? client.datasetListing().datasets) ?? []
                s.ramDisks = (try? client.ramDisks()) ?? []
                s.stats = try? client.stats()
            } catch {
                s.error = "\(error)"
            }
            return s
        }.value
        if let error = snap.error {
            connected = false
            lastError = error
            return
        }
        connected = true
        lastError = nil
        version = snap.version
        status = snap.status
        iscsi = snap.iscsi
        nbd = snap.nbd
        smb = snap.smb
        poolListing = snap.pools
        datasets = snap.datasets
        ramDisks = snap.ramDisks
        sample(snap.stats)
    }

    private func sample(_ stats: DaemonStats?) {
        guard let stats else { return }
        latestStats = stats
        if let prev = previousStats, stats.timeMs > prev.timeMs {
            for key in Set(stats.objects.keys).union([StatsKey.all]) {
                plots(key).add(IoRates(from: prev, to: stats, key: key), total: stats.counters(for: key) ?? IoCounters())
            }
        }
        previousStats = stats
    }

    // MARK: - chosen folders (app sandbox)

    /// Remembers access to a folder or file the user picked, for the app and its daemon.
    func rememberAccess(_ url: URL) {
        FolderAccess.remember(url, in: paths.bookmarks)
    }

    // MARK: - operations

    /// Runs a pool/dataset operation, shows its outcome, refreshes.
    func perform(_ op: ZfsOperation) {
        let client = self.client
        busy = true
        Task {
            let result = await Task.detached { client.perform(op) }.value
            busy = false
            outcome = result
            await refresh()
        }
    }

    func setLogLevel(_ level: String) {
        config.logLevel = level
        let client = self.client
        Task {
            _ = await Task.detached { try? client.setLogLevel(level) }.value
            needsApply = false  // applied live
            await refresh()
        }
    }

    // RAM disks: applied live and kept in the configuration.
    func createRamDisk(name: String, size: String, sectorSize: Int) {
        let client = self.client
        Task {
            let r = await Task.detached { client.createRamDisk(name: name, size: size, sectorSize: sectorSize) }.value
            if r.ok {
                var cfg = config
                cfg.ramdisks.append(.init(name: name, size: size, sectorSize: sectorSize))
                let wasPending = needsApply
                config = cfg
                needsApply = wasPending  // already live
            }
            outcome = r
            await refresh()
        }
    }

    func deleteRamDisk(name: String) {
        let client = self.client
        Task {
            let r = await Task.detached { client.destroyRamDisk(name: name) }.value
            if r.ok {
                let wasPending = needsApply
                config.ramdisks.removeAll { $0.name == name }
                needsApply = wasPending
            }
            outcome = r
            await refresh()
        }
    }

    func runScan(paths: [String]? = nil) {
        let client = self.client
        let targets = paths ?? config.scan
        Task {
            do {
                let r = try await Task.detached { try client.scan(paths: targets) }.value
                scanResult = r
            } catch {
                outcome = OperationOutcome(ok: false, message: "\(error)")
            }
        }
    }

    /// Creates a pool on new files in `folder` (the files are made first), or
    /// on existing devices. The pool is kept in the configuration so it is
    /// imported when the daemon starts.
    func createPool(name: String, layout: AppConfig.PoolLayout, folder: URL?, fileCount: Int, fileSize: String,
                    devices: [String]) {
        let client = self.client
        busy = true
        Task {
            var specs = devices
            var messages: [String] = []
            if let folder {
                for i in 0..<fileCount {
                    let path = folder.appendingPathComponent("\(name)-\(i).img").path
                    let r = await Task.detached { client.makeFile(path: path, size: fileSize) }.value
                    if !r.ok {
                        busy = false
                        outcome = OperationOutcome(ok: false, message: r.message)
                        return
                    }
                    specs.append(path)
                }
                messages.append("Created \(fileCount) file(s) of \(fileSize) in \(folder.path).")
            }
            let op = ZfsOperation.createPool(name, layout: layout, devices: specs)
            let r = await Task.detached { client.perform(op) }.value
            messages.append(r.message)
            var pool = AppConfig.Pool(name: name, layout: layout, devices: specs, fileFolder: folder?.path)
            pool.importAtStart = true
            config.pools.removeAll { $0.name == name }
            config.pools.append(pool)
            if let folder, !config.scan.contains(folder.path) { config.scan.append(folder.path) }
            busy = false
            outcome = OperationOutcome(ok: r.ok, message: messages.joined(separator: "\n"))
            selection = Sidebar.pool(name)
            await refresh()
        }
    }

    /// Removes a pool from the configuration; optionally moves its files to the Trash.
    func removePoolFromConfiguration(_ name: String, trashFiles: Bool) {
        guard let pool = config.pools.first(where: { $0.name == name }) else { return }
        var trashed = 0
        if trashFiles {
            for d in pool.devices where !d.hasPrefix("ram:") && !d.hasPrefix("/dev/") {
                if (try? FileManager.default.trashItem(at: URL(fileURLWithPath: d), resultingItemURL: nil)) != nil { trashed += 1 }
            }
        }
        config.pools.removeAll { $0.name == name }
        if selection == Sidebar.pool(name) { selection = Sidebar.pools }
        outcome = OperationOutcome(ok: true, message: "Removed \(name) from the configuration" + (trashFiles ? "; moved \(trashed) file(s) to the Trash." : "."))
    }

    func revealConfiguration() {
        NSWorkspace.shared.activateFileViewerSelecting([paths.config])
    }
}

/// Read/write throughput and IOPS plots of one object.
@MainActor
@Observable
final class PlotSet {
    @ObservationIgnored let readMB = RealtimePlotViewModel(title: "Read", yAxisLabel: "MB/s", lineColor: .plotRead)
    @ObservationIgnored let writeMB = RealtimePlotViewModel(title: "Write", yAxisLabel: "MB/s", lineColor: .plotWrite)
    @ObservationIgnored let readIops = RealtimePlotViewModel(title: "Read", yAxisLabel: "IOPS", lineColor: .plotRead)
    @ObservationIgnored let writeIops = RealtimePlotViewModel(title: "Write", yAxisLabel: "IOPS", lineColor: .plotWrite)
    private(set) var rates = IoRates()
    private(set) var total = IoCounters()

    func add(_ r: IoRates, total t: IoCounters) {
        rates = r
        total = t
        readMB.addDataPoint(r.readMBps)
        writeMB.addDataPoint(r.writeMBps)
        readIops.addDataPoint(r.readIops)
        writeIops.addDataPoint(r.writeIops)
    }
}
