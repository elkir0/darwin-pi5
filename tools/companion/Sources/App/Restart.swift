// Restart.swift: asks loginwindow to restart the machine, as the Apple menu does (Apple's QA1134).
// SPDX-License-Identifier: MIT
import Carbon
import Foundation

enum Restart {
    enum Refused: Error { case status(Int) }

    /// loginwindow asks the open applications to quit first, and each may still ask about its unsaved work.
    /// This window has asked its own question already: `kAERestart`, and not `kAEShowRestartDialog`, which
    /// asks once more.
    static func ask() async throws {
        // Away from the main thread: macOS may ask the person for a permission, and waits for the answer.
        try await Task.detached { try send() }.value
    }

    private static func send() throws {
        var loginwindow = ProcessSerialNumber(highLongOfPSN: 0, lowLongOfPSN: UInt32(kSystemProcess))
        let target = NSAppleEventDescriptor(
            descriptorType: DescType(typeProcessSerialNumber), bytes: &loginwindow,
            length: MemoryLayout<ProcessSerialNumber>.size
        )
        let event = NSAppleEventDescriptor(
            eventClass: AEEventClass(kCoreEventClass), eventID: AEEventID(kAERestart),
            targetDescriptor: target, returnID: AEReturnID(kAutoGenerateReturnID),
            transactionID: AETransactionID(kAnyTransactionID)
        )
        do {
            _ = try event.sendEvent(options: .noReply, timeout: 10)
        } catch {
            throw Refused.status((error as NSError).code)
        }
    }
}
