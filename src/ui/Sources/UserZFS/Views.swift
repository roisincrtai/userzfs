// Views.swift — the UserZFS window: sidebar with the pool tree, detail
// panes, sheets, confirmations and operation results.

import SwiftUI
import UserZFSKit

// MARK: - window

struct ContentView: View {
    @Environment(AppModel.self) private var model
    @Environment(\.openWindow) private var openWindow

    var body: some View {
        @Bindable var m = model
        NavigationSplitView {
            SidebarView()
                .navigationSplitViewColumnWidth(min: 240, ideal: 280)
                .safeAreaInset(edge: .bottom) { ConnectionBadge().padding(10) }
        } detail: {
            VStack(spacing: 0) {
                if !model.connected { DisconnectedBar() }
                if model.needsApply { ApplyBar() }
                detail.frame(maxWidth: .infinity, maxHeight: .infinity)
            }
            .toolbar {
                ToolbarItemGroup {
                    Menu {
                        Button("New Pool…") { model.sheet = .createPool }
                        Button("Import Pool…") { model.sheet = .importPool }
                        Button("New RAM Disk…") { model.sheet = .createRamDisk }
                    } label: {
                        Label("New", systemImage: "plus")
                    }
                    Button { openWindow(id: DaemonLogWindow.id) } label: { Label("Daemon Log", systemImage: "doc.text") }
                    Button { Task { await model.refresh() } } label: { Label("Refresh", systemImage: "arrow.clockwise") }
                }
            }
        }
        .sheet(item: $m.sheet) { sheet in
            SheetView(sheet: sheet).environment(model)
        }
        .confirmationDialog(confirmTitle, isPresented: confirmBinding, presenting: model.confirmation) { c in
            confirmButtons(c)
        } message: { c in
            Text(confirmMessage(c))
        }
        .alert(model.outcome?.ok == true ? "Done" : "Not completed", isPresented: outcomeBinding, presenting: model.outcome) { _ in
            Button("OK") {}
        } message: { o in
            Text(o.message)
        }
        .overlay(alignment: .top) {
            if model.busy { ProgressView().padding(8).background(.regularMaterial, in: Capsule()).padding(.top, 8) }
        }
    }

    @ViewBuilder
    private var detail: some View {
        let sel = model.selection ?? Sidebar.root
        Group {
            if let n = Sidebar.value(sel, "pool:") {
                PoolDetailView(pool: n)
            } else if let n = Sidebar.value(sel, "ds:") ?? Sidebar.value(sel, "dt:") {
                DatasetDetailView(name: n)
            } else if let iqn = Sidebar.value(sel, "target:") {
                TargetDetailView(iqn: iqn)
            } else if let (iqn, lun) = Sidebar.lunParts(sel) {
                LunDetailView(iqn: iqn, lun: lun)
            } else if let n = Sidebar.value(sel, "export:") {
                ExportDetailView(name: n)
            } else if let n = Sidebar.value(sel, "share:") {
                ShareDetailView(name: n)
            } else {
                switch sel {
                case Sidebar.pools: PoolsView()
                case Sidebar.datasets: DatasetsListView(type: nil)
                case Sidebar.filesystems: DatasetsListView(type: .filesystem)
                case Sidebar.volumes: DatasetsListView(type: .volume)
                case Sidebar.snapshots: DatasetsListView(type: .snapshot)
                case Sidebar.sharing: SharingOverviewView()
                case Sidebar.iscsi: IscsiEditorView()
                case Sidebar.smb: SmbEditorView()
                case Sidebar.nbd: NbdEditorView()
                default: OverviewView()
                }
            }
        }
        .id(sel)
    }

    // MARK: confirmations

    private var confirmBinding: Binding<Bool> {
        Binding(get: { model.confirmation != nil }, set: { if !$0 { model.confirmation = nil } })
    }
    private var outcomeBinding: Binding<Bool> {
        Binding(get: { model.outcome != nil }, set: { if !$0 { model.outcome = nil } })
    }

    private var confirmTitle: String {
        switch model.confirmation {
        case .destroyPool(let n): return "Destroy pool \(n)?"
        case .removePool(let n): return "Remove \(n) from the configuration?"
        case .destroyDataset(let n): return "Destroy \(n)?"
        case .rollback(let n): return "Roll back to \(n)?"
        case .deleteRamDisk(let n): return "Delete RAM disk \(n)?"
        case nil: return ""
        }
    }

    private func confirmMessage(_ c: Confirmation) -> String {
        switch c {
        case .destroyPool: return "All datasets, volumes and snapshots in the pool are destroyed. This cannot be undone."
        case .removePool: return "The pool is no longer imported at startup. Its devices are left untouched unless you also move its files to the Trash."
        case .destroyDataset(let n): return n.contains("@") ? "The snapshot is destroyed." : "The dataset, its children and their snapshots are destroyed. This cannot be undone."
        case .rollback: return "Changes made after the snapshot are lost; later snapshots are destroyed."
        case .deleteRamDisk: return "Its contents are lost. A RAM disk in use by a pool cannot be deleted."
        }
    }

    @ViewBuilder
    private func confirmButtons(_ c: Confirmation) -> some View {
        switch c {
        case .destroyPool(let n):
            Button("Destroy", role: .destructive) { model.perform(.destroyPool(n)) }
        case .removePool(let n):
            Button("Remove") { model.removePoolFromConfiguration(n, trashFiles: false) }
            if model.config.pools.first(where: { $0.name == n })?.fileFolder != nil {
                Button("Remove and Move Files to Trash", role: .destructive) { model.removePoolFromConfiguration(n, trashFiles: true) }
            }
        case .destroyDataset(let n):
            Button("Destroy", role: .destructive) { model.perform(.destroy(n, recursive: !n.contains("@"))) }
        case .rollback(let n):
            Button("Roll Back", role: .destructive) { model.perform(.rollback(n, destroyLater: true)) }
        case .deleteRamDisk(let n):
            Button("Delete", role: .destructive) { model.deleteRamDisk(name: n) }
        }
        Button("Cancel", role: .cancel) {}
    }
}

struct ApplyBar: View {
    @Environment(AppModel.self) private var model
    var body: some View {
        HStack {
            Image(systemName: "exclamationmark.circle")
            if model.configProblems.isEmpty {
                Text("Configuration changed. Apply it to restart the daemon with the new settings.")
            } else {
                Text("Configuration has problems: " + model.configProblems.joined(separator: "; ")).lineLimit(2)
            }
            Spacer()
            Button("Apply") { model.apply() }
                .keyboardShortcut("s")
                .disabled(!model.configProblems.isEmpty)
        }
        .padding(10)
        .background(.yellow.opacity(0.18))
    }
}

struct ConnectionBadge: View {
    @Environment(AppModel.self) private var model
    var body: some View {
        HStack(spacing: 6) {
            Circle().fill(model.connected ? Color.green : Color.red).frame(width: 8, height: 8)
            Text(model.connected ? "Daemon running" : "Daemon not reachable").font(.caption)
            Spacer()
        }
    }
}

struct DisconnectedBar: View {
    @Environment(AppModel.self) private var model
    var body: some View {
        HStack {
            Image(systemName: "bolt.horizontal.circle")
            Text(model.useExternalDaemon ? "userzfsd is not reachable: \(model.lastError ?? "connecting…")"
                                         : "The daemon is \(model.daemonState). \(model.lastError ?? "")")
                .lineLimit(2)
            Spacer()
            Button("Retry") { Task { await model.refresh() } }
            if !model.useExternalDaemon { Button("Restart Daemon") { model.apply() } }
        }
        .padding(10)
        .background(.red.opacity(0.12))
    }
}

// MARK: - overview

struct OverviewView: View {
    @Environment(AppModel.self) private var model

    var body: some View {
        Form {
            Section { ObjectPerformanceView(key: StatsKey.all) }
            if let s = model.status {
                Section("Daemon") {
                    LabeledContent("Version", value: model.version?.userzfsd ?? "?")
                    LabeledContent("Pool version", value: model.version.map { String($0.poolVersion) } ?? "?")
                    LabeledContent("Process", value: "pid \(s.pid), \(s.mode)")
                    LabeledContent("Uptime", value: Format.duration(s.uptimeSeconds))
                    LabeledContent("Engine", value: s.engine)
                }
                if let c = s.cache {
                    Section("Cache (ARC)") {
                        LabeledContent("Size", value: "\(Format.bytes(c.size)) of \(Format.bytes(c.c)) target, \(Format.bytes(c.cMax)) max")
                        ProgressView(value: Double(c.size), total: Double(max(c.cMax, 1)))
                        LabeledContent("Hit ratio", value: String(format: "%.1f%% (%lld hits, %lld misses)", c.hitRatio, c.hits, c.misses))
                        if let mru = c.mruSize, let mfu = c.mfuSize {
                            LabeledContent("Recently / frequently used", value: "\(Format.bytes(mru)) / \(Format.bytes(mfu))")
                        }
                        if let d = c.dataSize, let m = c.metadataSize {
                            LabeledContent("Data / metadata", value: "\(Format.bytes(d)) / \(Format.bytes(m))")
                        }
                        if let l2 = c.l2Asize, l2 > 0 {
                            LabeledContent("Cache devices", value: "\(Format.bytes(l2)), \(c.l2Hits ?? 0) hits")
                        }
                    }
                }
                Section("Services") {
                    ServiceRow(name: "iSCSI", service: s.services.iscsi)
                    if let nbd = s.services.nbd { ServiceRow(name: "NBD", service: nbd) }
                    ServiceRow(name: "SMB", service: s.services.smb)
                }
                Section("Pools") {
                    if s.pools.isEmpty { Text("No pools yet. Use New Pool… to create one.").foregroundStyle(.secondary) }
                    ForEach(s.pools) { p in
                        Button { model.selection = Sidebar.pool(p.name) } label: {
                            LabeledContent(p.name, value: "\(p.devices) device(s) — \(p.state)")
                        }
                        .buttonStyle(.plain)
                    }
                }
                Section("RAM disks") {
                    if model.ramDisks.isEmpty { Text("None").foregroundStyle(.secondary) }
                    ForEach(model.ramDisks) { d in LabeledContent(d.name, value: Format.bytes(d.size)) }
                }
            }
        }
        .formStyle(.grouped)
        .navigationTitle("UserZFS")
    }
}

struct ServiceRow: View {
    let name: String
    let service: DaemonStatus.Service
    var body: some View {
        LabeledContent(name) {
            HStack(spacing: 6) {
                Circle().fill(service.running ? Color.green : (service.enabled ? Color.orange : Color.gray))
                    .frame(width: 8, height: 8)
                Text(service.stateText)
            }
        }
    }
}

// MARK: - daemon log

struct DaemonLogWindow: View {
    static let id = "daemon-log"
    @Environment(AppModel.self) private var model
    var body: some View {
        VStack(alignment: .leading, spacing: 8) {
            HStack {
                Text("Daemon: \(model.useExternalDaemon ? "external" : model.daemonState)").font(.headline)
                Spacer()
                if !model.useExternalDaemon {
                    Button("Restart") { model.apply() }
                    Button("Stop") { model.stopManagedDaemon() }
                }
            }
            ScrollView {
                Text(model.daemonLog.isEmpty ? "No output yet." : model.daemonLog.joined(separator: "\n"))
                    .font(.system(.caption, design: .monospaced))
                    .frame(maxWidth: .infinity, alignment: .leading)
                    .textSelection(.enabled)
                    .padding(8)
            }
            .background(.background.secondary, in: RoundedRectangle(cornerRadius: 6))
        }
        .padding()
    }
}

// MARK: - app settings (Settings window)

struct AppSettingsView: View {
    var body: some View {
        TabView {
            GeneralSettingsView().tabItem { Label("General", systemImage: "gearshape") }
            DaemonSettingsView().tabItem { Label("Daemon", systemImage: "server.rack") }
        }
        .frame(width: 560, height: 420)
    }
}

struct GeneralSettingsView: View {
    @Environment(AppModel.self) private var model
    var body: some View {
        @Bindable var m = model
        Form {
            Toggle("Connect to an external userzfsd (development)", isOn: $m.useExternalDaemon)
            if model.useExternalDaemon {
                TextField("Control socket", text: $m.externalSocketPath)
            }
            Slider(value: $m.refreshInterval, in: 1...10, step: 1) {
                Text("Refresh every \(Int(model.refreshInterval)) s")
            }
        }
        .padding()
    }
}
