// DaemonEntry.swift — running the userzfs daemon through its library API.
//
// The app has no separate daemon executable. To start its daemon it launches
// itself as a subprocess with `--start-userzfs CONFIG`; that subprocess loads
// libuserzfsd from the app bundle and calls start_userzfs() in subprocess
// mode, which returns (and the subprocess exits) when the daemon stops.

import CUserZFSD
import Foundation

public enum DaemonEntry {
    public static let flag = "--start-userzfs"

    /// Call first thing in main: if this process was launched as the daemon
    /// subprocess, runs the daemon and exits; otherwise returns.
    public static func runIfRequested(arguments: [String] = CommandLine.arguments) {
        guard arguments.count >= 2, arguments[1] == flag else { return }
        let config = arguments.count >= 3 ? arguments[2] : nil
        if let config {
            // the user's chosen folders (bookmarks.plist beside the configuration)
            let file = URL(fileURLWithPath: config).deletingLastPathComponent().appendingPathComponent("bookmarks.plist")
            let r = FolderAccess.activateAll(in: file)
            if !r.failed.isEmpty {
                FileHandle.standardError.write("UserZFS: no access to \(r.failed.joined(separator: ", ")); choose them again in the app\n".data(using: .utf8)!)
            }
        }
        exit(run(config: config, mode: Int32(USERZFSD_MODE_SUBPROCESS)))
    }

    /// Candidate locations of libuserzfsd, most specific first.
    public static func libraryCandidates() -> [URL] {
        var urls: [URL] = []
        if let env = ProcessInfo.processInfo.environment["USERZFS_LIBUSERZFSD"] {
            urls.append(URL(fileURLWithPath: env))
        }
        if let fw = Bundle.main.privateFrameworksURL {
            urls.append(fw.appendingPathComponent("libuserzfsd.0.dylib"))
        }
        if let exe = Bundle.main.executableURL?.resolvingSymlinksInPath().deletingLastPathComponent() {
            urls.append(exe.appendingPathComponent("../Frameworks/libuserzfsd.0.dylib").standardizedFileURL)
            urls.append(exe.appendingPathComponent("../lib/libuserzfsd.0.dylib").standardizedFileURL)
        }
        return urls
    }

    public static var libraryURL: URL? {
        libraryCandidates().first { FileManager.default.fileExists(atPath: $0.path) }
    }

    /// Loads libuserzfsd and runs start_userzfs(). Returns its exit status.
    public static func run(config: String?, mode: Int32, checkOnly: Bool = false) -> Int32 {
        guard let url = libraryURL else {
            FileHandle.standardError.write("UserZFS: libuserzfsd not found\n".data(using: .utf8)!)
            return 1
        }
        guard let handle = dlopen(url.path, RTLD_NOW | RTLD_LOCAL) else {
            let msg = dlerror().map { String(cString: $0) } ?? "unknown error"
            FileHandle.standardError.write("UserZFS: cannot load \(url.path): \(msg)\n".data(using: .utf8)!)
            return 1
        }
        guard let sym = dlsym(handle, "start_userzfs") else {
            FileHandle.standardError.write("UserZFS: start_userzfs missing in \(url.path)\n".data(using: .utf8)!)
            return 1
        }
        typealias StartFn = @convention(c) (UnsafePointer<start_userzfs_options>?) -> Int32
        let start = unsafeBitCast(sym, to: StartFn.self)
        var options = start_userzfs_options()
        options.size = UInt32(MemoryLayout<start_userzfs_options>.size)
        options.mode = mode
        options.check_only = checkOnly ? 1 : 0
        guard let config else { return start(&options) }
        return config.withCString { path in
            options.config_path = path
            return start(&options)
        }
    }
}
