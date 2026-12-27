// DemoControl.swift: in-memory ServiceControl for previews, snapshots and tests.
// SPDX-License-Identifier: MIT
import Foundation

public actor DemoControl: ServiceControl {
    private let groups: [ServiceGroup]
    private let groupsById: [String: ServiceGroup]
    private var systemDisabled: Set<String>
    private var userDisabled: Set<String>
    private let bootSystemDisabled: Set<String>
    private let bootUserDisabled: Set<String>
    private let usageByGroup: [String: GroupUsage]
    private let canChange: Bool

    public init(
        catalogue: String,
        systemDisabled: Set<String>? = nil,
        userDisabled: Set<String>? = nil,
        usage: [String: GroupUsage] = [:],
        canChange: Bool = true
    ) throws {
        let parsed = try Catalogue.parse(catalogue)
        self.groups = parsed
        self.groupsById = Dictionary(uniqueKeysWithValues: parsed.map { ($0.id, $0) })

        if systemDisabled == nil && userDisabled == nil {
            var sys: Set<String> = []
            var usr: Set<String> = []
            for group in parsed where group.kind == .rest || group.kind == .quiet {
                for service in group.services {
                    switch service.domain {
                    case .system: sys.insert(service.label)
                    case .user: usr.insert(service.label)
                    }
                }
            }
            self.systemDisabled = sys
            self.userDisabled = usr
        } else {
            self.systemDisabled = systemDisabled ?? []
            self.userDisabled = userDisabled ?? []
        }

        self.bootSystemDisabled = self.systemDisabled
        self.bootUserDisabled = self.userDisabled
        self.usageByGroup = usage
        self.canChange = canChange
    }

    public func read() async throws -> Snapshot {
        let now = groupStates(
            groups: groups, systemDisabled: systemDisabled, userDisabled: userDisabled
        )
        let atBoot = groupStates(
            groups: groups, systemDisabled: bootSystemDisabled, userDisabled: bootUserDisabled
        )
        var usage: [String: GroupUsage] = [:]
        usage.reserveCapacity(groups.count)
        for group in groups {
            usage[group.id] = usageByGroup[group.id] ?? GroupUsage(running: 0, bytes: 0)
        }
        return Snapshot(
            groups: groups, now: now, atBoot: atBoot, usage: usage, canChange: canChange
        )
    }

    public func set(_ groupIds: [String], active: Bool) async throws {
        guard canChange else {
            throw CompanionError.noHelper
        }
        let targets = try groupIds.map { id -> ServiceGroup in
            guard let group = groupsById[id] else {
                throw CompanionError.notAllowed
            }
            return group
        }

        for group in targets {
            for service in group.services {
                switch service.domain {
                case .system:
                    if active {
                        systemDisabled.remove(service.label)
                    } else {
                        systemDisabled.insert(service.label)
                    }
                case .user:
                    if active {
                        userDisabled.remove(service.label)
                    } else {
                        userDisabled.insert(service.label)
                    }
                }
            }
        }
    }
}
