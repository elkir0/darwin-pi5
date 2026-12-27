// Protection.swift: whether macOS would forget what this application changes.
// SPDX-License-Identifier: MIT
import Darwin
import Foundation
import IOKit

/// libSystem's: 0 when System Integrity Protection allows what the bit names.
@_silgen_name("csr_check") private func csr_check(_ mask: UInt32) -> Int32

public enum Protection {
    /// The bit that launchd asks for, before it heeds `launchctl disable` for any service of Apple's.
    private static let unrestrictedFiles: UInt32 = 1 << 1

    /// With System Integrity Protection on, launchd forgets what is asked of the services that are not in a
    /// list of its own. Our kernel puts a longer one in its place when the payload carries it.
    public static func locksServices() -> Bool {
        csr_check(unrestrictedFiles) != 0 && !payloadHasList()
    }

    private static func payloadHasList() -> Bool {
        let chosen = IORegistryEntryFromPath(kIOMainPortDefault, "IODeviceTree:/chosen")
        guard chosen != 0 else { return false }
        defer { IOObjectRelease(chosen) }
        let list = IORegistryEntryCreateCFProperty(chosen, "dtv,blob-launchd-list" as CFString, nil, 0)
        return list?.takeRetainedValue() != nil
    }
}
