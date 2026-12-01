// ConfigViews.swift — devices (RAM disks, scan locations, scan), iSCSI,
// NBD, SMB and daemon settings, all edited in the app's own configuration.

import AppKit
import SwiftUI
import UserZFSKit

// MARK: - devices

/// Pools: every pool at a glance, and the devices pools are made of.
struct PoolsView: View {
    @Environment(AppModel.self) private var model

    var body: some View {
        Form {
            Section { ObjectPerformanceView(key: "pools") }
            Section {
                if model.poolNames.isEmpty { Text("No pools yet").foregroundStyle(.secondary) }
                ForEach(model.poolNames, id: \.self) { name in
                    let info = model.poolListing.pools.first { $0.name == name }
                    let cfg = model.config.pools.first { $0.name == name }
                    Button { model.selection = Sidebar.pool(name) } label: {
                        HStack {
                            Label(name, systemImage: "cylinder")
                            Spacer()
                            if let cfg { Text("\(cfg.layout.rawValue) · \(cfg.devices.count) device(s)").foregroundStyle(.secondary) }
                            Text(info?.health ?? "not imported").foregroundStyle(.secondary)
                        }
                    }
                    .buttonStyle(.plain)
                }
                HStack {
                    Button("New Pool…") { model.sheet = .createPool }
                    Button("Import Pool…") { model.sheet = .importPool }
                }
            } header: {
                Text("Pools")
            }
            DeviceSections()
        }
        .formStyle(.grouped)
        .navigationTitle("Pools")
    }
}

/// RAM disks, scan locations and scan results.
struct DeviceSections: View {
    @Environment(AppModel.self) private var model
    @State private var devicePath = "/dev/disk"

    var body: some View {
        Group {
            Section {
                if model.ramDisks.isEmpty { Text("No RAM disks").foregroundStyle(.secondary) }
                ForEach(model.ramDisks) { d in
                    HStack {
                        Label(d.name, systemImage: "memorychip")
                        Spacer()
                        Text("\(Format.bytes(d.size)) · \(d.logicalSector)-byte sectors · read \(Format.bytes(d.bytesRead ?? 0)) · written \(Format.bytes(d.bytesWritten ?? 0))")
                            .font(.caption).foregroundStyle(.secondary)
                        Button(role: .destructive) { model.confirmation = .deleteRamDisk(d.name) } label: { Image(systemName: "trash") }
                            .buttonStyle(.borderless)
                    }
                }
                Button("New RAM Disk…") { model.sheet = .createRamDisk }
            } header: {
                Text("RAM disks")
            } footer: {
                Text("RAM disks live in memory while the daemon runs; use them for quick test pools.").font(.caption)
            }

            Section {
                ForEach(model.config.scan, id: \.self) { path in
                    HStack {
                        Label(path, systemImage: path.hasPrefix("/dev/") ? "internaldrive" : "folder")
                        Spacer()
                        Button(role: .destructive) { model.config.scan.removeAll { $0 == path } } label: { Image(systemName: "minus.circle") }
                            .buttonStyle(.borderless)
                    }
                }
                HStack {
                    Button("Add Folder…") {
                        if let u = chooseFolder(prompt: "Scan This Folder", model: model), !model.config.scan.contains(u.path) { model.config.scan.append(u.path) }
                    }
                    TextField("Device path", text: $devicePath).frame(width: 160)
                    Button("Add Device") {
                        if !model.config.scan.contains(devicePath) { model.config.scan.append(devicePath) }
                    }
                    .disabled(!devicePath.hasPrefix("/dev/") || devicePath.count <= 5)
                    Spacer()
                    Button("Scan") { model.runScan() }.disabled(model.config.scan.isEmpty)
                }
            } header: {
                Text("Scan locations")
            } footer: {
                Text("Only the devices and folders listed here are ever scanned; hardware devices are never searched automatically.").font(.caption)
            }

            if let r = model.scanResult {
                Section("Scan results") {
                    if r.devices.isEmpty { Text("No devices found").foregroundStyle(.secondary) }
                    ForEach(r.devices) { d in
                        LabeledContent(d.name, value: "\(d.kind) · \(Format.bytes(d.size)) · \(d.zfsLabel ?? "")")
                    }
                    ForEach(r.errors) { e in
                        LabeledContent(e.path) { Text(e.error).foregroundStyle(.red) }
                    }
                }
            }
        }
    }
}

struct CreateRamDiskSheet: View {
    @Environment(AppModel.self) private var model
    @Environment(\.dismiss) private var dismiss
    @State private var name = "r0"
    @State private var size = "1G"
    @State private var sector = 512

    var body: some View {
        VStack(alignment: .leading, spacing: 14) {
            Text("New RAM Disk").font(.title2.bold())
            Form {
                TextField("Name", text: $name)
                TextField("Size", text: $size)
                Picker("Sector size", selection: $sector) {
                    Text("512 bytes").tag(512)
                    Text("4096 bytes").tag(4096)
                }
            }
            HStack {
                Spacer()
                Button("Cancel") { dismiss() }.keyboardShortcut(.cancelAction)
                Button("Create") {
                    model.createRamDisk(name: name, size: size, sectorSize: sector)
                    dismiss()
                }
                .keyboardShortcut(.defaultAction)
                .disabled(name.isEmpty || (AppConfig.bytes(size) ?? 0) < 64 << 20)
            }
        }
        .padding(20)
        .frame(width: 420)
    }
}

// MARK: - shared editor pieces

struct ServiceHeader: View {
    let title: String
    let state: String?
    var body: some View {
        HStack {
            Text(title).font(.title2.bold())
            Spacer()
            if let state { Text(state).foregroundStyle(.secondary) }
        }
    }
}

func serviceState(enabled: Bool, running: Bool?, error: String?) -> String {
    guard let running else { return enabled ? "enabled" : "disabled" }
    if running { return "running" }
    if !enabled { return "disabled" }
    return error.map { "not running: \($0)" } ?? "not running"
}

struct BackendFields: View {
    @Environment(AppModel.self) private var model
    @Binding var backend: AppConfig.Backend
    @Binding var path: String
    @Binding var volume: String
    @Binding var size: String
    @Binding var blockSize: Int
    @Binding var readOnly: Bool
    let volumes: [String]

    var body: some View {
        Picker("Backend", selection: $backend) {
            Text("ZFS volume").tag(AppConfig.Backend.volume)
            Text("RAM").tag(AppConfig.Backend.ram)
            Text("File").tag(AppConfig.Backend.file)
        }
        switch backend {
        case .volume:
            if volumes.isEmpty {
                TextField("Volume (pool/volume)", text: $volume)
            } else {
                Picker("Volume", selection: $volume) {
                    ForEach(volumes, id: \.self) { Text($0).tag($0) }
                }
            }
        case .ram:
            TextField("Size", text: $size)
        case .file:
            HStack {
                TextField("Image file", text: $path)
                Button("Folder…") {
                    // the folder is chosen (and bookmarked) so the sandboxed daemon may create the file there
                    if let u = chooseFolder(prompt: "Keep Image Here", model: model) {
                        let name = path.isEmpty ? "disk.img" : (path as NSString).lastPathComponent
                        path = u.appendingPathComponent(name).path
                    }
                }
            }
            TextField("Size (when the file is created)", text: $size)
        }
        Picker("Block size", selection: $blockSize) {
            Text("512").tag(512)
            Text("4096").tag(4096)
        }
        Toggle("Read-only", isOn: $readOnly)
    }
}

// MARK: - iSCSI

struct IscsiEditorView: View {
    @Environment(AppModel.self) private var model

    var body: some View {
        @Bindable var m = model
        Form {
            Section {
                Toggle("Enable the iSCSI target", isOn: $m.config.iscsi.enabled)
                Toggle("Advertise with Bonjour", isOn: $m.config.iscsi.advertise)
                TextField("Listen address", text: $m.config.iscsi.address)
                TextField("Port", value: $m.config.iscsi.port, format: .number.grouping(.never))
                Toggle("Header digest (CRC32C)", isOn: $m.config.iscsi.headerDigest)
                Toggle("Data digest (CRC32C)", isOn: $m.config.iscsi.dataDigest)
            } header: {
                ServiceHeader(title: "iSCSI", state: serviceState(enabled: model.config.iscsi.enabled, running: model.iscsi?.running, error: model.iscsi?.error))
            }
            Section { ObjectPerformanceView(key: StatsKey.service("iscsi"), plotHeight: 100) }
            ForEach(Array(model.config.iscsi.targets.enumerated()), id: \.element.iqn) { ti, t in
                Section {
                    LabeledContent("Authentication", value: t.auth)
                    ForEach(Array(t.luns.enumerated()), id: \.element.lun) { li, l in
                        HStack {
                            Text("LUN \(l.lun)")
                            Text(lunSummary(l)).foregroundStyle(.secondary)
                            Spacer()
                            Text(liveLun(t.iqn, l.lun)).font(.caption).foregroundStyle(.secondary)
                            Button("Edit…") { model.sheet = .editLun(target: ti, index: li) }
                            Button(role: .destructive) { model.config.iscsi.targets[ti].luns.remove(at: li) } label: { Image(systemName: "trash") }
                                .buttonStyle(.borderless)
                        }
                    }
                    HStack {
                        Button("Add LUN…") { model.sheet = .editLun(target: ti, index: nil) }
                        Button("Edit Target…") { model.sheet = .editTarget(index: ti) }
                        Spacer()
                        Button("Delete Target", role: .destructive) { model.config.iscsi.targets.remove(at: ti) }
                    }
                } header: {
                    Text(t.alias.isEmpty ? t.iqn : "\(t.iqn) (\(t.alias))")
                }
            }
            Section {
                Button("Add Target…") { model.sheet = .editTarget(index: nil) }
            }
        }
        .formStyle(.grouped)
    }

    private func lunSummary(_ l: AppConfig.Lun) -> String {
        switch l.backend {
        case .volume: return "volume \(l.volume)"
        case .ram: return "RAM \(l.size)"
        case .file: return "file \(l.path)"
        }
    }

    private func liveLun(_ iqn: String, _ lun: Int) -> String {
        guard let t = model.iscsi?.targets.first(where: { $0.iqn == iqn }), let l = t.luns.first(where: { $0.lun == lun }) else { return "" }
        return l.online ? "online" : (l.error ?? "offline")
    }
}

struct TargetSheet: View {
    @Environment(AppModel.self) private var model
    @Environment(\.dismiss) private var dismiss
    let index: Int?
    @State private var target = AppConfig.Target(iqn: "")

    var body: some View {
        VStack(alignment: .leading, spacing: 14) {
            Text(index == nil ? "New iSCSI Target" : "Edit iSCSI Target").font(.title2.bold())
            Form {
                TextField("IQN", text: $target.iqn)
                TextField("Alias", text: $target.alias)
                Picker("Authentication", selection: $target.auth) {
                    Text("None").tag("none")
                    Text("CHAP").tag("chap")
                    Text("Mutual CHAP").tag("mutual_chap")
                }
                if target.auth != "none" {
                    TextField("CHAP user", text: $target.chapUser)
                    SecureField("CHAP secret (12+ characters)", text: $target.chapSecret)
                }
                if target.auth == "mutual_chap" {
                    TextField("Target user", text: $target.mutualUser)
                    SecureField("Target secret (12+ characters)", text: $target.mutualSecret)
                }
            }
            HStack {
                Spacer()
                Button("Cancel") { dismiss() }.keyboardShortcut(.cancelAction)
                Button("Save") {
                    if let index { model.config.iscsi.targets[index] = target } else { model.config.iscsi.targets.append(target) }
                    dismiss()
                }
                .keyboardShortcut(.defaultAction)
                .disabled(!target.iqn.hasPrefix("iqn.") && !target.iqn.hasPrefix("eui."))
            }
        }
        .padding(20)
        .frame(width: 520)
        .onAppear {
            if let index { target = model.config.iscsi.targets[index] }
            else { target = AppConfig.Target(iqn: AppConfig.defaultIqn("target\(model.config.iscsi.targets.count)")) }
        }
    }
}

struct LunSheet: View {
    @Environment(AppModel.self) private var model
    @Environment(\.dismiss) private var dismiss
    let target: Int
    let index: Int?
    @State private var lun = AppConfig.Lun(lun: 0)

    var body: some View {
        VStack(alignment: .leading, spacing: 14) {
            Text(index == nil ? "New LUN" : "Edit LUN").font(.title2.bold())
            Form {
                TextField("LUN number", value: $lun.lun, format: .number)
                BackendFields(backend: $lun.backend, path: $lun.path, volume: $lun.volume, size: $lun.size,
                              blockSize: $lun.blockSize, readOnly: $lun.readOnly, volumes: volumes)
            }
            HStack {
                Spacer()
                Button("Cancel") { dismiss() }.keyboardShortcut(.cancelAction)
                Button("Save") {
                    if let index { model.config.iscsi.targets[target].luns[index] = lun }
                    else { model.config.iscsi.targets[target].luns.append(lun) }
                    dismiss()
                }
                .keyboardShortcut(.defaultAction)
            }
        }
        .padding(20)
        .frame(width: 480)
        .onAppear {
            if let index { lun = model.config.iscsi.targets[target].luns[index] }
            else {
                lun = AppConfig.Lun(lun: (model.config.iscsi.targets[target].luns.map(\.lun).max() ?? -1) + 1)
                lun.backend = volumes.isEmpty ? .ram : .volume
                lun.volume = volumes.first ?? ""
            }
        }
    }

    private var volumes: [String] { model.datasets.filter { $0.type == .volume }.map(\.name) }
}

// MARK: - NBD

struct NbdEditorView: View {
    @Environment(AppModel.self) private var model

    var body: some View {
        @Bindable var m = model
        Form {
            Section {
                Toggle("Enable the NBD server", isOn: $m.config.nbd.enabled)
                Toggle("Advertise with Bonjour", isOn: $m.config.nbd.advertise)
                TextField("Listen address", text: $m.config.nbd.address)
                TextField("Port", value: $m.config.nbd.port, format: .number.grouping(.never))
                TextField("Unix socket (optional)", text: $m.config.nbd.unixSocket)
            } header: {
                ServiceHeader(title: "NBD", state: serviceState(enabled: model.config.nbd.enabled, running: model.nbd?.running, error: model.nbd?.error))
            }
            Section { ObjectPerformanceView(key: StatsKey.service("nbd"), plotHeight: 100) }
            Section("Exports") {
                if model.config.nbd.exports.isEmpty { Text("No exports").foregroundStyle(.secondary) }
                ForEach(Array(model.config.nbd.exports.enumerated()), id: \.element.name) { i, e in
                    HStack {
                        Text(e.name)
                        Text(e.backend == .volume ? "volume \(e.volume)" : e.backend == .ram ? "RAM \(e.size)" : "file \(e.path)")
                            .foregroundStyle(.secondary)
                        Spacer()
                        Text(live(e.name)).font(.caption).foregroundStyle(.secondary)
                        Button("Edit…") { model.sheet = .editExport(index: i) }
                        Button(role: .destructive) { model.config.nbd.exports.remove(at: i) } label: { Image(systemName: "trash") }
                            .buttonStyle(.borderless)
                    }
                }
                Button("Add Export…") { model.sheet = .editExport(index: nil) }
            }
            if let s = model.nbd {
                Section("Activity") {
                    LabeledContent("Connections", value: "\(s.connections)")
                    LabeledContent("Read", value: Format.bytes(s.bytesRead))
                    LabeledContent("Written", value: Format.bytes(s.bytesWritten))
                }
            }
        }
        .formStyle(.grouped)
    }

    private func live(_ name: String) -> String {
        guard let e = model.nbd?.exports.first(where: { $0.name == name }) else { return "" }
        return e.online ? "online" : (e.error ?? "offline")
    }
}

struct ExportSheet: View {
    @Environment(AppModel.self) private var model
    @Environment(\.dismiss) private var dismiss
    let index: Int?
    @State private var export = AppConfig.Export(name: "")

    var body: some View {
        VStack(alignment: .leading, spacing: 14) {
            Text(index == nil ? "New NBD Export" : "Edit NBD Export").font(.title2.bold())
            Form {
                TextField("Name", text: $export.name)
                TextField("Description", text: $export.description)
                BackendFields(backend: $export.backend, path: $export.path, volume: $export.volume, size: $export.size,
                              blockSize: $export.blockSize, readOnly: $export.readOnly, volumes: volumes)
            }
            HStack {
                Spacer()
                Button("Cancel") { dismiss() }.keyboardShortcut(.cancelAction)
                Button("Save") {
                    if let index { model.config.nbd.exports[index] = export } else { model.config.nbd.exports.append(export) }
                    dismiss()
                }
                .keyboardShortcut(.defaultAction)
                .disabled(export.name.isEmpty)
            }
        }
        .padding(20)
        .frame(width: 480)
        .onAppear {
            if let index { export = model.config.nbd.exports[index] }
            else {
                export = AppConfig.Export(name: "export\(model.config.nbd.exports.count)")
                export.backend = volumes.isEmpty ? .ram : .volume
                export.volume = volumes.first ?? ""
            }
        }
    }

    private var volumes: [String] { model.datasets.filter { $0.type == .volume }.map(\.name) }
}

// MARK: - SMB

struct SmbEditorView: View {
    @Environment(AppModel.self) private var model

    var body: some View {
        @Bindable var m = model
        Form {
            Section {
                Toggle("Enable the SMB server", isOn: $m.config.smb.enabled)
                Toggle("Advertise with Bonjour", isOn: $m.config.smb.advertise)
                TextField("Listen address", text: $m.config.smb.address)
                TextField("Port", value: $m.config.smb.port, format: .number.grouping(.never))
                TextField("Server name", text: $m.config.smb.serverName)
                TextField("Workgroup", text: $m.config.smb.workgroup)
                Picker("Oldest dialect", selection: $m.config.smb.minDialect) {
                    ForEach(AppConfig.dialects, id: \.self) { Text($0).tag($0) }
                }
                Picker("Newest dialect", selection: $m.config.smb.maxDialect) {
                    ForEach(AppConfig.dialects, id: \.self) { Text($0).tag($0) }
                }
                Toggle("Require signing", isOn: $m.config.smb.requireSigning)
                Toggle("Require encryption", isOn: $m.config.smb.requireEncryption)
            } header: {
                ServiceHeader(title: "SMB", state: serviceState(enabled: model.config.smb.enabled, running: model.smb?.running, error: model.smb?.error))
            }
            Section { ObjectPerformanceView(key: StatsKey.service("smb"), plotHeight: 100) }
            Section("Shares") {
                if model.config.smb.shares.isEmpty { Text("No shares").foregroundStyle(.secondary) }
                ForEach(Array(model.config.smb.shares.enumerated()), id: \.element.name) { i, s in
                    HStack {
                        Text(s.name)
                        Text(s.dataset).foregroundStyle(.secondary)
                        if s.readOnly { Text("read-only").font(.caption).foregroundStyle(.secondary) }
                        Spacer()
                        Button("Edit…") { model.sheet = .editShare(index: i) }
                        Button(role: .destructive) { model.config.smb.shares.remove(at: i) } label: { Image(systemName: "trash") }
                            .buttonStyle(.borderless)
                    }
                }
                Button("Add Share…") { model.sheet = .editShare(index: nil) }
            }
        }
        .formStyle(.grouped)
    }
}

struct ShareSheet: View {
    @Environment(AppModel.self) private var model
    @Environment(\.dismiss) private var dismiss
    let index: Int?
    @State private var share = AppConfig.Share(name: "", dataset: "")

    var body: some View {
        VStack(alignment: .leading, spacing: 14) {
            Text(index == nil ? "New SMB Share" : "Edit SMB Share").font(.title2.bold())
            Form {
                TextField("Share name", text: $share.name)
                if filesystems.isEmpty {
                    TextField("Filesystem (pool/filesystem)", text: $share.dataset)
                } else {
                    Picker("Filesystem", selection: $share.dataset) {
                        ForEach(filesystems, id: \.self) { Text($0).tag($0) }
                    }
                }
                TextField("Comment", text: $share.comment)
                Toggle("Read-only", isOn: $share.readOnly)
                Toggle("Visible when browsing", isOn: $share.browseable)
            }
            HStack {
                Spacer()
                Button("Cancel") { dismiss() }.keyboardShortcut(.cancelAction)
                Button("Save") {
                    if let index { model.config.smb.shares[index] = share } else { model.config.smb.shares.append(share) }
                    dismiss()
                }
                .keyboardShortcut(.defaultAction)
                .disabled(share.name.isEmpty || share.dataset.isEmpty)
            }
        }
        .padding(20)
        .frame(width: 480)
        .onAppear {
            if let index { share = model.config.smb.shares[index] }
            else { share = AppConfig.Share(name: "share\(model.config.smb.shares.count)", dataset: filesystems.first ?? "") }
        }
    }

    private var filesystems: [String] { model.datasets.filter { $0.type == .filesystem }.map(\.name) }
}

// MARK: - daemon settings

struct DaemonSettingsView: View {
    @Environment(AppModel.self) private var model

    var body: some View {
        @Bindable var m = model
        Form {
            Section("Daemon") {
                LabeledContent("State", value: model.useExternalDaemon ? "external" : model.daemonState)
                Picker("Log level", selection: Binding(get: { model.config.logLevel }, set: { model.setLogLevel($0) })) {
                    ForEach(AppConfig.logLevels, id: \.self) { Text($0.capitalized).tag($0) }
                }
                TextField("Memory limit (0 = automatic)", text: $m.config.memoryLimit)
                HStack {
                    Button("Restart Daemon") { model.apply() }
                    Button("Stop Daemon") { model.stopManagedDaemon() }
                }
            }
            Section("Configuration") {
                LabeledContent("Folder", value: model.paths.supportDirectory.path)
                LabeledContent("userzfs.yaml", value: model.paths.config.lastPathComponent)
                Button("Show in Finder") { model.revealConfiguration() }
                if !model.configProblems.isEmpty {
                    ForEach(model.configProblems, id: \.self) { Text($0).foregroundStyle(.red) }
                }
            }
        }
        .formStyle(.grouped)
    }
}

// MARK: - datasets list

struct DatasetsListView: View {
    @Environment(AppModel.self) private var model
    let type: DatasetType?
    @State private var picked: DatasetInfo.ID?

    var body: some View {
        let rows = model.datasets.filter { d in type.map { d.type == $0 } ?? (d.type != .snapshot) }
        VStack(alignment: .leading, spacing: 8) {
            Table(rows, selection: $picked) {
                TableColumn("Name", value: \.name)
                TableColumn("Type") { Text($0.type.rawValue) }.width(80)
                TableColumn("Used") { Text($0.used.map(Format.bytes) ?? "") }.width(70)
                TableColumn("Available") { Text($0.available.map(Format.bytes) ?? "") }.width(80)
                TableColumn("Referenced") { Text($0.referenced.map(Format.bytes) ?? "") }.width(85)
                TableColumn("Mountpoint / origin") { Text($0.mountpoint ?? $0.origin ?? "") }
            }
            .contextMenu(forSelectionType: DatasetInfo.ID.self) { ids in
                if let id = ids.first, let d = model.datasets.first(where: { $0.id == id }) { DatasetActions(info: d) }
            } primaryAction: { ids in
                if let id = ids.first { model.selection = Sidebar.dataset(id) }
            }
            if rows.isEmpty {
                Text(model.poolNames.isEmpty ? "Create a pool first." : "Nothing here yet. Select a pool to create filesystems, volumes and snapshots.")
                    .foregroundStyle(.secondary)
            }
        }
        .padding()
        .navigationTitle(title)
    }

    private var title: String {
        switch type {
        case .filesystem: return "Filesystems"
        case .volume: return "Volumes"
        case .snapshot: return "Snapshots"
        default: return "Datasets"
        }
    }
}

// MARK: - sharing

struct SharingOverviewView: View {
    @Environment(AppModel.self) private var model

    var body: some View {
        Form {
            Section { ObjectPerformanceView(key: StatsKey.all) }
            Section("Services") {
                serviceRow("iSCSI", Sidebar.iscsi, model.config.iscsi.enabled, model.iscsi?.running, model.iscsi?.error,
                           "\(model.config.iscsi.targets.count) target(s), \(model.config.iscsi.targets.reduce(0) { $0 + $1.luns.count }) LUN(s)")
                serviceRow("SMB", Sidebar.smb, model.config.smb.enabled, model.smb?.running, model.smb?.error,
                           "\(model.config.smb.shares.count) share(s)")
                serviceRow("NBD", Sidebar.nbd, model.config.nbd.enabled, model.nbd?.running, model.nbd?.error,
                           "\(model.config.nbd.exports.count) export(s)")
            }
        }
        .formStyle(.grouped)
        .navigationTitle("Sharing")
    }

    private func serviceRow(_ name: String, _ tag: String, _ enabled: Bool, _ running: Bool?, _ error: String?, _ summary: String) -> some View {
        Button { model.selection = tag } label: {
            LabeledContent(name) {
                HStack {
                    Text(summary).foregroundStyle(.secondary)
                    Text(serviceState(enabled: enabled, running: running, error: error))
                }
            }
        }
        .buttonStyle(.plain)
    }
}

struct TargetDetailView: View {
    @Environment(AppModel.self) private var model
    let iqn: String

    var body: some View {
        if let ti = model.config.iscsi.targets.firstIndex(where: { $0.iqn == iqn }) {
            let t = model.config.iscsi.targets[ti]
            let live = model.iscsi?.targets.first { $0.iqn == iqn }
            Form {
                Section { ObjectPerformanceView(key: "target:" + iqn) }
                Section("Target") {
                    LabeledContent("IQN", value: t.iqn)
                    if !t.alias.isEmpty { LabeledContent("Alias", value: t.alias) }
                    LabeledContent("Authentication", value: t.auth)
                    if let live { LabeledContent("Sessions", value: "\(live.sessions.count)") }
                }
                Section("LUNs") {
                    ForEach(t.luns) { l in
                        Button { model.selection = Sidebar.lun(iqn, l.lun) } label: {
                            LabeledContent("LUN \(l.lun)", value: l.backend == .volume ? l.volume : l.backend == .ram ? "RAM \(l.size)" : l.path)
                        }
                        .buttonStyle(.plain)
                    }
                    Button("Add LUN…") { model.sheet = .editLun(target: ti, index: nil) }
                }
                Section {
                    HStack {
                        Button("Edit Target…") { model.sheet = .editTarget(index: ti) }
                        Spacer()
                        Button("Delete Target", role: .destructive) {
                            model.config.iscsi.targets.remove(at: ti)
                            model.selection = Sidebar.iscsi
                        }
                    }
                }
            }
            .formStyle(.grouped)
            .navigationTitle(t.alias.isEmpty ? t.iqn : t.alias)
        } else {
            ContentUnavailableView("Target not found", systemImage: "target")
        }
    }
}

struct LunDetailView: View {
    @Environment(AppModel.self) private var model
    let iqn: String
    let lun: Int

    var body: some View {
        if let ti = model.config.iscsi.targets.firstIndex(where: { $0.iqn == iqn }),
           let li = model.config.iscsi.targets[ti].luns.firstIndex(where: { $0.lun == lun }) {
            let l = model.config.iscsi.targets[ti].luns[li]
            let live = model.iscsi?.targets.first { $0.iqn == iqn }?.luns.first { $0.lun == lun }
            Form {
                Section { ObjectPerformanceView(key: StatsKey.lun(iqn, lun)) }
                Section("LUN \(lun) of \(iqn)") {
                    LabeledContent("Backend", value: l.backend.rawValue)
                    LabeledContent("Source", value: l.backend == .volume ? l.volume : l.backend == .ram ? "memory" : l.path)
                    LabeledContent("Block size", value: "\(l.blockSize)")
                    LabeledContent("Read-only", value: l.readOnly ? "yes" : "no")
                    if let live {
                        LabeledContent("State", value: live.online ? "online" : (live.error ?? "offline"))
                        LabeledContent("Size", value: Format.bytes(live.size))
                    }
                }
                Section {
                    HStack {
                        Button("Edit…") { model.sheet = .editLun(target: ti, index: li) }
                        Spacer()
                        Button("Remove LUN", role: .destructive) {
                            model.config.iscsi.targets[ti].luns.remove(at: li)
                            model.selection = Sidebar.target(iqn)
                        }
                    }
                }
            }
            .formStyle(.grouped)
            .navigationTitle("LUN \(lun)")
        } else {
            ContentUnavailableView("LUN not found", systemImage: "internaldrive")
        }
    }
}

struct ExportDetailView: View {
    @Environment(AppModel.self) private var model
    let name: String

    var body: some View {
        if let i = model.config.nbd.exports.firstIndex(where: { $0.name == name }) {
            let e = model.config.nbd.exports[i]
            let live = model.nbd?.exports.first { $0.name == name }
            Form {
                Section { ObjectPerformanceView(key: StatsKey.export(name)) }
                Section("Export") {
                    LabeledContent("Name", value: e.name)
                    if !e.description.isEmpty { LabeledContent("Description", value: e.description) }
                    LabeledContent("Backend", value: e.backend.rawValue)
                    LabeledContent("Source", value: e.backend == .volume ? e.volume : e.backend == .ram ? "memory" : e.path)
                    LabeledContent("Block size", value: "\(e.blockSize)")
                    if let live {
                        LabeledContent("State", value: live.online ? "online" : (live.error ?? "offline"))
                        LabeledContent("Size", value: Format.bytes(live.size))
                    }
                    LabeledContent("Address", value: "nbd://\(model.config.nbd.address):\(model.config.nbd.port)/\(e.name)")
                        .textSelection(.enabled)
                }
                Section {
                    HStack {
                        Button("Edit…") { model.sheet = .editExport(index: i) }
                        Spacer()
                        Button("Remove Export", role: .destructive) {
                            model.config.nbd.exports.remove(at: i)
                            model.selection = Sidebar.nbd
                        }
                    }
                }
            }
            .formStyle(.grouped)
            .navigationTitle(name)
        } else {
            ContentUnavailableView("Export not found", systemImage: "shippingbox")
        }
    }
}

struct ShareDetailView: View {
    @Environment(AppModel.self) private var model
    let name: String

    var body: some View {
        if let i = model.config.smb.shares.firstIndex(where: { $0.name == name }) {
            let s = model.config.smb.shares[i]
            Form {
                Section { ObjectPerformanceView(key: StatsKey.share(name)) }
                Section("Share") {
                    LabeledContent("Name", value: s.name)
                    LabeledContent("Filesystem", value: s.dataset)
                    if !s.comment.isEmpty { LabeledContent("Comment", value: s.comment) }
                    LabeledContent("Read-only", value: s.readOnly ? "yes" : "no")
                    LabeledContent("Address", value: "smb://\(Host.current().localizedName ?? "localhost")/\(s.name)").textSelection(.enabled)
                }
                Section {
                    HStack {
                        Button("Edit…") { model.sheet = .editShare(index: i) }
                        Spacer()
                        Button("Remove Share", role: .destructive) {
                            model.config.smb.shares.remove(at: i)
                            model.selection = Sidebar.smb
                        }
                    }
                }
            }
            .formStyle(.grouped)
            .navigationTitle(name)
        } else {
            ContentUnavailableView("Share not found", systemImage: "folder")
        }
    }
}
