// companion_host.swift: host-side unit tests for Pi Companion's Core module.
// SPDX-License-Identifier: MIT
import Darwin
import Foundation

private struct TestFailure: Error, CustomStringConvertible {
    let description: String
}

private func check(_ condition: Bool, _ message: String, line: Int = #line) throws {
    if !condition {
        throw TestFailure(description: "line \(line): \(message)")
    }
}

private func expectNoCatalogue(_ text: String, _ label: String, line: Int = #line) throws {
    do {
        _ = try Catalogue.parse(text)
        throw TestFailure(description: "line \(line): expected noCatalogue for \(label)")
    } catch CompanionError.noCatalogue {
        return
    }
}

private let sampleCatalogue = """
# comment line

siri\trest\tsystem\tcom.apple.modelcatalogd
siri\trest\tuser\tcom.apple.assistantd
photos\trest\tuser\tcom.apple.mediaanalysisd
photos\trest\tuser\tcom.apple.photoanalysisd
photos\trest\tuser\tcom.apple.visualintelligenced
protected\tquiet\tsystem\tcom.apple.fairplayd
spotlight\tkeep\tuser\tcom.apple.campo
"""

private func testCatalogueParser(repoCataloguePath: String?) throws {
    let groups = try Catalogue.parse(sampleCatalogue)
    try check(groups.map(\.id) == ["siri", "photos", "protected", "spotlight"], "group order")
    try check(groups[0].kind == .rest && groups[0].services.count == 2, "siri group")
    try check(groups[1].services.count == 3, "photos group")
    try check(groups[2].kind == .quiet, "protected kind")
    try check(groups[3].kind == .keep, "spotlight kind")

    // Refusals
    try expectNoCatalogue("siri\trest\tsystem\n", "3 fields")
    try expectNoCatalogue("siri\trest\tsystem\tcom.apple.a\textra\n", "5 fields")
    try expectNoCatalogue("siri\tother\tsystem\tcom.apple.a\n", "unknown kind")
    try expectNoCatalogue("siri\trest\tagent\tcom.apple.a\n", "unknown domain")
    try expectNoCatalogue("siri\trest\tsystem\torg.example.a\n", "non-apple label")
    try expectNoCatalogue("siri\trest\tsystem\tcom.apple.bad/label\n", "slash in label")
    try expectNoCatalogue("siri\trest\tsystem\tcom.apple.bad label\n", "space in label")
    try expectNoCatalogue("siri\trest\tsystem\tcom.apple.\n", "empty suffix in label")
    try expectNoCatalogue("Siri\trest\tsystem\tcom.apple.a\n", "uppercase group id")
    try expectNoCatalogue("siri1\trest\tsystem\tcom.apple.a\n", "digit in group id")
    try expectNoCatalogue("siri-a\trest\tsystem\tcom.apple.a\n", "dash in group id")
    try expectNoCatalogue(
        "siri\trest\tsystem\tcom.apple.a\nsiri\tkeep\tsystem\tcom.apple.b\n",
        "two kinds in one group"
    )
    try expectNoCatalogue(
        "siri\trest\tsystem\tcom.apple.a\nphotos\trest\tuser\tcom.apple.a\n",
        "duplicate label"
    )
    try expectNoCatalogue("# only comments\n   \n", "empty catalogue")

    // Load security checks (non-root temp dir/file and symlink refused under requireRoot)
    let tmp = FileManager.default.temporaryDirectory
        .appendingPathComponent("companion-cat-\(UUID().uuidString)")
    try FileManager.default.createDirectory(at: tmp, withIntermediateDirectories: true)
    defer { try? FileManager.default.removeItem(at: tmp) }

    let file = tmp.appendingPathComponent("services.tsv")
    try sampleCatalogue.write(to: file, atomically: true, encoding: .utf8)
    let loaded = try Catalogue.load(path: file.path, requireRoot: false)
    try check(loaded.count == 4, "load without requireRoot")

    if geteuid() != 0 {
        do {
            _ = try Catalogue.load(path: file.path, requireRoot: true)
            throw TestFailure(description: "requireRoot must refuse non-root catalogue")
        } catch CompanionError.noCatalogue {}
    }

    let link = tmp.appendingPathComponent("link.tsv")
    try FileManager.default.createSymbolicLink(at: link, withDestinationURL: file)
    do {
        _ = try Catalogue.load(path: link.path, requireRoot: true)
        throw TestFailure(description: "requireRoot must refuse symlink")
    } catch CompanionError.noCatalogue {}

    if let repoCataloguePath {
        let real = try Catalogue.load(path: repoCataloguePath, requireRoot: false)
        try check(real.count == 11, "repo services.tsv has 11 groups, got \(real.count)")
    }
}

private func testLaunchctlParsers() throws {
    let disabledSample = """
    \tdisabled services = {
    \t\t"com.docker.helper" => enabled
    \t\t"com.apple.gamed" => disabled
    \t\t"com.apple.passd" => true
    \t\t"com.apple.apsd" => false
    \t}
    """
    let runningSample = """
    \tservices = {
    \t\t    1731      - \tcom.apple.CoreSimulator.SimulatorTrampoline
    \t\t       0   (pe) \tcom.apple.mdworker.sizing
    \t\t    1446      0 \tcom.apple.trustd.agent
    \t\t       -      0 \tcom.apple.neverstarted
    \t}
    """

    let launchctl = Launchctl { args in
        if args == ["print-disabled", "user/501"] {
            return (0, disabledSample, "")
        }
        if args == ["print", "user/501"] {
            return (0, runningSample, "")
        }
        if args == ["disable", "system/com.apple.fail"] {
            return (1, "", "first failure line\nsecond line\n")
        }
        return (0, "", "")
    }

    let off = try launchctl.disabled(domain: "user/501")
    try check(off == ["com.apple.gamed", "com.apple.passd"], "disabled set mismatch: \(off)")

    let pids = try launchctl.running(target: "user/501")
    try check(
        pids == [
            "com.apple.CoreSimulator.SimulatorTrampoline": 1731,
            "com.apple.trustd.agent": 1446,
        ],
        "running pids mismatch: \(pids)"
    )

    try launchctl.setEnabled(true, target: "system", label: "com.apple.apsd")
    do {
        try launchctl.setEnabled(false, target: "system", label: "com.apple.fail")
        throw TestFailure(description: "expected refused error")
    } catch let error as CompanionError {
        try check(error == .refused("first failure line"), "unexpected error: \(error)")
    }
}

private func testStatesAndBootNote() throws {
    let groups = try Catalogue.parse(sampleCatalogue)
    let states = groupStates(
        groups: groups,
        systemDisabled: ["com.apple.modelcatalogd", "com.apple.fairplayd"],
        userDisabled: [
            "com.apple.mediaanalysisd",
            "com.apple.photoanalysisd",
            "com.apple.visualintelligenced",
        ]
    )
    try check(states["siri"] == .mixed, "siri should be mixed")
    try check(states["photos"] == .off, "photos should be off")
    try check(states["protected"] == .off, "protected should be off")
    try check(states["spotlight"] == .on, "spotlight should be on")

    let rss = parsePsRss("  100   2048\n  200   512\n")
    try check(rss == [100: 2_097_152, 200: 524_288], "ps rss parsing: \(rss)")

    let usage = groupUsage(
        groups: groups,
        systemPids: ["com.apple.modelcatalogd": 100],
        userPids: ["com.apple.assistantd": 200],
        residentBytes: rss
    )
    try check(usage["siri"] == GroupUsage(running: 2, bytes: 2_621_440), "siri usage")
    try check(usage["photos"] == GroupUsage(running: 0, bytes: 0), "photos usage")

    let note = BootNote(
        session: "A",
        users: [
            "501": BootNote.UserRecord(
                system: ["com.apple.apsd"],
                user: ["com.apple.gamed", "com.apple.passd"]
            )
        ]
    )
    let encoded = try note.encode()
    let decoded = try BootNote.decode(encoded)
    try check(decoded == note, "boot note round-trip")
    try check(decoded.isFromCurrentBoot(session: "A"), "same boot")
    try check(!decoded.isFromCurrentBoot(session: "B"), "different boot")
    try check(!BootNote(session: "").isFromCurrentBoot(session: ""), "a kernel without the identifier: never the same boot")
    try check(!BootNote.currentSession().isEmpty, "this kernel names its boot")
}

private func testErrorWireStrings() throws {
    let cases: [CompanionError] = [
        .noCatalogue("missing file: /usr/local/libexec/dtv/services.tsv"),
        .noCatalogue(""),
        .noHelper,
        .notAllowed,
        .refused("launchctl refused: permission denied"),
        .refused(""),
    ]
    for error in cases {
        let decoded = CompanionError.fromWire(error.wireString)
        try check(decoded == error, "wire round-trip failed for \(error) -> \(error.wireString)")
    }
    try check(CompanionError.fromWire("raw message") == .refused("raw message"), "fallback wire")
}

private final class FakeLaunchdBox: @unchecked Sendable {
    var calls: [[String]] = []
    var systemDisabled: Set<String> = []
    var userDisabled: [String: Set<String>] = [:]
    var failOnDisableCall = 0
    var disableCount = 0
    var notePathToVerifyOnFirstChange: String?
    var noteExistedBeforeFirstChange = false
    var noteModeBeforeFirstChange: mode_t = 0

    func run(_ args: [String]) -> (status: Int32, out: String, err: String) {
        calls.append(args)
        if args.count == 2 && args[0] == "print-disabled" {
            let set = args[1] == "system" ? systemDisabled : (userDisabled[args[1]] ?? [])
            var lines = ["disabled services = {"]
            for label in set.sorted() {
                lines.append("\t\"\(label)\" => disabled")
            }
            lines.append("}")
            return (0, lines.joined(separator: "\n") + "\n", "")
        }
        if args.count == 2 && (args[0] == "disable" || args[0] == "enable") {
            let verb = args[0]
            let targetAndLabel = args[1]
            if let slash = targetAndLabel.lastIndex(of: "/") {
                let target = String(targetAndLabel[..<slash])
                let label = String(targetAndLabel[targetAndLabel.index(after: slash)...])
                if verb == "disable" {
                    disableCount += 1
                    if disableCount == 1, let notePath = notePathToVerifyOnFirstChange {
                        var info = stat()
                        if Darwin.lstat(notePath, &info) == 0 {
                            noteExistedBeforeFirstChange = true
                            noteModeBeforeFirstChange = info.st_mode & 0o777
                        }
                    }
                    if failOnDisableCall > 0 && disableCount == failOnDisableCall {
                        return (1, "", "third service refused\nignored second line")
                    }
                    if target == "system" {
                        systemDisabled.insert(label)
                    } else {
                        userDisabled[target, default: []].insert(label)
                    }
                } else {
                    if target == "system" {
                        systemDisabled.remove(label)
                    } else {
                        userDisabled[target, default: []].remove(label)
                    }
                }
            }
            return (0, "", "")
        }
        return (1, "", "unexpected arguments: \(args)")
    }
}

private final class ClockBox: @unchecked Sendable {
    var value: String
    init(_ value: String) { self.value = value }
}

private func testHelperCore() throws {
    let tmp = FileManager.default.temporaryDirectory
        .appendingPathComponent("companion-helper-\(UUID().uuidString)")
    try FileManager.default.createDirectory(at: tmp, withIntermediateDirectories: true)
    defer { try? FileManager.default.removeItem(at: tmp) }

    let cataloguePath = tmp.appendingPathComponent("services.tsv").path
    let notePath = tmp.appendingPathComponent("bootnote.plist").path
    try sampleCatalogue.write(toFile: cataloguePath, atomically: true, encoding: .utf8)

    let groupsLookup: GroupLookup = { uid in
        switch uid {
        case 501, 502: return [20, 80]
        case 503: return [20]
        case 499: return [80]
        default: return nil
        }
    }

    // 1. Non-admin and uid < 500 refused through injected lookup
    let fakeAuth = FakeLaunchdBox()
    let clock = ClockBox("A")
    let coreAuth = HelperCore(
        launchctl: Launchctl { fakeAuth.run($0) },
        cataloguePath: cataloguePath,
        requireRootCatalogue: false,
        bootNotePath: notePath,
        session: { clock.value },
        groupsForUid: groupsLookup
    )
    try check(coreAuth.isAllowed(uid: 501), "uid 501 admin allowed")
    try check(!coreAuth.isAllowed(uid: 503), "uid 503 non-admin refused")
    try check(!coreAuth.isAllowed(uid: 499), "uid < 500 refused even with gid 80")
    try check(!coreAuth.isAllowed(uid: 999), "unknown uid refused")

    do {
        try coreAuth.set(groups: ["photos"], active: false, uid: 503)
        throw TestFailure(description: "non-admin set must be refused")
    } catch CompanionError.notAllowed {}
    try check(fakeAuth.calls.isEmpty, "non-admin refusal must not call launchctl")

    // 2. Unknown group refused and nothing called
    do {
        try coreAuth.set(groups: ["photos", "nonexistent"], active: false, uid: 501)
        throw TestFailure(description: "unknown group must be refused")
    } catch CompanionError.notAllowed {}
    try check(fakeAuth.calls.isEmpty, "unknown group refusal must not call launchctl")

    // 3. Rollback after failure at the third service
    let fakeRollback = FakeLaunchdBox()
    fakeRollback.failOnDisableCall = 3
    fakeRollback.notePathToVerifyOnFirstChange = notePath
    let coreRollback = HelperCore(
        launchctl: Launchctl { fakeRollback.run($0) },
        cataloguePath: cataloguePath,
        requireRootCatalogue: false,
        bootNotePath: notePath,
        session: { clock.value },
        groupsForUid: groupsLookup
    )
    do {
        try coreRollback.set(groups: ["photos"], active: false, uid: 501)
        throw TestFailure(description: "third service failure must throw")
    } catch let error as CompanionError {
        try check(error == .refused("third service refused"), "unexpected error: \(error)")
    }
    try check(fakeRollback.noteExistedBeforeFirstChange, "boot note written before first change")
    try check(
        fakeRollback.noteModeBeforeFirstChange == 0o644,
        "boot note mode should be 0644, got \(String(fakeRollback.noteModeBeforeFirstChange, radix: 8))"
    )
    let mutationCalls = fakeRollback.calls.filter { $0.first == "enable" || $0.first == "disable" }
    try check(
        mutationCalls == [
            ["disable", "user/501/com.apple.mediaanalysisd"],
            ["disable", "user/501/com.apple.photoanalysisd"],
            ["disable", "user/501/com.apple.visualintelligenced"],
            ["enable", "user/501/com.apple.photoanalysisd"],
            ["enable", "user/501/com.apple.mediaanalysisd"],
        ],
        "rollback sequence mismatch: \(mutationCalls)"
    )
    try check(fakeRollback.userDisabled["user/501", default: []].isEmpty, "state put back")

    // 4. Boot note kept until another boot time
    let noteBefore = try BootNote.decode(Data(contentsOf: URL(fileURLWithPath: notePath)))
    try check(noteBefore.session == "A", "initial session")
    try check(noteBefore.users["501"]?.user == [], "initial user 501 disabled empty")

    fakeRollback.failOnDisableCall = 0
    try coreRollback.set(groups: ["photos"], active: false, uid: 501)
    let noteAfterSameBoot = try BootNote.decode(Data(contentsOf: URL(fileURLWithPath: notePath)))
    try check(noteAfterSameBoot == noteBefore, "boot note must stay unchanged during same boot")

    // Second user added on same boot without losing uid 501
    fakeRollback.userDisabled["user/502"] = ["com.apple.campo"]
    _ = try coreRollback.ensureBootNote(uid: 502)
    let noteWithTwoUsers = try BootNote.decode(Data(contentsOf: URL(fileURLWithPath: notePath)))
    try check(noteWithTwoUsers.users["501"] == noteBefore.users["501"], "uid 501 preserved")
    try check(noteWithTwoUsers.users["502"]?.user == ["com.apple.campo"], "uid 502 added")

    // New boot time replaces the boot note with current launchd state
    clock.value = "B"
    _ = try coreRollback.ensureBootNote(uid: 501)
    let noteNewBoot = try BootNote.decode(Data(contentsOf: URL(fileURLWithPath: notePath)))
    try check(noteNewBoot.session == "B", "new session recorded")
    try check(
        noteNewBoot.users["501"]?.user.count == 3,
        "new boot captures current disabled photos: \(String(describing: noteNewBoot.users["501"]))"
    )
    try check(noteNewBoot.users["502"] == nil, "stale user dropped on new boot")
}

private func testDemoControl() async throws {
    let demo = try DemoControl(
        catalogue: sampleCatalogue,
        usage: ["spotlight": GroupUsage(running: 1, bytes: 4_096)]
    )
    let initial = try await demo.read()
    try check(initial.canChange, "demo canChange true")
    try check(initial.now["photos"] == .off, "rest group initially off")
    try check(initial.now["protected"] == .off, "quiet group initially off")
    try check(initial.now["spotlight"] == .on, "keep group initially on")
    try check(initial.waiting.isEmpty, "nothing waiting initially")
    try check(initial.usage["spotlight"] == GroupUsage(running: 1, bytes: 4_096), "usage passed")

    try await demo.set(["photos"], active: true)
    let afterWake = try await demo.read()
    try check(afterWake.now["photos"] == .on, "photos turned on")
    try check(afterWake.atBoot["photos"] == .off, "atBoot unchanged")
    try check(afterWake.waiting == ["photos"], "photos waiting for restart")

    try await demo.set(["photos"], active: false)
    let afterRevert = try await demo.read()
    try check(afterRevert.waiting.isEmpty, "waiting cleared after revert")

    do {
        try await demo.set(["unknown"], active: true)
        throw TestFailure(description: "unknown group must fail in DemoControl")
    } catch CompanionError.notAllowed {}

    let readOnly = try DemoControl(catalogue: sampleCatalogue, canChange: false)
    do {
        try await readOnly.set(["photos"], active: true)
        throw TestFailure(description: "read-only DemoControl must throw noHelper")
    } catch CompanionError.noHelper {}
}

@main
struct CompanionHostTests {
    static func main() async {
        let repoCatalogue = CommandLine.arguments.count > 1 ? CommandLine.arguments[1] : nil
        do {
            try testCatalogueParser(repoCataloguePath: repoCatalogue)
            try testLaunchctlParsers()
            try testStatesAndBootNote()
            try testErrorWireStrings()
            try testHelperCore()
            try await testDemoControl()
            print("companion_host: all tests passed")
        } catch {
            fputs("companion_host: FAILED: \(error)\n", stderr)
            Darwin.exit(1)
        }
    }
}
