// Model.swift: what the window shows, and the three things it can ask for: read, change, restart.
// SPDX-License-Identifier: MIT
import Observation
import SwiftUI

enum Preset: String, CaseIterable, Identifiable {
    case fast, full
    var id: String { rawValue }
    var active: Bool { self == .full }
}

/// What the window asks before it acts.
enum Question: Equatable {
    case care(group: String, active: Bool)
    case restart
}

/// One plain sentence, and the technical words.
struct Problem: Equatable {
    let sentence: String
    let details: String

    init(_ error: any Error) {
        switch error {
        case CompanionError.noCatalogue(let reason):
            sentence = Words.text("unreadable.catalogue")
            details = reason
        case CompanionError.noHelper:
            sentence = Words.text("error.helper")
            details = "org.darwin-pi5.companion: no answer"
        case CompanionError.notAllowed:
            sentence = Words.text("error.allowed")
            details = "org.darwin-pi5.companion: not allowed"
        case CompanionError.refused(let words):
            sentence = Words.text("error.refused")
            details = words
        case Restart.Refused.status(let status):
            sentence = Words.text("error.restart")
            details = "loginwindow: \(status)"
        default:
            sentence = Words.text("error.other")
            details = String(describing: error)
        }
    }

    /// The same for a reading that failed: it takes the whole window.
    init(reading error: any Error) {
        let problem = Problem(error)
        details = problem.details
        if case CompanionError.noCatalogue = error {
            sentence = problem.sentence
        } else {
            sentence = Words.text("unreadable.state")
        }
    }

    private init(sentence: String, details: String) {
        self.sentence = sentence
        self.details = details
    }
}

@MainActor @Observable
final class CompanionModel {
    private(set) var snapshot: Snapshot?
    private(set) var unreadable: Problem?
    var problem: Problem?
    var question: Question?

    /// The groups whose change is on its way, and what was asked for them.
    private var asked: [String: Bool] = [:]
    private let control: any ServiceControl
    /// A reading that a change has overtaken says what was: its number is old, and it is thrown away.
    private var turn = 0
    private var reading = false

    init(control: any ServiceControl) {
        self.control = control
    }

    // MARK: what the window shows

    /// The rows are there at once; their states come with the first reading.
    var faces: [Face] { snapshot.map { $0.groups.map(Face.of) } ?? Face.all }

    var readOnly: Bool { snapshot.map { !$0.canChange } ?? false }
    var locked: Bool { snapshot?.locked ?? false }
    var changing: Bool { !asked.isEmpty }
    var waiting: [String] { snapshot?.waiting ?? [] }

    /// nil: not read yet.
    func state(of id: String) -> GroupState? {
        if let active = asked[id] { return active ? .on : .off }
        // The switch shows what is being asked, and goes back if the answer is no.
        if case .care(id, let active) = question { return active ? .on : .off }
        return snapshot?.now[id]
    }

    func canChange(_ id: String) -> Bool { snapshot?.canChange == true && asked[id] == nil }

    private var resting: [String] { snapshot?.groups.filter { $0.kind == .rest }.map(\.id) ?? [] }

    /// The preset the present state matches; nil when it is a mixture.
    var preset: Preset? {
        let states = Set(resting.map { state(of: $0) })
        return states == [.off] ? .fast : states == [.on] ? .full : nil
    }

    var canApplyPreset: Bool {
        snapshot?.canChange == true && resting.allSatisfy { asked[$0] == nil }
    }

    /// A group that was partly on at the start cannot be put back: a group is told on or off, as a whole.
    var undoable: [String] {
        waiting.filter { snapshot?.atBoot[$0] == .on || snapshot?.atBoot[$0] == .off }
    }

    // MARK: what it asks for

    func read() async {
        guard !reading, !changing else { return }
        reading = true
        defer { reading = false }
        var mine: Int
        repeat {
            mine = turn
            do {
                let fresh = try await control.read()
                guard mine == turn else { continue }
                snapshot = fresh
                unreadable = nil
            } catch {
                guard mine == turn else { continue }
                unreadable = Problem(reading: error)
            }
        } while mine != turn && !changing
    }

    /// A click on a switch.
    func flip(_ face: Face, to active: Bool) {
        if face.kind == .rest {
            change([face.id: active])
        } else {
            question = .care(group: face.id, active: active)
        }
    }

    func apply(_ preset: Preset) {
        let differing = resting.filter { state(of: $0) != (preset.active ? .on : .off) }
        change(Dictionary(uniqueKeysWithValues: differing.map { ($0, preset.active) }))
    }

    func undo() {
        change(Dictionary(uniqueKeysWithValues: undoable.map { ($0, snapshot?.atBoot[$0] == .on) }))
    }

    /// The answer was yes.
    func confirm(_ question: Question) {
        self.question = nil
        switch question {
        case .care(let group, let active):
            change([group: active])
        case .restart:
            Task {
                do { try await Restart.ask() } catch { problem = Problem(error) }
            }
        }
    }

    private func change(_ wanted: [String: Bool]) {
        guard !wanted.isEmpty, wanted.keys.allSatisfy(canChange) else { return }
        turn += 1
        asked.merge(wanted) { $1 }
        Task {
            do {
                for active in [false, true] {
                    let groups = snapshot?.groups.map(\.id).filter { wanted[$0] == active } ?? []
                    if groups.isEmpty { continue }
                    try await control.set(groups, active: active)
                    for id in groups { snapshot?.now[id] = active ? .on : .off }
                }
            } catch {
                problem = Problem(error)
            }
            for id in wanted.keys { asked[id] = nil }
            // The last word is launchd's.
            await read()
        }
    }
}
