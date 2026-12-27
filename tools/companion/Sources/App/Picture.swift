// Picture.swift: `--snapshot`: the window's own views, drawn into a file. No window is ever put on a screen.
// SPDX-License-Identifier: MIT
import SwiftUI

@MainActor
enum Picture {
    static func drawAndLeave() -> Never {
        let options = Options.current
        let application = NSApplication.shared
        application.setActivationPolicy(.prohibited) // neither in the Dock nor in front
        application.appearance = NSAppearance(named: options.dark ? .darkAqua : .aqua)
        Task {
            do {
                let demo = try DemoControl(catalogue: options.catalogueText())
                let model = CompanionModel(control: MadeUpControl(groups: try await demo.read().groups))
                await model.read()
                let view = CompanionView(model: model).environment(\.controlActiveState, .key)
                let data = try await draw(view, size: options.size)
                try data.write(to: URL(fileURLWithPath: options.snapshot ?? ""))
                exit(0)
            } catch {
                Options.leave((error as? Options.Wrong)?.words ?? error.localizedDescription)
            }
        }
        RunLoop.main.run()
        exit(1)
    }

    /// Two pixels a point, whatever the screen, or without one.
    static func draw(_ view: some View, size: CGSize) async throws -> Data {
        let window = UnseenWindow(
            contentRect: CGRect(origin: .zero, size: size), styleMask: [.titled], backing: .buffered,
            defer: true
        )
        let host = NSHostingView(rootView: view)
        host.sizingOptions = []
        window.contentView = host
        window.setContentSize(size)
        // A few turns of the main thread: SwiftUI makes the rows of a list, and their controls, after the
        // first layout.
        for _ in 0..<20 {
            host.layoutSubtreeIfNeeded()
            try await Task.sleep(for: .milliseconds(25))
        }
        guard
            let picture = NSBitmapImageRep(
                bitmapDataPlanes: nil, pixelsWide: Int(size.width) * 2, pixelsHigh: Int(size.height) * 2,
                bitsPerSample: 8, samplesPerPixel: 4, hasAlpha: true, isPlanar: false,
                colorSpaceName: .deviceRGB, bytesPerRow: 0, bitsPerPixel: 0
            )
        else { throw Options.Wrong(words: "no memory for the picture") }
        picture.size = size
        host.cacheDisplay(in: host.bounds, to: picture)
        guard let data = picture.representation(using: .png, properties: [:]) else {
            throw Options.Wrong(words: "the picture cannot be written as PNG")
        }
        return data
    }

    /// Never ordered in, and drawn as the window in front: its switches have their colours.
    private final class UnseenWindow: NSWindow {
        override var isKeyWindow: Bool { true }
        override var isMainWindow: Bool { true }
        override var backingScaleFactor: CGFloat { 2 } // sharp without a screen too (a remote shell)
        // The names AppKit asks for by itself; where it does not have them, nobody calls these two.
        @objc var hasKeyAppearance: Bool { true }
        @objc(_hasActiveControls) var hasActiveControls: Bool { true }
    }
}

/// The four states of `--state`, with invented figures. Nothing can be changed in a picture.
private struct MadeUpControl: ServiceControl {
    let groups: [ServiceGroup]

    func read() async throws -> Snapshot {
        let state = Options.current.state
        var atBoot: [String: GroupState] = [:]
        for group in groups {
            switch group.kind {
            case .rest: atBoot[group.id] = state == .full ? .on : .off
            case .quiet: atBoot[group.id] = .off
            case .keep: atBoot[group.id] = .on
            }
        }
        if state == .custom {
            atBoot["photos"] = .on
            atBoot["messages"] = .mixed
        }
        var now = atBoot
        if state == .custom {
            now["photos"] = .off
            now["games"] = .on
        }
        var usage: [String: GroupUsage] = [:]
        for (place, group) in groups.enumerated() where atBoot[group.id] != .off {
            let running = atBoot[group.id] == .mixed ? 1 : group.services.count
            usage[group.id] = GroupUsage(running: running, bytes: UInt64(running * (17 + 9 * place)) << 20)
        }
        return Snapshot(groups: groups, now: now, atBoot: atBoot, usage: usage, canChange: state != .readonly)
    }

    func set(_ groups: [String], active: Bool) async throws {}
}
