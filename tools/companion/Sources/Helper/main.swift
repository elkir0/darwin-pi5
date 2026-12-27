// main.swift: root XPC helper for Pi Companion (org.darwin-pi5.companion).
// SPDX-License-Identifier: MIT
import Darwin
import Foundation
import os.log

private let helperLog = OSLog(subsystem: companionMachServiceName, category: "helper")

private final class HelperSession: NSObject, CompanionHelperProtocol {
    private let uid: uid_t
    private let core: HelperCore
    private let workQueue: DispatchQueue
    private let onWorkStart: () -> Void
    private let onWorkEnd: () -> Void

    init(
        uid: uid_t,
        core: HelperCore,
        workQueue: DispatchQueue,
        onWorkStart: @escaping () -> Void,
        onWorkEnd: @escaping () -> Void
    ) {
        self.uid = uid
        self.core = core
        self.workQueue = workQueue
        self.onWorkStart = onWorkStart
        self.onWorkEnd = onWorkEnd
    }

    func set(groups: [String], active: Bool, reply: @escaping (NSString?) -> Void) {
        onWorkStart()
        workQueue.async { [uid, core, onWorkEnd] in
            defer { onWorkEnd() }
            let action = active ? "enable" : "disable"
            let names = groups.joined(separator: ",")
            do {
                try core.set(groups: groups, active: active, uid: uid)
                os_log(
                    "uid=%u action=%{public}@ groups=%{public}@ result=ok",
                    log: helperLog, type: .info, uid, action, names
                )
                reply(nil)
            } catch let error as CompanionError {
                let wire = error.wireString
                os_log(
                    "uid=%u action=%{public}@ groups=%{public}@ result=%{public}@",
                    log: helperLog, type: .error, uid, action, names, wire
                )
                reply(wire as NSString)
            } catch {
                let wire = CompanionError.refused(error.localizedDescription).wireString
                os_log(
                    "uid=%u action=%{public}@ groups=%{public}@ result=%{public}@",
                    log: helperLog, type: .error, uid, action, names, wire
                )
                reply(wire as NSString)
            }
        }
    }

    func bootNote(reply: @escaping (NSData?) -> Void) {
        onWorkStart()
        workQueue.async { [uid, core, onWorkEnd] in
            defer { onWorkEnd() }
            do {
                let note = try core.ensureBootNote(uid: uid)
                let data = try note.encode()
                reply(data as NSData)
            } catch {
                os_log(
                    "uid=%u bootNote failed: %{public}@",
                    log: helperLog, type: .error, uid, String(describing: error)
                )
                reply(nil)
            }
        }
    }

    func version(reply: @escaping (NSString) -> Void) {
        reply(companionHelperVersion as NSString)
    }
}

private final class HelperDelegate: NSObject, NSXPCListenerDelegate {
    private let core: HelperCore
    private let workQueue = DispatchQueue(label: "org.darwin-pi5.companion.helper.work")
    private let stateQueue = DispatchQueue(label: "org.darwin-pi5.companion.helper.state")
    private var activeConnections = 0
    private var activeWork = 0
    private var idleTimer: DispatchSourceTimer?

    init(core: HelperCore) {
        self.core = core
        super.init()
        stateQueue.async { [weak self] in
            self?.armIdleTimerLocked()
        }
    }

    func listener(
        _ listener: NSXPCListener,
        shouldAcceptNewConnection connection: NSXPCConnection
    ) -> Bool {
        let uid = connection.effectiveUserIdentifier
        guard core.isAllowed(uid: uid) else {
            os_log(
                "refused connection from uid=%u (not an admin)",
                log: helperLog, type: .error, uid
            )
            return false
        }

        stateQueue.sync {
            activeConnections += 1
            cancelIdleTimerLocked()
        }

        let session = HelperSession(
            uid: uid,
            core: core,
            workQueue: workQueue,
            onWorkStart: { [weak self] in
                self?.stateQueue.async {
                    self?.activeWork += 1
                    self?.cancelIdleTimerLocked()
                }
            },
            onWorkEnd: { [weak self] in
                self?.stateQueue.async {
                    guard let self else { return }
                    self.activeWork = max(0, self.activeWork - 1)
                    if self.activeConnections == 0 && self.activeWork == 0 {
                        self.armIdleTimerLocked()
                    }
                }
            }
        )

        connection.exportedInterface = NSXPCInterface(with: CompanionHelperProtocol.self)
        connection.exportedObject = session

        let closed = ConnectionClosedFlag()
        connection.invalidationHandler = { [weak self] in
            guard closed.markClosed() else { return }
            self?.stateQueue.async {
                guard let self else { return }
                self.activeConnections = max(0, self.activeConnections - 1)
                if self.activeConnections == 0 && self.activeWork == 0 {
                    self.armIdleTimerLocked()
                }
            }
        }

        connection.resume()
        return true
    }

    private func cancelIdleTimerLocked() {
        idleTimer?.cancel()
        idleTimer = nil
    }

    private func armIdleTimerLocked() {
        cancelIdleTimerLocked()
        let timer = DispatchSource.makeTimerSource(queue: stateQueue)
        timer.schedule(deadline: .now() + 30.0)
        timer.setEventHandler { [weak self] in
            guard let self else { return }
            if self.activeConnections == 0 && self.activeWork == 0 {
                os_log("idle for 30s without a connection, exiting", log: helperLog, type: .info)
                Darwin.exit(0)
            }
        }
        idleTimer = timer
        timer.resume()
    }
}

private final class ConnectionClosedFlag: @unchecked Sendable {
    private let lock = NSLock()
    private var closed = false

    func markClosed() -> Bool {
        lock.lock()
        defer { lock.unlock() }
        if closed { return false }
        closed = true
        return true
    }
}

let core = HelperCore()

if CommandLine.arguments.dropFirst().contains("--note") {
    do {
        _ = try core.ensureBootNote(uid: 501)
        os_log("boot note recorded for uid=501", log: helperLog, type: .info)
        Darwin.exit(0)
    } catch {
        os_log(
            "boot note failed for uid=501: %{public}@",
            log: helperLog, type: .error, String(describing: error)
        )
        fputs("dtv-companion-helper: \(error)\n", stderr)
        Darwin.exit(1)
    }
}

do {
    _ = try core.ensureBootNote(uid: 501)
} catch {
    os_log(
        "startup boot note skipped: %{public}@",
        log: helperLog, type: .error, String(describing: error)
    )
}

private let delegate = HelperDelegate(core: core)
private let listener = NSXPCListener(machServiceName: companionMachServiceName)
listener.delegate = delegate
listener.resume()
dispatchMain()
