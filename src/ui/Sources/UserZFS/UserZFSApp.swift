// UserZFSApp.swift — UserZFS: administration app for userzfsd.

import AppKit
import SwiftUI
import UserZFSKit

/// Stops the app's userzfsd before the app exits.
final class AppDelegate: NSObject, NSApplicationDelegate {
    var model: AppModel?

    func applicationShouldTerminate(_ sender: NSApplication) -> NSApplication.TerminateReply {
        guard let daemon = model?.managedDaemon, daemon.isRunning else { return .terminateNow }
        DispatchQueue.global().async {
            daemon.stop()
            DispatchQueue.main.async { sender.reply(toApplicationShouldTerminate: true) }
        }
        return .terminateLater
    }

    func applicationShouldTerminateAfterLastWindowClosed(_ sender: NSApplication) -> Bool { true }
}

struct UserZFSApp: App {
    @NSApplicationDelegateAdaptor(AppDelegate.self) private var delegate
    @State private var model = AppModel()

    var body: some Scene {
        WindowGroup("UserZFS") {
            ContentView()
                .environment(model)
                .frame(minWidth: 860, minHeight: 540)
                .task {
                    delegate.model = model
                    model.start()
                }
        }
        .commands {
            CommandGroup(after: .toolbar) {
                Button("Refresh") { Task { await model.refresh() } }
                    .keyboardShortcut("r")
            }
        }

        Settings {
            SettingsView()
                .environment(model)
                .frame(width: 460)
        }
    }
}

/// Holds everything the views show and refreshes it from userzfsd.
@MainActor
@Observable
final class AppModel {
    /// Connect to an externally started userzfsd instead of running the
    /// app's own (for development).
    var useExternalDaemon: Bool = UserDefaults.standard.bool(forKey: "useExternalDaemon") {
        didSet { UserDefaults.standard.set(useExternalDaemon, forKey: "useExternalDaemon") }
    }
    var externalSocketPath: String = UserDefaults.standard.string(forKey: "controlSocket") ?? ControlClient.defaultSocketPath {
        didSet { UserDefaults.standard.set(externalSocketPath, forKey: "controlSocket") }
    }
    var refreshInterval: Double = 2

    /// The app's own daemon: this executable relaunched as a subprocess that
    /// calls start_userzfs() from the bundled libuserzfsd.
    let managedDaemon: ManagedDaemon? = {
        guard DaemonEntry.libraryURL != nil, let exe = Bundle.main.executableURL else { return nil }
        let template = Bundle.main.url(forResource: "userzfs", withExtension: "yaml")
            .flatMap { try? String(contentsOf: $0, encoding: .utf8) }
        return ManagedDaemon(executable: exe, template: template)
    }()
    private(set) var daemonState: String = "not started"
    private(set) var daemonLog: [String] = []

    var socketPath: String {
        if !useExternalDaemon, let d = managedDaemon { return d.paths.socket.path }
        return externalSocketPath
    }

    private(set) var connected = false
    private(set) var lastError: String?
    private(set) var lastRefresh: Date?
    private(set) var version: VersionInfo?
    private(set) var status: DaemonStatus?
    private(set) var iscsi: IscsiStatus?
    private(set) var nbd: NbdStatus?
    private(set) var smb: SmbStatus?
    private(set) var configuredPools: [String] = []

    private var timer: Task<Void, Never>?

    // Performance plots (Performance pane).
    var statsSource: StatsSource = .all {
        didSet { if statsSource != oldValue { clearPlots() } }
    }
    @ObservationIgnored let readMBPlot = RealtimePlotViewModel(title: "Read", yAxisLabel: "MB/s", lineColor: .plotRead)
    @ObservationIgnored let writeMBPlot = RealtimePlotViewModel(title: "Write", yAxisLabel: "MB/s", lineColor: .plotWrite)
    @ObservationIgnored let readIopsPlot = RealtimePlotViewModel(title: "Read", yAxisLabel: "IOPS", lineColor: .plotRead)
    @ObservationIgnored let writeIopsPlot = RealtimePlotViewModel(title: "Write", yAxisLabel: "IOPS", lineColor: .plotWrite)
    private(set) var rates = IoRates()
    private(set) var latestStats: DaemonStats?
    @ObservationIgnored private var previousStats: DaemonStats?

    private func clearPlots() {
        for p in [readMBPlot, writeMBPlot, readIopsPlot, writeIopsPlot] { p.clear() }
        previousStats = nil
        rates = IoRates()
    }

    private func sample(_ stats: DaemonStats?) {
        guard let stats else { return }
        latestStats = stats
        if let prev = previousStats, stats.timeMs > prev.timeMs {
            rates = IoRates(from: prev, to: stats, source: statsSource)
            readMBPlot.addDataPoint(rates.readMBps)
            writeMBPlot.addDataPoint(rates.writeMBps)
            readIopsPlot.addDataPoint(rates.readIops)
            writeIopsPlot.addDataPoint(rates.writeIops)
        }
        previousStats = stats
    }

    func start() {
        guard timer == nil else { return }
        if let daemon = managedDaemon {
            daemon.onChange = { [weak self] in
                Task { @MainActor in self?.syncDaemon() }
            }
            if !useExternalDaemon { startManagedDaemon() }
        } else if !useExternalDaemon {
            daemonState = "libuserzfsd not found (running outside the app bundle?)"
        }
        timer = Task { [weak self] in
            while !Task.isCancelled {
                await self?.refresh()
                let interval = self?.refreshInterval ?? 2
                try? await Task.sleep(for: .seconds(interval))
            }
        }
    }

    func refresh() async {
        let client = ControlClient(socketPath: socketPath)
        struct Snapshot: Sendable {
            var version: VersionInfo?
            var status: DaemonStatus?
            var iscsi: IscsiStatus?
            var nbd: NbdStatus?
            var smb: SmbStatus?
            var pools: [String] = []
            var stats: DaemonStats?
            var error: String?
        }
        let snap = await Task.detached { () -> Snapshot in
            var s = Snapshot()
            do {
                s.version = try client.version()
                s.status = try client.status()
                s.iscsi = try client.iscsiStatus()
                s.nbd = try? client.nbdStatus()
                s.smb = try client.smbStatus()
                s.pools = (try? client.zpoolList().configuredNotImported) ?? []
                s.stats = try? client.stats()
            } catch {
                s.error = "\(error)"
            }
            return s
        }.value
        lastRefresh = Date()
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
        configuredPools = snap.pools
        sample(snap.stats)
    }

    func startManagedDaemon() {
        guard let daemon = managedDaemon else { return }
        daemonState = "starting"
        Task.detached {
            do { try daemon.start() } catch {}
            await MainActor.run { [weak self] in
                self?.syncDaemon()
            }
            await self.refresh()
        }
    }

    func restartManagedDaemon() {
        guard let daemon = managedDaemon else { return }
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

    func setLogLevel(_ level: String) async {
        let client = ControlClient(socketPath: socketPath)
        _ = await Task.detached { try? client.setLogLevel(level) }.value
        await refresh()
    }
}
