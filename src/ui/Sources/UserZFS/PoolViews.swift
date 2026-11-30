// PoolViews.swift — the pool tree (pool → filesystems and volumes →
// snapshots), pool and dataset details, and their sheets.

import AppKit
import SwiftUI
import UserZFSKit

// MARK: - tree

/// A pool and, under it, its datasets.
struct PoolTreeNode: View {
    @Environment(AppModel.self) private var model
    let pool: String
    @State private var expanded = true

    var body: some View {
        let children = model.datasetTrees[pool] ?? []
        if children.isEmpty {
            row
        } else {
            DisclosureGroup(isExpanded: $expanded) {
                ForEach(children) { DatasetTreeNode(node: $0) }
            } label: {
                row
            }
        }
    }

    private var imported: PoolInfo? { model.poolListing.pools.first { $0.name == pool } }

    private var row: some View {
        TreeRow(title: pool, symbol: "cylinder", tag: Sidebar.pool(pool), detail: imported?.health,
                status: imported == nil ? .gray : (imported?.health == "ONLINE" ? .green : .orange))
            .contextMenu { PoolActions(pool: pool, imported: imported != nil) }
    }
}

struct DatasetTreeNode: View {
    @Environment(AppModel.self) private var model
    let node: DatasetNode
    @State private var expanded = false

    var body: some View {
        if node.children.isEmpty {
            row
        } else {
            DisclosureGroup(isExpanded: $expanded) {
                ForEach(node.children) { DatasetTreeNode(node: $0) }
            } label: {
                row
            }
        }
    }

    private var symbol: String {
        switch node.info.type {
        case .filesystem: return "folder"
        case .volume: return "externaldrive"
        case .snapshot: return "camera"
        case .bookmark: return "bookmark"
        }
    }

    private var row: some View {
        TreeRow(title: node.info.shortName, symbol: symbol, tag: Sidebar.poolDataset(node.info.name),
                detail: node.info.used.map(Format.bytes))
            .contextMenu { DatasetActions(info: node.info) }
    }
}

// MARK: - actions (context menus and detail buttons)

struct PoolActions: View {
    @Environment(AppModel.self) private var model
    let pool: String
    let imported: Bool

    var body: some View {
        Button("New Filesystem…") { model.sheet = .createFilesystem(parent: pool) }
        Button("New Volume…") { model.sheet = .createVolume(parent: pool) }
        Button("Snapshot…") { model.sheet = .snapshot(dataset: pool) }
        Divider()
        Button("Check (Scrub)") { model.perform(.scrub(pool)) }
        Button("Pause Check") { model.perform(.scrub(pool, pause: true)) }
        Button("Stop Check") { model.perform(.scrub(pool, stop: true)) }
        Button("Trim") { model.perform(.trim(pool)) }
        Button("Clear Errors") { model.perform(.clearErrors(pool)) }
        Button("Enable All Features") { model.perform(.upgradePool(pool)) }
        Divider()
        if imported {
            Button("Export") { model.perform(.exportPool(pool)) }
        } else {
            Button("Import") { model.perform(.importPool(pool, searchDirectories: searchDirs)) }
        }
        Button("Remove from Configuration…") { model.confirmation = .removePool(pool) }
        Button("Destroy…", role: .destructive) { model.confirmation = .destroyPool(pool) }
    }

    private var searchDirs: [String] {
        guard let p = model.config.pools.first(where: { $0.name == pool }) else { return [] }
        return p.fileFolder.map { [$0] } ?? []
    }
}

struct DatasetActions: View {
    @Environment(AppModel.self) private var model
    let info: DatasetInfo

    var body: some View {
        switch info.type {
        case .filesystem, .volume:
            if info.type == .filesystem {
                Button("New Filesystem…") { model.sheet = .createFilesystem(parent: info.name) }
                Button("New Volume…") { model.sheet = .createVolume(parent: info.name) }
            }
            Button("Snapshot…") { model.sheet = .snapshot(dataset: info.name) }
            Button("Rename…") { model.sheet = .rename(dataset: info.name) }
            if info.origin != nil { Button("Promote") { model.perform(.promote(info.name)) } }
            Divider()
            if info.type == .volume {
                Button("Export over iSCSI") { shareVolumeOverIscsi() }
                Button("Export over NBD") { shareVolumeOverNbd() }
            } else {
                Button("Share over SMB") { shareOverSmb() }
            }
            Divider()
            Button("Destroy…", role: .destructive) { model.confirmation = .destroyDataset(info.name) }
        case .snapshot:
            Button("Roll Back…") { model.confirmation = .rollback(info.name) }
            Button("Clone…") { model.sheet = .clone(snapshot: info.name) }
            Button("Hold") { model.perform(.hold(info.name, tag: "userzfs")) }
            Button("Release") { model.perform(.release(info.name, tag: "userzfs")) }
            Divider()
            Button("Destroy…", role: .destructive) { model.confirmation = .destroyDataset(info.name) }
        case .bookmark:
            Button("Destroy…", role: .destructive) { model.confirmation = .destroyDataset(info.name) }
        }
    }

    private func shareVolumeOverIscsi() {
        var cfg = model.config
        if cfg.iscsi.targets.isEmpty { cfg.iscsi.targets.append(.init(iqn: AppConfig.defaultIqn("target0"))) }
        var lun = AppConfig.Lun(lun: (cfg.iscsi.targets[0].luns.map(\.lun).max() ?? -1) + 1)
        lun.backend = .volume
        lun.volume = info.name
        cfg.iscsi.targets[0].luns.append(lun)
        cfg.iscsi.enabled = true
        model.config = cfg
        model.selection = Sidebar.lun(cfg.iscsi.targets[0].iqn, lun.lun)
    }

    private func shareVolumeOverNbd() {
        var cfg = model.config
        var e = AppConfig.Export(name: info.name.replacingOccurrences(of: "/", with: "-"))
        e.backend = .volume
        e.volume = info.name
        cfg.nbd.exports.append(e)
        cfg.nbd.enabled = true
        model.config = cfg
        model.selection = Sidebar.export(e.name)
    }

    private func shareOverSmb() {
        var cfg = model.config
        cfg.smb.shares.append(.init(name: info.shortName, dataset: info.name))
        cfg.smb.enabled = true
        model.config = cfg
        model.selection = Sidebar.share(info.shortName)
    }
}

// MARK: - details

struct PoolDetailView: View {
    @Environment(AppModel.self) private var model
    let pool: String

    var body: some View {
        let cfg = model.config.pools.first { $0.name == pool }
        let info = model.poolListing.pools.first { $0.name == pool }
        let statusEntry = model.status?.pools.first { $0.name == pool }
        Form {
            Section { ObjectPerformanceView(key: StatsKey.pool(pool)) }
            Section("Pool") {
                LabeledContent("Name", value: pool)
                LabeledContent("State", value: info?.health ?? statusEntry?.state ?? "not imported")
                if let cfg {
                    LabeledContent("Layout", value: cfg.layout.rawValue)
                    if let folder = cfg.fileFolder {
                        LabeledContent("Files in") {
                            Button(folder) { NSWorkspace.shared.selectFile(nil, inFileViewerRootedAtPath: folder) }.buttonStyle(.link)
                        }
                    }
                }
                if let info {
                    if let size = info.size { LabeledContent("Size", value: Format.bytes(size)) }
                    if let a = info.allocated { LabeledContent("Allocated", value: Format.bytes(a)) }
                    if let f = info.free { LabeledContent("Free", value: Format.bytes(f)) }
                    if let s = info.scan { LabeledContent("Check", value: s) }
                }
            }
            Section("Devices") {
                if let devs = statusEntry?.deviceStatus, !devs.isEmpty {
                    ForEach(devs) { d in
                        LabeledContent(d.spec) {
                            Text(d.state + (d.size.map { " · \(Format.bytes($0))" } ?? "") + (d.error.map { " · \($0)" } ?? ""))
                                .foregroundStyle(d.state == "available" ? .primary : .secondary)
                        }
                    }
                } else if let cfg {
                    ForEach(cfg.devices, id: \.self) { Text($0) }
                }
            }
            if let cfg {
                Section("Startup") {
                    Toggle("Import when the daemon starts", isOn: binding(cfg, \.importAtStart))
                    Toggle("Read-only", isOn: binding(cfg, \.readOnly))
                }
            }
            Section("Actions") {
                HStack {
                    Button("New Filesystem…") { model.sheet = .createFilesystem(parent: pool) }
                    Button("New Volume…") { model.sheet = .createVolume(parent: pool) }
                    Button("Snapshot…") { model.sheet = .snapshot(dataset: pool) }
                }
                HStack {
                    Button("Check (Scrub)") { model.perform(.scrub(pool)) }
                    Button("Trim") { model.perform(.trim(pool)) }
                    Button("Status") { model.perform(.poolStatus(pool)) }
                    Button("History") { model.perform(.poolHistory(pool)) }
                    Button("Properties") { model.perform(.poolProperties(pool)) }
                }
                HStack {
                    if info != nil {
                        Button("Export") { model.perform(.exportPool(pool)) }
                    } else {
                        Button("Import") { model.perform(.importPool(pool, searchDirectories: cfg?.fileFolder.map { [$0] } ?? [])) }
                    }
                    Button("Remove from Configuration…") { model.confirmation = .removePool(pool) }
                    Button("Destroy…", role: .destructive) { model.confirmation = .destroyPool(pool) }
                }
            }
        }
        .formStyle(.grouped)
        .navigationTitle(pool)
    }

    private func binding(_ p: AppConfig.Pool, _ key: WritableKeyPath<AppConfig.Pool, Bool>) -> Binding<Bool> {
        Binding(get: { p[keyPath: key] }, set: { v in
            if let i = model.config.pools.firstIndex(where: { $0.name == p.name }) { model.config.pools[i][keyPath: key] = v }
        })
    }
}

struct DatasetDetailView: View {
    @Environment(AppModel.self) private var model
    let name: String
    @State private var propKey = ""
    @State private var propValue = ""

    var body: some View {
        let info = model.datasets.first { $0.name == name }
        Form {
            if info?.type != .snapshot { Section { ObjectPerformanceView(key: Sidebar.statsKey(Sidebar.poolDataset(name))) } }
            Section(info?.type.rawValue.capitalized ?? "Dataset") {
                LabeledContent("Name", value: name)
                if let info {
                    if let u = info.used { LabeledContent("Used", value: Format.bytes(u)) }
                    if let a = info.available { LabeledContent("Available", value: Format.bytes(a)) }
                    if let r = info.referenced { LabeledContent("Referenced", value: Format.bytes(r)) }
                    if let v = info.volsize { LabeledContent("Volume size", value: Format.bytes(v)) }
                    if let o = info.origin { LabeledContent("Origin", value: o) }
                }
            }
            Section("Properties") {
                Button("Show All Properties") { model.perform(.properties(name)) }
                HStack {
                    TextField("property", text: $propKey).frame(width: 160)
                    TextField("value", text: $propValue)
                    Button("Set") { model.perform(.setProperty(name, propKey, propValue)) }
                        .disabled(propKey.isEmpty || propValue.isEmpty)
                    Button("Inherit") { model.perform(.inherit(name, propKey)) }.disabled(propKey.isEmpty)
                }
            }
            if let info {
                Section("Actions") {
                    HStack { DatasetActions(info: info) }
                }
            }
        }
        .formStyle(.grouped)
        .navigationTitle(name)
    }
}

// MARK: - sheets

struct SheetView: View {
    let sheet: AppSheet
    var body: some View {
        switch sheet {
        case .createPool: CreatePoolSheet()
        case .importPool: ImportPoolSheet()
        case .createRamDisk: CreateRamDiskSheet()
        case .createFilesystem(let p): CreateDatasetSheet(parent: p, volume: false)
        case .createVolume(let p): CreateDatasetSheet(parent: p, volume: true)
        case .snapshot(let d): NameSheet(title: "Snapshot \(d)", field: "Snapshot name", initial: defaultSnapshotName,
                                         option: "Include child datasets") { n, r in .snapshot(d, name: n, recursive: r) }
        case .clone(let s): NameSheet(title: "Clone \(s)", field: "New dataset", initial: s.split(separator: "@").first.map { "\($0)-clone" } ?? "",
                                      option: nil) { n, _ in .clone(s, to: n) }
        case .rename(let d): NameSheet(title: "Rename \(d)", field: "New name", initial: d, option: nil) { n, _ in .rename(d, to: n) }
        case .editTarget(let i): TargetSheet(index: i)
        case .editLun(let t, let i): LunSheet(target: t, index: i)
        case .editExport(let i): ExportSheet(index: i)
        case .editShare(let i): ShareSheet(index: i)
        }
    }

    private var defaultSnapshotName: String {
        let f = DateFormatter()
        f.dateFormat = "yyyy-MM-dd-HHmmss"
        return f.string(from: Date())
    }
}

/// Picks a folder with the standard open panel and keeps access to it (the
/// app is sandboxed: a chosen folder stays usable, by the app and its daemon,
/// only through a security-scoped bookmark).
@MainActor
func chooseFolder(prompt: String, model: AppModel) -> URL? {
    let panel = NSOpenPanel()
    panel.canChooseDirectories = true
    panel.canChooseFiles = false
    panel.canCreateDirectories = true
    panel.allowsMultipleSelection = false
    panel.prompt = prompt
    guard panel.runModal() == .OK, let url = panel.url else { return nil }
    model.rememberAccess(url)
    return url
}

struct CreatePoolSheet: View {
    @Environment(AppModel.self) private var model
    @Environment(\.dismiss) private var dismiss

    enum Backing: String, CaseIterable { case files = "New files", ram = "RAM disks", devices = "Scanned devices" }

    @State private var name = "tank"
    @State private var layout: AppConfig.PoolLayout = .stripe
    @State private var backing: Backing = .files
    @State private var folder: URL?
    @State private var fileCount = 1
    @State private var fileSize = "1G"
    @State private var selected = Set<String>()

    var body: some View {
        VStack(alignment: .leading, spacing: 14) {
            Text("New Pool").font(.title2.bold())
            Form {
                TextField("Name", text: $name)
                Picker("Layout", selection: $layout) {
                    ForEach(AppConfig.PoolLayout.allCases, id: \.self) { Text($0.rawValue).tag($0) }
                }
                Picker("Devices", selection: $backing) {
                    ForEach(Backing.allCases, id: \.self) { Text($0.rawValue).tag($0) }
                }
                .pickerStyle(.segmented)
                switch backing {
                case .files:
                    LabeledContent("Location") {
                        HStack {
                            Text(folder?.path ?? "Choose where the pool's files are stored").foregroundStyle(folder == nil ? .secondary : .primary)
                            Button("Choose…") { folder = chooseFolder(prompt: "Store Pool Here", model: model) }
                        }
                    }
                    Stepper("Files: \(fileCount)", value: $fileCount, in: 1...32)
                    TextField("Size of each file", text: $fileSize)
                case .ram:
                    if model.ramDisks.isEmpty { Text("No RAM disks. Create them in Devices first.").foregroundStyle(.secondary) }
                    ForEach(model.ramDisks) { d in
                        Toggle("ram:\(d.name) (\(Format.bytes(d.size)))", isOn: member("ram:\(d.name)"))
                    }
                case .devices:
                    if (model.scanResult?.devices ?? []).isEmpty {
                        Text("No scanned devices. Add scan locations in Devices and scan first.").foregroundStyle(.secondary)
                    }
                    ForEach(model.scanResult?.devices ?? []) { d in
                        Toggle("\(d.name) (\(Format.bytes(d.size)))", isOn: member(d.name))
                    }
                }
                if let problem { Text(problem).foregroundStyle(.red).font(.callout) }
            }
            HStack {
                Spacer()
                Button("Cancel") { dismiss() }.keyboardShortcut(.cancelAction)
                Button("Create") {
                    model.createPool(name: name, layout: layout, folder: backing == .files ? folder : nil,
                                     fileCount: backing == .files ? fileCount : 0, fileSize: fileSize,
                                     devices: backing == .files ? [] : selected.sorted())
                    dismiss()
                }
                .keyboardShortcut(.defaultAction)
                .disabled(problem != nil)
            }
        }
        .padding(20)
        .frame(width: 520)
    }

    private func member(_ spec: String) -> Binding<Bool> {
        Binding(get: { selected.contains(spec) }, set: { if $0 { selected.insert(spec) } else { selected.remove(spec) } })
    }

    private var deviceCount: Int { backing == .files ? fileCount : selected.count }

    private var problem: String? {
        if name.isEmpty || name.contains(where: { " /@:".contains($0) }) { return "Enter a pool name without spaces, '/', '@' or ':'." }
        if model.config.pools.contains(where: { $0.name == name }) { return "A pool named \(name) already exists." }
        if backing == .files && folder == nil { return "Choose where the pool's files are stored." }
        if backing == .files, (AppConfig.bytes(fileSize) ?? 0) < 64 << 20 { return "Each file must be at least 64M." }
        if deviceCount < layout.minimumDevices { return "\(layout.rawValue) needs at least \(layout.minimumDevices) device(s)." }
        return nil
    }
}

struct ImportPoolSheet: View {
    @Environment(AppModel.self) private var model
    @Environment(\.dismiss) private var dismiss
    @State private var name = ""
    @State private var folders: [String] = []
    @State private var readOnly = false

    var body: some View {
        VStack(alignment: .leading, spacing: 14) {
            Text("Import Pool").font(.title2.bold())
            Text("Pools are searched for only in the folders and devices you list here.").foregroundStyle(.secondary)
            List {
                ForEach(folders, id: \.self) { Text($0) }
                    .onDelete { folders.remove(atOffsets: $0) }
            }
            .frame(height: 110)
            HStack {
                Button("Add Folder…") { if let u = chooseFolder(prompt: "Search Here", model: model) { folders.append(u.path) } }
                Button("Use Scan Locations") { folders = model.config.scan }
                Spacer()
            }
            Form {
                TextField("Pool name (empty: list importable pools)", text: $name)
                Toggle("Import read-only", isOn: $readOnly)
            }
            HStack {
                Spacer()
                Button("Cancel") { dismiss() }.keyboardShortcut(.cancelAction)
                Button(name.isEmpty ? "Find Pools" : "Import") {
                    model.perform(.importPool(name.isEmpty ? nil : name, searchDirectories: folders, readOnly: readOnly))
                    if !name.isEmpty && !model.config.pools.contains(where: { $0.name == name }) {
                        var p = AppConfig.Pool(name: name, devices: folders)
                        p.readOnly = readOnly
                        model.config.pools.append(p)
                    }
                    dismiss()
                }
                .keyboardShortcut(.defaultAction)
                .disabled(folders.isEmpty)
            }
        }
        .padding(20)
        .frame(width: 520)
    }
}

struct CreateDatasetSheet: View {
    @Environment(AppModel.self) private var model
    @Environment(\.dismiss) private var dismiss
    let parent: String
    let volume: Bool
    @State private var child = ""
    @State private var size = "10G"
    @State private var blockSize = "16K"
    @State private var sparse = true
    @State private var compression = "lz4"
    @State private var caseInsensitive = false

    var body: some View {
        VStack(alignment: .leading, spacing: 14) {
            Text(volume ? "New Volume in \(parent)" : "New Filesystem in \(parent)").font(.title2.bold())
            Form {
                TextField("Name", text: $child)
                if volume {
                    TextField("Size", text: $size)
                    Picker("Block size", selection: $blockSize) {
                        ForEach(["4K", "8K", "16K", "32K", "64K", "128K"], id: \.self) { Text($0) }
                    }
                    Toggle("Thin provisioned (sparse)", isOn: $sparse)
                } else {
                    Toggle("Case-insensitive names (recommended for SMB)", isOn: $caseInsensitive)
                }
                Picker("Compression", selection: $compression) {
                    ForEach(["off", "lz4", "zstd", "gzip"], id: \.self) { Text($0) }
                }
            }
            HStack {
                Spacer()
                Button("Cancel") { dismiss() }.keyboardShortcut(.cancelAction)
                Button("Create") {
                    let full = "\(parent)/\(child)"
                    var props = ["compression": compression]
                    if volume {
                        model.perform(.createVolume(full, size: size, blockSize: blockSize, sparse: sparse, properties: props))
                    } else {
                        if caseInsensitive { props["casesensitivity"] = "insensitive" }
                        model.perform(.createFilesystem(full, properties: props))
                    }
                    dismiss()
                }
                .keyboardShortcut(.defaultAction)
                .disabled(child.isEmpty || child.contains("@") || (volume && AppConfig.bytes(size) == nil))
            }
        }
        .padding(20)
        .frame(width: 480)
    }
}

/// A sheet asking for one name, with an optional checkbox.
struct NameSheet: View {
    @Environment(AppModel.self) private var model
    @Environment(\.dismiss) private var dismiss
    let title: String
    let field: String
    let option: String?
    let operation: (String, Bool) -> ZfsOperation
    @State private var name: String
    @State private var flag = false

    init(title: String, field: String, initial: String, option: String?, operation: @escaping (String, Bool) -> ZfsOperation) {
        self.title = title
        self.field = field
        self.option = option
        self.operation = operation
        _name = State(initialValue: initial)
    }

    var body: some View {
        VStack(alignment: .leading, spacing: 14) {
            Text(title).font(.title2.bold())
            Form {
                TextField(field, text: $name)
                if let option { Toggle(option, isOn: $flag) }
            }
            HStack {
                Spacer()
                Button("Cancel") { dismiss() }.keyboardShortcut(.cancelAction)
                Button("OK") {
                    model.perform(operation(name, flag))
                    dismiss()
                }
                .keyboardShortcut(.defaultAction)
                .disabled(name.isEmpty)
            }
        }
        .padding(20)
        .frame(width: 440)
    }
}
