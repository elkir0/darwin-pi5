// HelperCore.swift: testable helper logic (authorisation, boot note, atomic group changes).
// SPDX-License-Identifier: MIT
import Darwin
import Foundation

public typealias GroupLookup = @Sendable (uid_t) -> [gid_t]?

public func defaultGroupsForUid(_ uid: uid_t) -> [gid_t]? {
    var pwd = passwd()
    var result: UnsafeMutablePointer<passwd>?
    let bufferSize = max(Int(sysconf(_SC_GETPW_R_SIZE_MAX)), 4096)
    var buffer = [CChar](repeating: 0, count: bufferSize)
    guard getpwuid_r(uid, &pwd, &buffer, bufferSize, &result) == 0,
          result != nil,
          let name = pwd.pw_name
    else {
        return nil
    }

    var count: Int32 = 32
    var groups = [Int32](repeating: 0, count: Int(count))
    let first = getgrouplist(name, Int32(pwd.pw_gid), &groups, &count)
    if first == -1 {
        guard count > 0 else { return nil }
        groups = [Int32](repeating: 0, count: Int(count))
        guard getgrouplist(name, Int32(pwd.pw_gid), &groups, &count) >= 0 else {
            return nil
        }
    } else if first < 0 {
        return nil
    }
    return groups.prefix(Int(count)).map { gid_t(bitPattern: $0) }
}

public func isAllowedAdmin(
    uid: uid_t,
    groupsForUid: GroupLookup = { defaultGroupsForUid($0) }
) -> Bool {
    guard uid >= 500 else { return false }
    guard let groups = groupsForUid(uid) else { return false }
    return groups.contains(80)
}

public struct HelperCore: Sendable {
    public let launchctl: Launchctl
    public let cataloguePath: String
    public let requireRootCatalogue: Bool
    public let bootNotePath: String
    public let session: @Sendable () -> String
    public let groupsForUid: GroupLookup

    public init(
        launchctl: Launchctl = Launchctl(),
        cataloguePath: String = companionCataloguePath,
        requireRootCatalogue: Bool = true,
        bootNotePath: String = companionBootNotePath,
        session: @escaping @Sendable () -> String = { BootNote.currentSession() },
        groupsForUid: @escaping GroupLookup = { defaultGroupsForUid($0) }
    ) {
        self.launchctl = launchctl
        self.cataloguePath = cataloguePath
        self.requireRootCatalogue = requireRootCatalogue
        self.bootNotePath = bootNotePath
        self.session = session
        self.groupsForUid = groupsForUid
    }

    public func isAllowed(uid: uid_t) -> Bool {
        isAllowedAdmin(uid: uid, groupsForUid: groupsForUid)
    }

    @discardableResult
    public func ensureBootNote(uid: uid_t) throws -> BootNote {
        let currentBoot = session()
        let userKey = String(uid)

        if let existing = readBootNote(), existing.isFromCurrentBoot(session: currentBoot) {
            if existing.users[userKey] != nil {
                return existing
            }
            let systemList: [String]
            if let firstUser = existing.users.values.first {
                systemList = firstUser.system
            } else {
                systemList = Array(try launchctl.disabled(domain: "system"))
            }
            let userDisabled = try launchctl.disabled(domain: Launchctl.target(for: .user, uid: uid))
            var updated = existing
            updated.users[userKey] = BootNote.UserRecord(
                system: systemList, user: Array(userDisabled)
            )
            try writeBootNoteAtomically(updated)
            return updated
        }

        let systemDisabled = try launchctl.disabled(domain: "system")
        let userDisabled = try launchctl.disabled(domain: Launchctl.target(for: .user, uid: uid))
        let note = BootNote(
            session: currentBoot,
            users: [
                userKey: BootNote.UserRecord(
                    system: Array(systemDisabled), user: Array(userDisabled)
                )
            ]
        )
        try writeBootNoteAtomically(note)
        return note
    }

    public func set(groups groupIds: [String], active: Bool, uid: uid_t) throws {
        guard isAllowed(uid: uid) else {
            throw CompanionError.notAllowed
        }

        let catalogue = try Catalogue.load(path: cataloguePath, requireRoot: requireRootCatalogue)
        let byId = Dictionary(uniqueKeysWithValues: catalogue.map { ($0.id, $0) })

        var services: [Service] = []
        var seenServices: Set<Service> = []
        for id in groupIds {
            guard let group = byId[id] else {
                throw CompanionError.notAllowed
            }
            for service in group.services where seenServices.insert(service).inserted {
                services.append(service)
            }
        }

        guard !services.isEmpty else { return }

        _ = try ensureBootNote(uid: uid)

        let userTarget = Launchctl.target(for: .user, uid: uid)
        let systemDisabled = try launchctl.disabled(domain: "system")
        let userDisabled = try launchctl.disabled(domain: userTarget)

        var applied: [(target: String, label: String, previousActive: Bool)] = []
        for service in services {
            let target = Launchctl.target(for: service.domain, uid: uid)
            let wasDisabled = service.domain == .system
                ? systemDisabled.contains(service.label)
                : userDisabled.contains(service.label)
            let wasActive = !wasDisabled
            if wasActive == active {
                continue
            }

            do {
                try launchctl.setEnabled(active, target: target, label: service.label)
                applied.append((target: target, label: service.label, previousActive: wasActive))
            } catch {
                for entry in applied.reversed() {
                    try? launchctl.setEnabled(
                        entry.previousActive, target: entry.target, label: entry.label
                    )
                }
                throw error
            }
        }
    }

    private func readBootNote() -> BootNote? {
        guard let data = try? Data(contentsOf: URL(fileURLWithPath: bootNotePath)) else {
            return nil
        }
        return try? BootNote.decode(data)
    }

    private func writeBootNoteAtomically(_ note: BootNote) throws {
        let data: Data
        do {
            data = try note.encode()
        } catch {
            throw CompanionError.refused("cannot encode boot note: \(error.localizedDescription)")
        }

        let tmpPath = "\(bootNotePath).tmp.\(getpid()).\(UUID().uuidString)"
        let fd = Darwin.open(tmpPath, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0o644)
        guard fd >= 0 else {
            throw CompanionError.refused("cannot create \(tmpPath): \(String(cString: strerror(errno)))")
        }

        var moved = false
        defer {
            if !moved {
                Darwin.unlink(tmpPath)
            }
        }

        guard Darwin.fchmod(fd, 0o644) == 0 else {
            let err = errno
            Darwin.close(fd)
            throw CompanionError.refused("cannot chmod \(tmpPath): \(String(cString: strerror(err)))")
        }

        let writeErr: Int32 = data.withUnsafeBytes { raw in
            guard let base = raw.baseAddress else { return 0 }
            var offset = 0
            while offset < raw.count {
                let written = Darwin.write(fd, base.advanced(by: offset), raw.count - offset)
                if written > 0 {
                    offset += written
                } else if written < 0 && errno == EINTR {
                    continue
                } else {
                    return errno
                }
            }
            return 0
        }

        if Darwin.close(fd) != 0 && writeErr == 0 {
            throw CompanionError.refused("cannot close \(tmpPath): \(String(cString: strerror(errno)))")
        }
        guard writeErr == 0 else {
            throw CompanionError.refused("cannot write \(tmpPath): \(String(cString: strerror(writeErr)))")
        }

        guard Darwin.rename(tmpPath, bootNotePath) == 0 else {
            throw CompanionError.refused(
                "cannot rename \(tmpPath) to \(bootNotePath): \(String(cString: strerror(errno)))"
            )
        }
        moved = true
    }
}
