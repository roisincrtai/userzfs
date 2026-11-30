// UserZFSApp.swift — UserZFS: administration app for userzfsd.

import SwiftUI
import UserZFSKit

@main
struct UserZFSApp: App {
    @State private var model = AppModel()

    var body: some Scene {
        WindowGroup("UserZFS") {
            ContentView()
                .environment(model)
                .frame(minWidth: 860, minHeight: 540)
                .task { model.start() }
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
    var socketPath: String = UserDefaults.standard.string(forKey: "controlSocket") ?? ControlClient.defaultSocketPath {
        didSet { UserDefaults.standard.set(socketPath, forKey: "controlSocket") }
    }
    var refreshInterval: Double = 2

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

    func start() {
        guard timer == nil else { return }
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
    }

    /// Runs a "zpool …" or "zfs …" command line and returns the daemon's reply.
    func run(_ line: String) async -> String {
        let client = ControlClient(socketPath: socketPath)
        return await Task.detached { () -> String in
            do { return try client.runCommandLine(line) } catch { return "\(error)" }
        }.value
    }

    func setLogLevel(_ level: String) async {
        let client = ControlClient(socketPath: socketPath)
        _ = await Task.detached { try? client.setLogLevel(level) }.value
        await refresh()
    }
}
