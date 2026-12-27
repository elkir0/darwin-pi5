// CompanionView.swift: the window: a strip when nothing can be changed, two cards, the list, the bar.
// SPDX-License-Identifier: MIT
import SwiftUI

struct CompanionView: View {
    @Bindable var model: CompanionModel

    var body: some View {
        VStack(spacing: 0) {
            if let unreadable = model.unreadable {
                UnreadableView(problem: unreadable)
            } else {
                if model.readOnly { ReadOnlyStrip(locked: model.locked) }
                PresetCards(model: model)
                GroupList(model: model)
                if !model.waiting.isEmpty { WaitingBar(model: model) }
            }
        }
        .frame(width: Layout.width)
        .frame(minHeight: Layout.leastHeight, maxHeight: .infinity)
        .background(Color(nsColor: .windowBackgroundColor))
        .environment(\.locale, Words.locale)
        .alert(
            title(of: model.question), isPresented: isAsking, presenting: model.question
        ) { question in
            Button(button(of: question)) { model.confirm(question) }
            Button(Words.text("button.cancel"), role: .cancel) {}
        } message: { question in
            Text(message(of: question))
        }
        // On a view of its own: two alerts on one view hide each other.
        .background {
            Color.clear.alert(
                model.problem?.sentence ?? "", isPresented: hasProblem, presenting: model.problem
            ) { _ in
                Button(Words.text("button.ok")) {}
            } message: { problem in
                Text(Words.text("error.details", problem.details))
            }
        }
    }

    private var isAsking: Binding<Bool> {
        Binding(get: { model.question != nil }, set: { if !$0 { model.question = nil } })
    }

    private var hasProblem: Binding<Bool> {
        Binding(get: { model.problem != nil }, set: { if !$0 { model.problem = nil } })
    }

    private func face(_ id: String) -> Face? { model.faces.first { $0.id == id } }

    private func title(of question: Question?) -> String {
        switch question {
        case .care(let id, let active):
            Words.text(active ? "care.on.title" : "care.off.title", face(id)?.name ?? id)
        case .restart: Words.text("restart.title")
        case nil: ""
        }
    }

    private func message(of question: Question) -> String {
        switch question {
        case .care(let id, let active): face(id)?.consequence(active: active) ?? ""
        case .restart: Words.text("restart.message")
        }
    }

    private func button(of question: Question) -> String {
        switch question {
        case .care(_, let active): Words.text(active ? "care.on.button" : "care.off.button")
        case .restart: Words.text("restart.button")
        }
    }
}

// MARK: at the top

private struct ReadOnlyStrip: View {
    let locked: Bool

    var body: some View {
        Label {
            Text(Words.text(locked ? "strip.locked" : "strip.readonly"))
                .fixedSize(horizontal: false, vertical: true)
        } icon: {
            Image(systemName: "exclamationmark.triangle.fill").foregroundStyle(.orange)
        }
        .font(.callout)
        .frame(maxWidth: .infinity, alignment: .leading)
        .padding(.horizontal, Layout.margin)
        .padding(.vertical, 10)
        .background(Color.yellow.opacity(0.22))
        .accessibilityElement(children: .combine)
    }
}

private struct PresetCards: View {
    let model: CompanionModel

    var body: some View {
        HStack(spacing: 12) {
            ForEach(Preset.allCases) { preset in
                PresetCard(preset: preset, chosen: model.preset == preset) { model.apply(preset) }
            }
        }
        .fixedSize(horizontal: false, vertical: true) // the two of one height
        .disabled(!model.canApplyPreset)
        .padding(.horizontal, Layout.margin)
        .padding(.top, 16)
        .padding(.bottom, 4)
    }
}

private struct PresetCard: View {
    let preset: Preset
    let chosen: Bool
    let action: () -> Void

    private let shape = RoundedRectangle(cornerRadius: 12, style: .continuous)

    var body: some View {
        Button(action: action) {
            HStack(alignment: .top, spacing: 12) {
                Image(systemName: preset == .fast ? "hare.fill" : "macwindow")
                    .font(.system(size: 24))
                    .foregroundStyle(chosen ? Color.accentColor : Color.secondary)
                    .frame(width: 34)
                VStack(alignment: .leading, spacing: 3) {
                    HStack {
                        Text(Words.text("preset.\(preset.rawValue).name")).font(.headline)
                        Spacer(minLength: 0)
                        Image(systemName: "checkmark.circle.fill")
                            .foregroundStyle(Color.accentColor)
                            .opacity(chosen ? 1 : 0)
                    }
                    Text(Words.text("preset.\(preset.rawValue).line"))
                        .font(.subheadline)
                        .foregroundStyle(.secondary)
                        .fixedSize(horizontal: false, vertical: true)
                }
            }
            .multilineTextAlignment(.leading)
            .padding(14)
            .frame(maxWidth: .infinity, maxHeight: .infinity, alignment: .topLeading)
            .background(chosen ? Color.accentColor.opacity(0.12) : Color.primary.opacity(0.04), in: shape)
            .overlay {
                shape.strokeBorder(
                    chosen ? Color.accentColor : Color.primary.opacity(0.12), lineWidth: chosen ? 2 : 1
                )
            }
            .contentShape(shape)
            .contentShape(.focusEffect, shape)
        }
        .buttonStyle(.plain)
        .reachable(action)
        .accessibilityLabel(Words.text("preset.\(preset.rawValue).name"))
        .accessibilityHint(Words.text("preset.\(preset.rawValue).line"))
        .accessibilityAddTraits(chosen ? .isSelected : [])
    }
}

// MARK: at the bottom

private struct WaitingBar: View {
    let model: CompanionModel

    var body: some View {
        VStack(spacing: 0) {
            Divider()
            HStack(spacing: 10) {
                Image(systemName: "arrow.clockwise.circle.fill")
                    .font(.system(size: 18))
                    .foregroundStyle(.orange)
                    .accessibilityHidden(true)
                Text(sentence).fixedSize(horizontal: false, vertical: true)
                Spacer(minLength: 8)
                Button(Words.text("bar.undo"), action: model.undo)
                    .reachable(model.undo)
                    .disabled(model.undoable.isEmpty || model.readOnly)
                    .help(Words.text(model.undoable.isEmpty ? "bar.undo.none" : "bar.undo.help"))
                Button(Words.text("bar.restart"), action: restart)
                    .buttonStyle(.borderedProminent)
                    .reachable(restart)
            }
            .controlSize(.large)
            .disabled(model.changing)
            .padding(.horizontal, Layout.margin)
            .padding(.vertical, 12)
        }
    }

    private func restart() { model.question = .restart }

    private var sentence: String {
        let count = model.waiting.count
        return count == 1 ? Words.text("bar.waiting.one") : Words.text("bar.waiting.many", count)
    }
}

// MARK: alone in the window

private struct UnreadableView: View {
    let problem: Problem

    var body: some View {
        VStack(spacing: 8) {
            Text(problem.sentence).font(.title3)
            Text(problem.details)
                .font(.caption)
                .foregroundStyle(.secondary)
                .textSelection(.enabled)
        }
        .multilineTextAlignment(.center)
        .padding(40)
        .frame(maxWidth: .infinity, maxHeight: .infinity)
    }
}
