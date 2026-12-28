// Program.swift: the application of the window: one window, the menus (the standard Edit menu, the
// About panel, the size of the text), and the end: a question when the work goes on, then `stop`
// and `quit`, then a wait of up to ten seconds. macOS 14 or later, Apple silicon.
// SPDX-License-Identifier: MIT
import AppKit

@main
enum Program {
    @MainActor
    static func main() {
        signal(SIGPIPE, SIG_IGN) // a write to an engine that ended is an error, not the end of us
        let application = NSApplication.shared
        application.setActivationPolicy(.regular)
        let delegate = Delegate()
        application.delegate = delegate
        application.run()
        withExtendedLifetime(delegate) {}
    }
}

final class Delegate: NSObject, NSApplicationDelegate {
    /// The wait for the engine when the work is stopped, and when nothing goes on.
    static let waitWhileWorking: TimeInterval = 10
    static let waitIdle: TimeInterval = 3

    private var window: InstallerWindow?

    func applicationDidFinishLaunching(_ notification: Notification) {
        Menu.build(target: self)
        let window = InstallerWindow()
        self.window = window
        window.show()
        NSApp.activate(ignoringOtherApps: true)
    }

    func applicationShouldTerminateAfterLastWindowClosed(_ sender: NSApplication) -> Bool {
        true
    }

    func applicationShouldTerminate(_ sender: NSApplication) -> NSApplication.TerminateReply {
        guard let window, let link = window.link, link.isRunning else {
            return .terminateNow
        }
        guard window.prepareToQuit() else {
            return .terminateCancel
        }
        let timeout = window.watcher.working ? Self.waitWhileWorking : Self.waitIdle
        link.stopAndQuit(timeout: timeout) {
            sender.reply(toApplicationShouldTerminate: true)
        }
        return .terminateLater
    }

    @objc func biggerText(_ sender: Any?) {
        window?.zoom(by: 1.2)
    }

    @objc func smallerText(_ sender: Any?) {
        window?.zoom(by: 1 / 1.2)
    }

    @objc func actualSize(_ sender: Any?) {
        window?.actualSize()
    }

    func validateMenuItem(_ menuItem: NSMenuItem) -> Bool {
        window != nil
    }
}

/// The menu bar: the application's menu with its About panel, the standard Edit menu (the copy and
/// the paste of the fields), a View menu for the size of the text, and the Window menu. The items of
/// the standard actions have no title: macOS gives them the words of the system.
enum Menu {
    @MainActor
    static func build(target: Delegate) {
        let main = NSMenu()
        let name = Bundle.main.object(forInfoDictionaryKey: "CFBundleName") as? String ?? ""

        let application = NSMenu(title: name)
        application.addItem(
            withTitle: "",
            action: #selector(NSApplication.orderFrontStandardAboutPanel(_:)),
            keyEquivalent: ""
        )
        application.addItem(.separator())
        application.addItem(withTitle: "", action: #selector(NSApplication.hide(_:)), keyEquivalent: "h")
        let others = application.addItem(
            withTitle: "",
            action: #selector(NSApplication.hideOtherApplications(_:)),
            keyEquivalent: "h"
        )
        others.keyEquivalentModifierMask = [.command, .option]
        let all = application.addItem(
            withTitle: "",
            action: #selector(NSApplication.unhideAllApplications(_:)),
            keyEquivalent: ""
        )
        _ = all
        application.addItem(.separator())
        application.addItem(withTitle: "", action: #selector(NSApplication.terminate(_:)), keyEquivalent: "q")
        main.addItem(withTitle: name, action: nil, keyEquivalent: "").submenu = application

        let edit = NSMenu(title: Shell.text("menu.edit"))
        edit.addItem(withTitle: "", action: Selector(("undo:")), keyEquivalent: "z")
        let redo = edit.addItem(withTitle: "", action: Selector(("redo:")), keyEquivalent: "z")
        redo.keyEquivalentModifierMask = [.command, .shift]
        edit.addItem(.separator())
        edit.addItem(withTitle: "", action: #selector(NSText.cut(_:)), keyEquivalent: "x")
        edit.addItem(withTitle: "", action: #selector(NSText.copy(_:)), keyEquivalent: "c")
        edit.addItem(withTitle: "", action: #selector(NSText.paste(_:)), keyEquivalent: "v")
        edit.addItem(withTitle: "", action: #selector(NSText.delete(_:)), keyEquivalent: "")
        edit.addItem(withTitle: "", action: #selector(NSText.selectAll(_:)), keyEquivalent: "a")
        main.addItem(withTitle: Shell.text("menu.edit"), action: nil, keyEquivalent: "").submenu = edit

        let view = NSMenu(title: Shell.text("menu.view"))
        view.addItem(
            withTitle: Shell.text("menu.bigger"),
            action: #selector(Delegate.biggerText(_:)),
            keyEquivalent: "+"
        ).target = target
        let equal = view.addItem(
            withTitle: Shell.text("menu.bigger"),
            action: #selector(Delegate.biggerText(_:)),
            keyEquivalent: "="
        )
        equal.target = target
        equal.isAlternate = true
        view.addItem(
            withTitle: Shell.text("menu.smaller"),
            action: #selector(Delegate.smallerText(_:)),
            keyEquivalent: "-"
        ).target = target
        view.addItem(.separator())
        view.addItem(
            withTitle: Shell.text("menu.actual"),
            action: #selector(Delegate.actualSize(_:)),
            keyEquivalent: "0"
        ).target = target
        main.addItem(withTitle: Shell.text("menu.view"), action: nil, keyEquivalent: "").submenu = view

        let windows = NSMenu(title: Shell.text("menu.window"))
        windows.addItem(withTitle: "", action: #selector(NSWindow.performMiniaturize(_:)), keyEquivalent: "m")
        windows.addItem(withTitle: "", action: #selector(NSWindow.performZoom(_:)), keyEquivalent: "")
        windows.addItem(.separator())
        windows.addItem(withTitle: "", action: #selector(NSApplication.arrangeInFront(_:)), keyEquivalent: "")
        main.addItem(withTitle: Shell.text("menu.window"), action: nil, keyEquivalent: "").submenu = windows

        NSApp.mainMenu = main
        NSApp.windowsMenu = windows
        NSApp.servicesMenu = nil
    }
}
