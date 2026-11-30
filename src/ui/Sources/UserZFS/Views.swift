// Views.swift — UserZFS windows and panes.

import SwiftUI
import UserZFSKit

enum Pane: String, CaseIterable, Identifiable {
    case overview = "Overview"
    case performance = "Performance"
    case pools = "Pools"
    case datasets = "Datasets"
    case iscsi = "iSCSI"
    case nbd = "NBD"
    case smb = "SMB"
    case log = "Daemon Log"

    var id: String { rawValue }

    var symbol: String {
        switch self {
        case .overview: return "gauge.with.dots.needle.33percent"
        case .performance: return "chart.xyaxis.line"
        case .pools: return "cylinder.split.1x2"
        case .datasets: return "folder"
        case .iscsi: return "externaldrive.connected.to.line.below"
        case .nbd: return "server.rack"
        case .smb: return "network"
        case .log: return "doc.text"
        }
    }
}

struct ContentView: View {
    @Environment(AppModel.self) private var model
    @State private var selection: Pane? = .overview

    var body: some View {
        NavigationSplitView {
            List(Pane.allCases, selection: $selection) { pane in
                Label(pane.rawValue, systemImage: pane.symbol).tag(pane)
            }
            .navigationSplitViewColumnWidth(min: 170, ideal: 190)
            .safeAreaInset(edge: .bottom) { ConnectionBadge().padding(10) }
        } detail: {
            Group {
                if !model.connected, selection != .log {
                    DisconnectedView()
                } else {
                    switch selection ?? .overview {
                    case .overview: OverviewView()
                    case .performance: PerformanceView()
                    case .pools: PoolsView()
                    case .datasets: DatasetsView()
                    case .iscsi: IscsiView()
                    case .nbd: NbdView()
                    case .smb: SmbView()
                    case .log: DaemonLogView()
                    }
                }
            }
            .navigationTitle(selection?.rawValue ?? "UserZFS")
            .toolbar {
                ToolbarItem {
                    Button { Task { await model.refresh() } } label: { Label("Refresh", systemImage: "arrow.clockwise") }
                }
            }
        }
    }
}

struct ConnectionBadge: View {
    @Environment(AppModel.self) private var model
    var body: some View {
        HStack(spacing: 6) {
            Circle().fill(model.connected ? Color.green : Color.red).frame(width: 8, height: 8)
            Text(model.connected ? "Connected" : "Not connected").font(.caption)
            Spacer()
        }
    }
}

struct DisconnectedView: View {
    @Environment(AppModel.self) private var model
    var body: some View {
        ContentUnavailableView {
            Label("userzfsd is not reachable", systemImage: "bolt.horizontal.circle")
        } description: {
            VStack(spacing: 8) {
                Text(model.lastError ?? "Connecting…")
                Text(model.useExternalDaemon ? "Start userzfsd, or check its control socket in Settings."
                                             : "The app's userzfsd: \(model.daemonState). See Daemon Log.")
                    .foregroundStyle(.secondary)
            }
        } actions: {
            Button("Retry") { Task { await model.refresh() } }
            SettingsLink { Text("Settings…") }
        }
    }
}

// MARK: - Overview

struct OverviewView: View {
    @Environment(AppModel.self) private var model

    var body: some View {
        Form {
            if let s = model.status {
                Section("Daemon") {
                    LabeledContent("Version", value: model.version?.userzfsd ?? "?")
                    LabeledContent("Pool version", value: model.version.map { String($0.poolVersion) } ?? "?")
                    LabeledContent("Process", value: "pid \(s.pid), \(s.mode)")
                    LabeledContent("Uptime", value: Format.duration(s.uptimeSeconds))
                    LabeledContent("Configuration", value: s.config)
                    LabeledContent("Control socket", value: s.controlSocket)
                    LabeledContent("Engine", value: s.engine)
                    LogLevelPicker(current: s.logLevel)
                }
                Section("Services") {
                    ServiceRow(name: "iSCSI", service: s.services.iscsi)
                    if let nbd = s.services.nbd { ServiceRow(name: "NBD", service: nbd) }
                    ServiceRow(name: "SMB", service: s.services.smb)
                }
                Section("Pools") {
                    if s.pools.isEmpty {
                        Text("No pools configured").foregroundStyle(.secondary)
                    }
                    ForEach(s.pools) { p in
                        LabeledContent(p.name, value: "\(p.devices) device(s) — \(p.state)")
                    }
                }
            }
        }
        .formStyle(.grouped)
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

struct LogLevelPicker: View {
    @Environment(AppModel.self) private var model
    let current: String
    var body: some View {
        Picker("Log level", selection: Binding(get: { current.lowercased() }, set: { level in
            Task { await model.setLogLevel(level) }
        })) {
            ForEach(["trace", "debug", "info", "warn", "error"], id: \.self) { Text($0.capitalized).tag($0) }
        }
    }
}

// MARK: - Pools and datasets

struct PoolsView: View {
    @Environment(AppModel.self) private var model
    var body: some View {
        if let pools = model.status?.pools, !pools.isEmpty {
            Table(pools) {
                TableColumn("Name", value: \.name)
                TableColumn("Devices") { Text("\($0.devices)") }
                TableColumn("State", value: \.state)
            }
        } else {
            ContentUnavailableView("No pools", systemImage: "cylinder.split.1x2",
                                   description: Text("Pools listed in userzfs.yaml appear here. Create and import pools with `zpool` commands in the Console."))
        }
    }
}

struct DatasetsView: View {
    var body: some View {
        ContentUnavailableView("No datasets", systemImage: "folder",
                               description: Text("Datasets appear once a pool is imported."))
    }
}

// MARK: - Services

struct IscsiView: View {
    @Environment(AppModel.self) private var model
    var body: some View {
        if let s = model.iscsi {
            List {
                Section {
                    LabeledContent("Portal", value: "\(s.address):\(s.port)")
                    LabeledContent("State", value: s.running ? "running" : (s.enabled ? "not running" : "disabled"))
                    if let e = s.error { LabeledContent("Error", value: e) }
                }
                ForEach(s.targets) { t in
                    Section(t.alias.isEmpty ? t.iqn : "\(t.iqn) (\(t.alias))") {
                        ForEach(t.luns) { l in
                            LabeledContent("LUN \(l.lun) — \(l.backend)") {
                                Text("\(Format.bytes(l.size)) · \(l.online ? "online" : "offline")\(l.error.map { " · \($0)" } ?? "")")
                            }
                        }
                        if t.sessions.isEmpty {
                            Text("No sessions").foregroundStyle(.secondary)
                        }
                        ForEach(t.sessions) { se in
                            LabeledContent(se.initiator, value: "\(se.address) · read \(Format.bytes(se.bytesRead)) · written \(Format.bytes(se.bytesWritten))")
                        }
                    }
                }
            }
        } else {
            ProgressView()
        }
    }
}

struct NbdView: View {
    @Environment(AppModel.self) private var model
    var body: some View {
        if let s = model.nbd {
            VStack(alignment: .leading, spacing: 12) {
                HStack {
                    Text("\(s.address):\(s.port)\(s.unixSocket.isEmpty ? "" : " · \(s.unixSocket)")").font(.headline)
                    Spacer()
                    Text("\(s.connections) connection(s) · read \(Format.bytes(s.bytesRead)) · written \(Format.bytes(s.bytesWritten))")
                        .foregroundStyle(.secondary)
                }
                if let e = s.error { Text(e).foregroundStyle(.red) }
                Table(s.exports) {
                    TableColumn("Export", value: \.name)
                    TableColumn("Backend", value: \.backend)
                    TableColumn("Size") { Text(Format.bytes($0.size)) }
                    TableColumn("Block") { Text("\($0.blockSize)") }
                    TableColumn("Mode") { Text($0.readonly ? "read-only" : "read-write") }
                    TableColumn("State") { Text($0.online ? "online" : ($0.error ?? "offline")) }
                    TableColumn("Source", value: \.source)
                }
            }
            .padding()
        } else {
            ContentUnavailableView("NBD unavailable", systemImage: "server.rack")
        }
    }
}

struct SmbView: View {
    @Environment(AppModel.self) private var model
    var body: some View {
        if let s = model.smb {
            VStack(alignment: .leading, spacing: 12) {
                Text("\(s.address):\(s.port) · \(s.running ? "running" : (s.enabled ? "not running" : "disabled"))").font(.headline)
                if let e = s.error { Text(e).foregroundStyle(.secondary) }
                Table(s.shares) {
                    TableColumn("Share", value: \.name)
                    TableColumn("Dataset", value: \.dataset)
                    TableColumn("Mode") { Text($0.readonly ? "read-only" : "read-write") }
                    TableColumn("State") { Text($0.online ? "online" : ($0.error ?? "offline")) }
                }
            }
            .padding()
        } else {
            ProgressView()
        }
    }
}

// MARK: - Performance

struct PerformanceView: View {
    @Environment(AppModel.self) private var model

    var body: some View {
        @Bindable var m = model
        VStack(alignment: .leading, spacing: 12) {
            HStack {
                Picker("Source", selection: $m.statsSource) {
                    ForEach(StatsSource.allCases) { Text($0.rawValue).tag($0) }
                }
                .pickerStyle(.segmented)
                .frame(maxWidth: 420)
                Spacer()
                Text(String(format: "read %.1f MB/s · %.0f IOPS   write %.1f MB/s · %.0f IOPS",
                            model.rates.readMBps, model.rates.readIops, model.rates.writeMBps, model.rates.writeIops))
                    .font(.system(.callout, design: .monospaced))
                    .foregroundStyle(.secondary)
            }
            Grid(horizontalSpacing: 12, verticalSpacing: 12) {
                GridRow {
                    RealtimePlotView(viewModel: model.readMBPlot)
                    RealtimePlotView(viewModel: model.writeMBPlot)
                }
                GridRow {
                    RealtimePlotView(viewModel: model.readIopsPlot)
                    RealtimePlotView(viewModel: model.writeIopsPlot)
                }
            }
            if let st = model.latestStats {
                let c = st.counters(for: model.statsSource)
                Text("Total: \(c.reads) reads (\(Format.bytes(c.bytesRead))), \(c.writes) writes (\(Format.bytes(c.bytesWritten)))")
                    .font(.caption)
                    .foregroundStyle(.secondary)
            }
        }
        .padding()
    }
}

// MARK: - Daemon log

struct DaemonLogView: View {
    @Environment(AppModel.self) private var model
    var body: some View {
        VStack(alignment: .leading, spacing: 8) {
            HStack {
                Text("userzfsd: \(model.useExternalDaemon ? "external" : model.daemonState)").font(.headline)
                Spacer()
                if !model.useExternalDaemon {
                    Button("Restart") { model.restartManagedDaemon() }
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

// MARK: - Settings

struct SettingsView: View {
    @Environment(AppModel.self) private var model
    var body: some View {
        @Bindable var m = model
        Form {
            Toggle("Connect to an external userzfsd", isOn: $m.useExternalDaemon)
            if model.useExternalDaemon {
                TextField("Control socket", text: $m.externalSocketPath)
            } else if let d = model.managedDaemon {
                LabeledContent("Configuration", value: d.paths.config.path)
                LabeledContent("Control socket", value: d.paths.socket.path)
            }
            Slider(value: $m.refreshInterval, in: 1...10, step: 1) {
                Text("Refresh every \(Int(model.refreshInterval)) s")
            }
            Button("Reconnect") { Task { await model.refresh() } }
        }
        .padding()
    }
}
