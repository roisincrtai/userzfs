// FolderAccess.swift — access to folders and files the user chose, inside
// the app sandbox.
//
// A sandboxed app may use a folder the user picked in an open panel only
// while it holds a security-scoped bookmark to it. The app stores one per
// chosen folder in bookmarks.plist next to its configuration; both the app
// and its daemon subprocess (the same app, launched again) resolve them at
// start so pool files, scan folders and file exports stay reachable across
// launches. Outside the sandbox the bookmarks are harmless.

import Foundation

public enum FolderAccess {
    /// Remembers access to `url` (a folder or file the user chose).
    @discardableResult
    public static func remember(_ url: URL, in file: URL) -> Bool {
        guard let data = try? url.bookmarkData(options: [.withSecurityScope], includingResourceValuesForKeys: nil,
                                               relativeTo: nil) else { return false }
        var all = load(file)
        all[url.path] = data
        return save(all, to: file)
    }

    public static func forget(_ path: String, in file: URL) {
        var all = load(file)
        if all.removeValue(forKey: path) != nil { _ = save(all, to: file) }
    }

    public static func paths(in file: URL) -> [String] { load(file).keys.sorted() }

    /// Resolves every bookmark and starts accessing it for the life of the
    /// process. Returns the paths now accessible and the ones that failed.
    @discardableResult
    public static func activateAll(in file: URL) -> (active: [String], failed: [String]) {
        var all = load(file)
        var active: [String] = [], failed: [String] = []
        var changed = false
        for (path, data) in all.sorted(by: { $0.key < $1.key }) {
            var stale = false
            guard let url = try? URL(resolvingBookmarkData: data, options: [.withSecurityScope], relativeTo: nil,
                                     bookmarkDataIsStale: &stale) else {
                failed.append(path)
                continue
            }
            _ = url.startAccessingSecurityScopedResource()
            active.append(url.path)
            if stale, let fresh = try? url.bookmarkData(options: [.withSecurityScope], includingResourceValuesForKeys: nil,
                                                        relativeTo: nil) {
                all[path] = fresh
                changed = true
            }
        }
        if changed { _ = save(all, to: file) }
        return (active, failed)
    }

    /// Whether this process runs in the app sandbox.
    public static var isSandboxed: Bool {
        ProcessInfo.processInfo.environment["APP_SANDBOX_CONTAINER_ID"] != nil
    }

    static func load(_ file: URL) -> [String: Data] {
        guard let data = try? Data(contentsOf: file),
              let obj = try? PropertyListSerialization.propertyList(from: data, format: nil) as? [String: Data] else { return [:] }
        return obj
    }

    static func save(_ all: [String: Data], to file: URL) -> Bool {
        guard let data = try? PropertyListSerialization.data(fromPropertyList: all, format: .binary, options: 0) else { return false }
        try? FileManager.default.createDirectory(at: file.deletingLastPathComponent(), withIntermediateDirectories: true)
        return (try? data.write(to: file, options: .atomic)) != nil
    }
}
