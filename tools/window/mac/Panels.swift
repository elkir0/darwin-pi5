// Panels.swift: the three requests that are for the shell and never reach the engine: the panels of
// macOS for a file to read and a file to write, and the pages of the project in the browser.
// The window never gives an address: the shell knows the two.
// SPDX-License-Identifier: MIT
import AppKit

enum Panels {
    static let guide = URL(string: "https://github.com/elkir0/darwin-pi5/blob/main/docs/install.md")!
    static let issues = URL(string: "https://github.com/elkir0/darwin-pi5/issues")!

    /// The system's panel for a file to read: its path, or nil when it is given up.
    static func pickImage(in window: NSWindow?, done: @escaping (String?) -> Void) {
        let panel = NSOpenPanel()
        panel.canChooseFiles = true
        panel.canChooseDirectories = false
        panel.allowsMultipleSelection = false
        panel.directoryURL = FileManager.default.urls(for: .downloadsDirectory, in: .userDomainMask).first
        show(panel, in: window) { answer in
            done(answer == .OK ? panel.url?.path : nil)
        }
    }

    /// The system's panel for a file to write, with the name the window gives.
    static func pickSave(named name: String, in window: NSWindow?, done: @escaping (String?) -> Void) {
        let panel = NSSavePanel()
        panel.nameFieldStringValue = name
        panel.allowsOtherFileTypes = true
        panel.directoryURL = FileManager.default.homeDirectoryForCurrentUser
        show(panel, in: window) { answer in
            done(answer == .OK ? panel.url?.path : nil)
        }
    }

    /// The guide of the installer, or the page of its problems, in the browser.
    static func open(_ what: String) {
        let page = what == "issues" ? issues : guide
        NSWorkspace.shared.open(page)
    }

    private static func show(
        _ panel: NSSavePanel,
        in window: NSWindow?,
        done: @escaping (NSApplication.ModalResponse) -> Void
    ) {
        if let window {
            panel.beginSheetModal(for: window, completionHandler: done)
        } else {
            panel.begin(completionHandler: done)
        }
    }
}
