// Contract.swift: what the window, the helper and the tests agree on (tools/companion/README.md).
// SPDX-License-Identifier: MIT
import Foundation

/// Where launchd keeps a service: the machine's, or the session of the person who asks.
public enum ServiceDomain: String, Sendable { case system, user }

/// The second column of services.tsv.
public enum GroupKind: String, Sendable {
    case rest // nothing to do here: at rest in the preset "Fast"
    case quiet // can only fail here: no preset wakes it
    case keep // runs: put to rest by hand only
}

public struct Service: Hashable, Sendable {
    public let domain: ServiceDomain
    public let label: String
    public init(domain: ServiceDomain, label: String) {
        self.domain = domain
        self.label = label
    }
}

public struct ServiceGroup: Identifiable, Hashable, Sendable {
    public let id: String // the first column of services.tsv: siri, photos...
    public let kind: GroupKind
    public let services: [Service]
    public init(id: String, kind: GroupKind, services: [Service]) {
        self.id = id
        self.kind = kind
        self.services = services
    }
}

/// `mixed`: some of the group's services rest and others do not.
public enum GroupState: String, Sendable { case on, off, mixed }

/// What a group costs at this moment.
public struct GroupUsage: Equatable, Sendable {
    public var running: Int // its services that have a process now
    public var bytes: UInt64 // the memory of those processes
    public init(running: Int, bytes: UInt64) {
        self.running = running
        self.bytes = bytes
    }
}

public struct Snapshot: Sendable {
    public var groups: [ServiceGroup] // in the order of services.tsv
    public var now: [String: GroupState] // by group: what launchd is told, from the next start on
    public var atBoot: [String: GroupState] // by group: what it was told when the machine started
    public var usage: [String: GroupUsage]
    /// false: the helper is not installed or does not answer; the window shows and changes nothing.
    public var canChange: Bool
    /// true: System Integrity Protection is on, and this start did not give launchd the list of darwin-pi5
    /// (`tools/launchdlist.py`): launchd would forget every change at the next start. `canChange` is false.
    public var locked: Bool
    public init(
        groups: [ServiceGroup], now: [String: GroupState], atBoot: [String: GroupState],
        usage: [String: GroupUsage], canChange: Bool, locked: Bool = false
    ) {
        self.groups = groups
        self.now = now
        self.atBoot = atBoot
        self.usage = usage
        self.canChange = canChange
        self.locked = locked
    }

    /// The groups whose change waits for a restart.
    public var waiting: [String] { groups.map(\.id).filter { now[$0] != atBoot[$0] } }
}

public enum CompanionError: Error, Equatable {
    case noCatalogue(String) // services.tsv is missing, wrong, or not root's
    case noHelper // nothing answers behind org.darwin-pi5.companion
    case notAllowed // the caller is not an administrator, or asks for a group that is not in services.tsv
    case refused(String) // launchd said no: its words
}

/// The live one is `LiveControl`; `DemoControl` stands in for it in previews and tests.
public protocol ServiceControl: Sendable {
    func read() async throws -> Snapshot
    /// Tells launchd to start these groups, or not to, from the next start on. All or an error.
    func set(_ groups: [String], active: Bool) async throws
}
