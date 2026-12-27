// CompanionApp.swift: the program: one window, or one picture.
// SPDX-License-Identifier: MIT
import SwiftUI

@main
enum Program {
    @MainActor static func main() {
        if Options.current.snapshot != nil { Picture.drawAndLeave() }
        CompanionApp.main()
    }
}

struct CompanionApp: App {
    @NSApplicationDelegateAdaptor private var delegate: Delegate
    @State private var model = CompanionModel(control: Self.control())

    var body: some Scene {
        Window(Words.text("app.name"), id: "companion") {
            CompanionView(model: model)
                .task { await model.read() }
                .onReceive(Self.cameToFront) { _ in
                    Task { await model.read() }
                }
        }
        .defaultSize(width: Layout.width, height: Self.height)
        .windowResizability(.contentSize)
        .commands {
            CommandGroup(replacing: .newItem) {
                Button(Words.text("menu.read")) { Task { await model.read() } }.keyboardShortcut("r")
            }
            CommandGroup(replacing: .help) {} // there is no help book behind it
        }
    }

    private static let cameToFront = NotificationCenter.default.publisher(
        for: NSApplication.didBecomeActiveNotification
    )

    /// A small screen (1024x768) has less than 720 points between the menu bar and the Dock.
    private static var height: CGFloat {
        let room = (NSScreen.main?.visibleFrame.height ?? Layout.height + 40) - 40
        return min(Layout.height, max(Layout.leastHeight, room))
    }

    private static func control() -> any ServiceControl {
        guard Options.current.demo else { return LiveControl() }
        do {
            return try DemoControl(catalogue: Options.current.catalogueText())
        } catch {
            Options.leave((error as? Options.Wrong)?.words ?? "\(error)")
        }
    }

    final class Delegate: NSObject, NSApplicationDelegate {
        func applicationShouldTerminateAfterLastWindowClosed(_ sender: NSApplication) -> Bool { true }
    }
}
