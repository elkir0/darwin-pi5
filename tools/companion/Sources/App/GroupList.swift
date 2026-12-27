// GroupList.swift: the list of the groups, a row each, and what the button "i" tells of one.
// SPDX-License-Identifier: MIT
import SwiftUI

struct GroupList: View {
    let model: CompanionModel

    var body: some View {
        Form {
            section("section.services") { $0.kind == .rest }
            section("section.care") { $0.kind != .rest }
        }
        .formStyle(.grouped)
        .scrollContentBackground(.hidden)
    }

    private func section(_ title: String, _ belongs: (Face) -> Bool) -> some View {
        Section(Words.text(title)) {
            ForEach(model.faces.filter(belongs)) { GroupRow(model: model, face: $0) }
        }
    }
}

struct GroupRow: View {
    let model: CompanionModel
    let face: Face
    @State private var telling = false

    var body: some View {
        HStack(spacing: 10) {
            Image(systemName: face.symbol)
                .font(.system(size: 14, weight: .medium))
                .foregroundStyle(.white)
                .frame(width: 28, height: 28)
                .background(face.colour.gradient, in: RoundedRectangle(cornerRadius: 7, style: .continuous))
                .accessibilityHidden(true)
            VStack(alignment: .leading, spacing: 2) {
                HStack(spacing: 6) {
                    Text(face.name)
                    if model.waiting.contains(face.id) { RestartBadge() }
                }
                if let line = face.line {
                    Text(line).font(.subheadline).foregroundStyle(.secondary)
                }
                if let caption {
                    Text(caption).font(.caption).foregroundStyle(.secondary).monospacedDigit()
                }
            }
            .fixedSize(horizontal: false, vertical: true)
            Spacer(minLength: 8)
            Button(action: tell) {
                Image(systemName: "info.circle").font(.system(size: 15))
            }
            .buttonStyle(.borderless)
            .reachable(tell)
            .accessibilityLabel(Words.text("info.button", face.name))
            .popover(isPresented: $telling, arrowEdge: .trailing) {
                GroupInformation(face: face, services: services)
            }
            Toggle(face.name, isOn: Binding(get: { state != .off }, set: { model.flip(face, to: $0) }))
                .toggleStyle(.switch)
                .labelsHidden()
                .reachable { model.flip(face, to: state == .off) }
                .accessibilityHint(face.line ?? "")
                .disabled(!model.canChange(face.id))
                .opacity(state == nil ? 0 : 1) // not read yet: neither on nor off
        }
        .padding(.vertical, 2)
    }

    private var state: GroupState? { model.state(of: face.id) }

    private func tell() { telling = true }

    private var services: [Service] {
        model.snapshot?.groups.first { $0.id == face.id }?.services ?? []
    }

    /// What runs at this moment, whatever the switch says of the next start.
    private var caption: String? {
        var parts: [String] = []
        if state == .mixed { parts.append(Words.text("usage.partly")) }
        if let usage = model.snapshot?.usage[face.id], usage.running > 0 {
            parts.append(Words.text("usage.running", usage.running, Words.memory(usage.bytes)))
        }
        return parts.isEmpty ? nil : parts.joined(separator: " · ")
    }
}

private struct RestartBadge: View {
    @Environment(\.colorScheme) private var scheme

    /// macOS's orange is too pale for words on a light ground.
    private var ink: Color { scheme == .dark ? .orange : Color(red: 0.68, green: 0.33, blue: 0) }

    var body: some View {
        Text(Words.text("badge.restart"))
            .font(.caption.weight(.medium))
            .foregroundStyle(ink)
            .padding(.horizontal, 7)
            .padding(.vertical, 1)
            .background(Color.orange.opacity(0.16), in: Capsule())
            .lineLimit(1)
            .fixedSize()
    }
}

struct GroupInformation: View {
    let face: Face
    let services: [Service]

    var body: some View {
        VStack(alignment: .leading, spacing: 12) {
            Text(face.name).font(.headline)
            if let stops = face.stops { part("info.stops", stops) }
            if let needs = face.needs { part("info.needs", needs) }
            if !services.isEmpty {
                VStack(alignment: .leading, spacing: 3) {
                    heading("info.services")
                    Text(services.map(\.label).joined(separator: "\n"))
                        .font(.system(size: 10, design: .monospaced))
                        .textSelection(.enabled)
                }
            }
        }
        .fixedSize(horizontal: false, vertical: true)
        .frame(width: 340, alignment: .leading)
        .padding(16)
    }

    private func part(_ title: String, _ words: String) -> some View {
        VStack(alignment: .leading, spacing: 3) {
            heading(title)
            Text(words)
        }
    }

    private func heading(_ title: String) -> some View {
        Text(Words.text(title)).font(.subheadline.weight(.semibold)).foregroundStyle(.secondary)
    }
}
