// States.swift: pure computations for group states, process usage and the boot note.
// SPDX-License-Identifier: MIT
import Darwin
import Foundation

public func groupState(
    _ group: ServiceGroup,
    systemDisabled: Set<String>,
    userDisabled: Set<String>
) -> GroupState {
    var disabledCount = 0
    for service in group.services {
        let disabled = service.domain == .system ? systemDisabled : userDisabled
        if disabled.contains(service.label) {
            disabledCount += 1
        }
    }
    if disabledCount == 0 { return .on }
    if disabledCount == group.services.count { return .off }
    return .mixed
}

public func groupStates(
    groups: [ServiceGroup],
    systemDisabled: Set<String>,
    userDisabled: Set<String>
) -> [String: GroupState] {
    var states: [String: GroupState] = [:]
    states.reserveCapacity(groups.count)
    for group in groups {
        states[group.id] = groupState(
            group, systemDisabled: systemDisabled, userDisabled: userDisabled
        )
    }
    return states
}

public func groupUsage(
    groups: [ServiceGroup],
    systemPids: [String: Int32],
    userPids: [String: Int32],
    residentBytes: [Int32: UInt64]
) -> [String: GroupUsage] {
    var usage: [String: GroupUsage] = [:]
    usage.reserveCapacity(groups.count)
    for group in groups {
        var running = 0
        var totalBytes: UInt64 = 0
        var countedPids: Set<Int32> = []
        for service in group.services {
            let pids = service.domain == .system ? systemPids : userPids
            guard let pid = pids[service.label], pid > 0 else { continue }
            running += 1
            if countedPids.insert(pid).inserted {
                totalBytes &+= residentBytes[pid] ?? 0
            }
        }
        usage[group.id] = GroupUsage(running: running, bytes: totalBytes)
    }
    return usage
}

public func parsePsRss(_ output: String) -> [Int32: UInt64] {
    var result: [Int32: UInt64] = [:]
    for rawLine in output.split(separator: "\n") {
        let tokens = rawLine.split(whereSeparator: { $0 == " " || $0 == "\t" })
        guard tokens.count >= 2,
              let pid = Int32(tokens[0]), pid > 0,
              let rssKiB = UInt64(tokens[1])
        else { continue }
        result[pid] = rssKiB &* 1024
    }
    return result
}

public struct BootNote: Equatable, Codable, Sendable {
    public struct UserRecord: Equatable, Codable, Sendable {
        public var system: [String]
        public var user: [String]

        public init(system: [String], user: [String]) {
            self.system = system.sorted()
            self.user = user.sorted()
        }
    }

    /// `kern.bootsessionuuid`. Not the time of the start: that moves when the clock is set, which a Pi
    /// without a battery does at every start, minutes after the note was made.
    public var session: String
    public var users: [String: UserRecord]

    public init(session: String, users: [String: UserRecord] = [:]) {
        self.session = session
        self.users = users
    }

    public func isFromCurrentBoot(session: String = BootNote.currentSession()) -> Bool {
        !session.isEmpty && self.session == session
    }

    public func encode() throws -> Data {
        let encoder = PropertyListEncoder()
        encoder.outputFormat = .xml
        return try encoder.encode(self)
    }

    public static func decode(_ data: Data) throws -> BootNote {
        let decoder = PropertyListDecoder()
        return try decoder.decode(BootNote.self, from: data)
    }

    public static func currentSession() -> String {
        var size = 0
        guard Darwin.sysctlbyname("kern.bootsessionuuid", nil, &size, nil, 0) == 0, size > 1 else {
            return ""
        }
        var text = [CChar](repeating: 0, count: size)
        guard Darwin.sysctlbyname("kern.bootsessionuuid", &text, &size, nil, 0) == 0 else { return "" }
        return String(cString: text)
    }
}
