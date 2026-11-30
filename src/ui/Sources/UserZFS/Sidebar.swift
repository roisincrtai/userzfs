// Sidebar.swift — the navigation tree, laid out like the iSCSI target app:
//
//   UserZFS                     overview of everything, total I/O
//     Pools                     pools and their devices (RAM disks, scan)
//       tank                    the pool: devices, health, its I/O
//         tank/data             datasets nest by path …
//           tank/data@monday    … with their snapshots
//     Datasets                  every dataset by kind
//       Filesystems / Volumes / Snapshots
//     Sharing
//       iSCSI → targets → LUNs
//       SMB → shares
//       NBD → exports
//
// Every row is selectable, folders included; the detail pane shows the
// selected object with its own performance plots.

import SwiftUI
import UserZFSKit

/// Selection tags of the sidebar.
enum Sidebar {
    static let root = "root"
    static let pools = "pools"
    static let datasets = "datasets"
    static let filesystems = "datasets:filesystem"
    static let volumes = "datasets:volume"
    static let snapshots = "datasets:snapshot"
    static let sharing = "sharing"
    static let iscsi = "sharing:iscsi"
    static let smb = "sharing:smb"
    static let nbd = "sharing:nbd"

    static func pool(_ n: String) -> String { "pool:" + n }
    /// A dataset in a pool's tree.
    static func poolDataset(_ n: String) -> String { "ds:" + n }
    /// A dataset under Datasets.
    static func dataset(_ n: String) -> String { "dt:" + n }
    static func target(_ iqn: String) -> String { "target:" + iqn }
    static func lun(_ iqn: String, _ lun: Int) -> String { "lun:\(iqn)/\(lun)" }
    static func export(_ n: String) -> String { "export:" + n }
    static func share(_ n: String) -> String { "share:" + n }

    /// The value after a "kind:" prefix, if `tag` has it.
    static func value(_ tag: String, _ prefix: String) -> String? {
        tag.hasPrefix(prefix) ? String(tag.dropFirst(prefix.count)) : nil
    }

    /// (iqn, lun) of a LUN tag.
    static func lunParts(_ tag: String) -> (String, Int)? {
        guard let v = value(tag, "lun:"), let slash = v.lastIndex(of: "/"), let n = Int(v[v.index(after: slash)...]) else { return nil }
        return (String(v[..<slash]), n)
    }

    /// The statistics object plotted for a selection.
    static func statsKey(_ tag: String) -> String {
        if let n = value(tag, "pool:") { return StatsKey.pool(n) }
        if let n = value(tag, "ds:") ?? value(tag, "dt:") {
            return StatsKey.dataset(n.split(separator: "@").first.map(String.init) ?? n)
        }
        if let iqn = value(tag, "target:") { return "target:" + iqn }
        if let (iqn, l) = lunParts(tag) { return StatsKey.lun(iqn, l) }
        if let n = value(tag, "export:") { return StatsKey.export(n) }
        if let n = value(tag, "share:") { return StatsKey.share(n) }
        switch tag {
        case pools: return "pools"
        case iscsi: return StatsKey.service("iscsi")
        case smb: return StatsKey.service("smb")
        case nbd: return StatsKey.service("nbd")
        default: return StatsKey.all
        }
    }
}

struct SidebarView: View {
    @Environment(AppModel.self) private var model
    @State private var rootExpanded = true
    @State private var poolsExpanded = true
    @State private var datasetsExpanded = false
    @State private var sharingExpanded = true

    var body: some View {
        @Bindable var m = model
        List(selection: $m.selection) {
            DisclosureGroup(isExpanded: $rootExpanded) {
                poolsNode
                datasetsNode
                sharingNode
            } label: {
                TreeRow(title: "UserZFS", symbol: "cylinder.split.1x2.fill", tag: Sidebar.root)
            }
        }
        .listStyle(.sidebar)
    }

    // MARK: Pools

    private var poolsNode: some View {
        DisclosureGroup(isExpanded: $poolsExpanded) {
            ForEach(model.poolNames, id: \.self) { PoolTreeNode(pool: $0) }
        } label: {
            TreeRow(title: "Pools", symbol: "cylinder.split.1x2", tag: Sidebar.pools, badge: model.poolNames.count)
                .contextMenu {
                    Button("New Pool…") { model.sheet = .createPool }
                    Button("Import Pool…") { model.sheet = .importPool }
                    Divider()
                    Button("New RAM Disk…") { model.sheet = .createRamDisk }
                }
        }
    }

    // MARK: Datasets

    private var datasetsNode: some View {
        DisclosureGroup(isExpanded: $datasetsExpanded) {
            kindNode("Filesystems", "folder", Sidebar.filesystems, .filesystem)
            kindNode("Volumes", "externaldrive", Sidebar.volumes, .volume)
            kindNode("Snapshots", "camera", Sidebar.snapshots, .snapshot)
        } label: {
            TreeRow(title: "Datasets", symbol: "square.stack.3d.up", tag: Sidebar.datasets,
                    badge: model.datasets.filter { $0.type != .snapshot && $0.parent != nil }.count)
        }
    }

    private func kindNode(_ title: String, _ symbol: String, _ tag: String, _ type: DatasetType) -> some View {
        let items = model.datasets.filter { $0.type == type && $0.parent != nil }
        return DisclosureGroup {
            ForEach(items) { d in
                TreeRow(title: d.name, symbol: symbol, tag: Sidebar.dataset(d.name))
                    .contextMenu { DatasetActions(info: d) }
            }
        } label: {
            TreeRow(title: title, symbol: symbol, tag: tag, badge: items.count)
        }
    }

    // MARK: Sharing

    private var sharingNode: some View {
        DisclosureGroup(isExpanded: $sharingExpanded) {
            DisclosureGroup {
                ForEach(model.config.iscsi.targets) { t in
                    DisclosureGroup {
                        ForEach(t.luns) { l in
                            TreeRow(title: "LUN \(l.lun)  \(lunSource(l))", symbol: "internaldrive", tag: Sidebar.lun(t.iqn, l.lun))
                        }
                    } label: {
                        TreeRow(title: t.alias.isEmpty ? t.iqn : t.alias, symbol: "target", tag: Sidebar.target(t.iqn))
                    }
                }
            } label: {
                TreeRow(title: "iSCSI", symbol: "externaldrive.connected.to.line.below", tag: Sidebar.iscsi,
                        status: serviceDot(model.config.iscsi.enabled, model.iscsi?.running))
            }
            DisclosureGroup {
                ForEach(model.config.smb.shares) { s in
                    TreeRow(title: s.name, symbol: "folder.badge.person.crop", tag: Sidebar.share(s.name))
                }
            } label: {
                TreeRow(title: "SMB", symbol: "network", tag: Sidebar.smb,
                        status: serviceDot(model.config.smb.enabled, model.smb?.running))
            }
            DisclosureGroup {
                ForEach(model.config.nbd.exports) { e in
                    TreeRow(title: e.name, symbol: "shippingbox", tag: Sidebar.export(e.name))
                }
            } label: {
                TreeRow(title: "NBD", symbol: "server.rack", tag: Sidebar.nbd,
                        status: serviceDot(model.config.nbd.enabled, model.nbd?.running))
            }
        } label: {
            TreeRow(title: "Sharing", symbol: "square.and.arrow.up.on.square", tag: Sidebar.sharing)
        }
    }

    private func lunSource(_ l: AppConfig.Lun) -> String {
        switch l.backend {
        case .volume: return l.volume
        case .ram: return "RAM \(l.size)"
        case .file: return (l.path as NSString).lastPathComponent
        }
    }

    private func serviceDot(_ enabled: Bool, _ running: Bool?) -> Color {
        if running == true { return .green }
        return enabled ? .orange : .gray
    }
}

/// One sidebar row; the list selects it by its tag (a click selects, the
/// disclosure triangle alone expands or collapses).
struct TreeRow: View {
    let title: String
    let symbol: String
    let tag: String
    var badge: Int? = nil
    var detail: String? = nil
    var status: Color? = nil

    var body: some View {
        HStack(spacing: 6) {
            Label(title, systemImage: symbol).lineLimit(1).truncationMode(.middle)
            Spacer(minLength: 4)
            if let detail { Text(detail).font(.caption).foregroundStyle(.secondary) }
            if let badge, badge > 0 { Text("\(badge)").font(.caption).foregroundStyle(.secondary) }
            if let status { Circle().fill(status).frame(width: 7, height: 7) }
        }
        .tag(tag)
    }
}

/// Throughput and IOPS of one object, as in the iSCSI target app.
struct ObjectPerformanceView: View {
    @Environment(AppModel.self) private var model
    let key: String
    var plotHeight: CGFloat = 130

    var body: some View {
        let set = model.plots(key)
        GroupBox {
            VStack(alignment: .leading, spacing: 8) {
                Grid(horizontalSpacing: 10, verticalSpacing: 10) {
                    GridRow {
                        RealtimePlotView(viewModel: set.readMB).frame(height: plotHeight)
                        RealtimePlotView(viewModel: set.writeMB).frame(height: plotHeight)
                    }
                    GridRow {
                        RealtimePlotView(viewModel: set.readIops).frame(height: plotHeight)
                        RealtimePlotView(viewModel: set.writeIops).frame(height: plotHeight)
                    }
                }
                HStack {
                    Text(String(format: "read %.1f MB/s · %.0f IOPS    write %.1f MB/s · %.0f IOPS",
                                set.rates.readMBps, set.rates.readIops, set.rates.writeMBps, set.rates.writeIops))
                    Spacer()
                    Text("total \(Format.bytes(set.total.bytesRead)) read · \(Format.bytes(set.total.bytesWritten)) written")
                }
                .font(.system(.caption, design: .monospaced))
                .foregroundStyle(.secondary)
            }
        } label: {
            Label("Performance", systemImage: "chart.xyaxis.line")
        }
    }
}
