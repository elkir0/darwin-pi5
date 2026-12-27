// Look.swift: the sizes of the window, and the face of each group: its symbol, its colour, its words.
// SPDX-License-Identifier: MIT
import SwiftUI

enum Layout {
    static let width: CGFloat = 620
    static let height: CGFloat = 720
    static let leastHeight: CGFloat = 520
    static let margin: CGFloat = 20 // the one of macOS's grouped form
}

/// What the window knows of a group by itself: enough to show its row before launchd has answered.
struct Face: Identifiable {
    let id: String
    let kind: GroupKind
    let symbol: String
    let colour: Color

    /// In the order of services.tsv (tests/test_companion_ui.py compares the two).
    static let all: [Face] = [
        Face(id: "siri", kind: .rest, symbol: "waveform", colour: .purple),
        Face(id: "suggestions", kind: .rest, symbol: "lightbulb.fill", colour: .yellow),
        Face(id: "photos", kind: .rest, symbol: "photo.fill", colour: .pink),
        Face(id: "messages", kind: .rest, symbol: "message.fill", colour: .green),
        Face(id: "findmy", kind: .rest, symbol: "location.fill", colour: .teal),
        Face(id: "wallet", kind: .rest, symbol: "creditcard.fill", colour: .brown),
        Face(id: "games", kind: .rest, symbol: "gamecontroller.fill", colour: .indigo),
        Face(id: "advertising", kind: .rest, symbol: "megaphone.fill", colour: .red),
        Face(id: "home", kind: .rest, symbol: "house.fill", colour: .orange),
        Face(id: "protected", kind: .quiet, symbol: "lock.fill", colour: .gray),
        Face(id: "spotlight", kind: .keep, symbol: "magnifyingglass", colour: .blue),
    ]

    /// A group that services.tsv has and this window does not know is shown all the same, by its name there.
    static func of(_ group: ServiceGroup) -> Face {
        all.first { $0.id == group.id }
            ?? Face(id: group.id, kind: group.kind, symbol: "gearshape.fill", colour: .gray)
    }

    var name: String { Words.known("group.\(id).name") ?? id }
    var line: String? { Words.known("group.\(id).line") }
    var stops: String? { Words.known("group.\(id).stops") }
    var needs: String? { Words.known("group.\(id).needs") }

    /// What a change of a group "With care" brings, in one sentence.
    func consequence(active: Bool) -> String {
        (active ? Words.known("group.\(id).on") : Words.known("group.\(id).off")) ?? ""
    }
}

/// Tab goes to every control. macOS does it by itself when "Keyboard navigation" is on in System Settings; it
/// is off on a new system, and Tab would then find nothing in this window.
private struct Reachable: ViewModifier {
    let action: () -> Void
    @Environment(\.isEnabled) private var isEnabled

    func body(content: Content) -> some View {
        if NSApplication.shared.isFullKeyboardAccessEnabled {
            content
        } else {
            content.focusable(isEnabled).onKeyPress(keys: [.space, .return], phases: .down) { _ in
                action()
                return .handled
            }
        }
    }
}

extension View {
    /// `action`: what the control does, for the space bar and Return.
    func reachable(_ action: @escaping () -> Void) -> some View { modifier(Reachable(action: action)) }
}
