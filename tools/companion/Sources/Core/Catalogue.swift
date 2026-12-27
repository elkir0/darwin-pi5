// Catalogue.swift: parser and secure loader for services.tsv.
// SPDX-License-Identifier: MIT
import Darwin
import Foundation

public enum Catalogue {
    private static let maxFileBytes = 1_048_576
    private static let labelPrefix = "com.apple."

    public static func parse(_ text: String) throws -> [ServiceGroup] {
        var groupOrder: [String] = []
        var groupKinds: [String: GroupKind] = [:]
        var groupServices: [String: [Service]] = [:]
        var seenLabels: Set<String> = []

        let lines = text.split(separator: "\n", omittingEmptySubsequences: false)
        for (index, rawLine) in lines.enumerated() {
            let lineNumber = index + 1
            let line = rawLine.hasSuffix("\r") ? rawLine.dropLast() : rawLine
            let trimmed = line.trimmingCharacters(in: .whitespaces)
            if trimmed.isEmpty || trimmed.hasPrefix("#") {
                continue
            }

            let fields = line.split(separator: "\t", omittingEmptySubsequences: false)
            guard fields.count == 4 else {
                throw CompanionError.noCatalogue(
                    "line \(lineNumber): expected 4 tab-separated fields, got \(fields.count)"
                )
            }

            let groupId = String(fields[0])
            let kindRaw = String(fields[1])
            let domainRaw = String(fields[2])
            let label = String(fields[3])

            guard isValidGroupId(groupId) else {
                throw CompanionError.noCatalogue("line \(lineNumber): invalid group id '\(groupId)'")
            }
            guard let kind = GroupKind(rawValue: kindRaw) else {
                throw CompanionError.noCatalogue("line \(lineNumber): unknown kind '\(kindRaw)'")
            }
            guard let domain = ServiceDomain(rawValue: domainRaw) else {
                throw CompanionError.noCatalogue("line \(lineNumber): unknown domain '\(domainRaw)'")
            }
            guard isValidLabel(label) else {
                throw CompanionError.noCatalogue("line \(lineNumber): invalid label '\(label)'")
            }
            guard seenLabels.insert(label).inserted else {
                throw CompanionError.noCatalogue("line \(lineNumber): duplicate label '\(label)'")
            }

            if let existingKind = groupKinds[groupId] {
                guard existingKind == kind else {
                    throw CompanionError.noCatalogue(
                        "line \(lineNumber): group '\(groupId)' has conflicting kinds"
                    )
                }
            } else {
                groupOrder.append(groupId)
                groupKinds[groupId] = kind
                groupServices[groupId] = []
            }
            groupServices[groupId, default: []].append(Service(domain: domain, label: label))
        }

        guard !groupOrder.isEmpty else {
            throw CompanionError.noCatalogue("catalogue is empty")
        }

        return groupOrder.map { id in
            ServiceGroup(id: id, kind: groupKinds[id]!, services: groupServices[id]!)
        }
    }

    public static func load(path: String, requireRoot: Bool) throws -> [ServiceGroup] {
        if requireRoot {
            try verifyDirectoryOwnedByRoot(forFile: path)
            try verifyPathNotSymlink(path)
        }

        let flags = O_RDONLY | O_CLOEXEC | (requireRoot ? O_NOFOLLOW : 0)
        let fd = Darwin.open(path, flags)
        guard fd >= 0 else {
            let err = errno
            if err == ELOOP {
                throw CompanionError.noCatalogue("catalogue must not be a symbolic link: \(path)")
            }
            throw CompanionError.noCatalogue("cannot open \(path): \(posixError(err))")
        }
        defer { Darwin.close(fd) }

        var info = stat()
        guard Darwin.fstat(fd, &info) == 0 else {
            throw CompanionError.noCatalogue("cannot stat \(path): \(posixError(errno))")
        }
        guard (info.st_mode & S_IFMT) == S_IFREG else {
            throw CompanionError.noCatalogue("catalogue is not a regular file: \(path)")
        }
        if requireRoot {
            guard info.st_uid == 0 else {
                throw CompanionError.noCatalogue("catalogue is not owned by root: \(path)")
            }
            guard (info.st_mode & (S_IWGRP | S_IWOTH)) == 0 else {
                throw CompanionError.noCatalogue(
                    "catalogue is writable by group or others: \(path)"
                )
            }
        }

        let data = try readAll(fd: fd, path: path)
        guard let text = String(data: data, encoding: .utf8) else {
            throw CompanionError.noCatalogue("catalogue is not valid UTF-8: \(path)")
        }
        return try parse(text)
    }

    private static func verifyDirectoryOwnedByRoot(forFile path: String) throws {
        let dir = (path as NSString).deletingLastPathComponent
        let dirPath = dir.isEmpty ? "." : dir
        var info = stat()
        guard Darwin.lstat(dirPath, &info) == 0 else {
            throw CompanionError.noCatalogue("cannot stat directory \(dirPath): \(posixError(errno))")
        }
        guard (info.st_mode & S_IFMT) == S_IFDIR else {
            throw CompanionError.noCatalogue("catalogue parent is not a directory: \(dirPath)")
        }
        guard info.st_uid == 0 else {
            throw CompanionError.noCatalogue("catalogue directory is not owned by root: \(dirPath)")
        }
        guard (info.st_mode & (S_IWGRP | S_IWOTH)) == 0 else {
            throw CompanionError.noCatalogue(
                "catalogue directory is writable by group or others: \(dirPath)"
            )
        }
    }

    private static func verifyPathNotSymlink(_ path: String) throws {
        var info = stat()
        guard Darwin.lstat(path, &info) == 0 else {
            throw CompanionError.noCatalogue("cannot stat \(path): \(posixError(errno))")
        }
        if (info.st_mode & S_IFMT) == S_IFLNK {
            throw CompanionError.noCatalogue("catalogue must not be a symbolic link: \(path)")
        }
    }

    private static func readAll(fd: Int32, path: String) throws -> Data {
        var data = Data()
        var buffer = [UInt8](repeating: 0, count: 8192)
        while true {
            let count = Darwin.read(fd, &buffer, buffer.count)
            if count > 0 {
                if data.count + count > maxFileBytes {
                    throw CompanionError.noCatalogue("catalogue exceeds size limit: \(path)")
                }
                data.append(buffer, count: count)
            } else if count == 0 {
                break
            } else if errno == EINTR {
                continue
            } else {
                throw CompanionError.noCatalogue("cannot read \(path): \(posixError(errno))")
            }
        }
        return data
    }

    private static func isValidGroupId(_ id: String) -> Bool {
        guard !id.isEmpty else { return false }
        return id.unicodeScalars.allSatisfy { $0.value >= 0x61 && $0.value <= 0x7A }
    }

    private static func isValidLabel(_ label: String) -> Bool {
        guard label.hasPrefix(labelPrefix), label.count > labelPrefix.count else {
            return false
        }
        return label.unicodeScalars.allSatisfy { scalar in
            let v = scalar.value
            return (v >= 0x30 && v <= 0x39)
                || (v >= 0x41 && v <= 0x5A)
                || (v >= 0x61 && v <= 0x7A)
                || v == 0x2E || v == 0x5F || v == 0x2D
        }
    }

    private static func posixError(_ code: Int32) -> String {
        String(cString: strerror(code))
    }
}
