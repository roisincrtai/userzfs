// UserZFSApp.swift — UserZFS: standalone ZFS management app.

import AppKit
import SwiftUI
import UserZFSKit

/// Stops the app's daemon before the app exits.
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
                .frame(minWidth: 980, minHeight: 620)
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
            CommandGroup(after: .newItem) {
                Button("New Pool…") { model.sheet = .createPool }
                    .keyboardShortcut("n", modifiers: [.command, .shift])
            }
        }

        Window("Daemon Log", id: DaemonLogWindow.id) {
            DaemonLogWindow()
                .environment(model)
                .frame(minWidth: 640, minHeight: 360)
        }

        Settings {
            AppSettingsView()
                .environment(model)
        }
    }
}
