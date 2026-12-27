// LiveControl.swift: reads launchd and process memory, and forwards changes to the root helper.
// SPDX-License-Identifier: MIT
import Darwin
import Foundation

public struct LiveControl: ServiceControl {
    public let cataloguePath: String
    public let requireRootCatalogue: Bool
    public let machServiceName: String
    public let uid: uid_t
    public let launchctl: Launchctl

    public init(
        cataloguePath: String = companionCataloguePath,
        requireRootCatalogue: Bool = true,
        machServiceName: String = companionMachServiceName,
        uid: uid_t = getuid(),
        launchctl: Launchctl = Launchctl()
    ) {
        self.cataloguePath = cataloguePath
        self.requireRootCatalogue = requireRootCatalogue
        self.machServiceName = machServiceName
        self.uid = uid
        self.launchctl = launchctl
    }

    public func read() async throws -> Snapshot {
        let groups = try Catalogue.load(path: cataloguePath, requireRoot: requireRootCatalogue)
        let userTarget = Launchctl.target(for: .user, uid: uid)
        let systemDisabled = try launchctl.disabled(domain: "system")
        let userDisabled = try launchctl.disabled(domain: userTarget)
        let now = groupStates(
            groups: groups, systemDisabled: systemDisabled, userDisabled: userDisabled
        )

        let systemPids = (try? launchctl.running(target: "system")) ?? [:]
        let userPids = (try? launchctl.running(target: userTarget)) ?? [:]
        let trackedPids = Self.trackedPids(
            groups: groups, systemPids: systemPids, userPids: userPids
        )
        let resident = Self.readResidentBytes(pids: trackedPids)
        let usage = groupUsage(
            groups: groups, systemPids: systemPids, userPids: userPids, residentBytes: resident
        )

        // One that is not installed answers no at once; one that is takes seconds to start on a busy Pi.
        let helperNote = await fetchBootNote(timeout: 15.0)
        let locked = Protection.locksServices()
        let canChange = helperNote.reachable && !locked
        let atBoot: [String: GroupState]
        if let note = helperNote.note,
           note.isFromCurrentBoot(),
           let record = note.users[String(uid)]
        {
            atBoot = groupStates(
                groups: groups,
                systemDisabled: Set(record.system),
                userDisabled: Set(record.user)
            )
        } else {
            atBoot = now
        }

        return Snapshot(
            groups: groups, now: now, atBoot: atBoot, usage: usage, canChange: canChange,
            locked: locked
        )
    }

    public func set(_ groups: [String], active: Bool) async throws {
        try await withCheckedThrowingContinuation { (continuation: CheckedContinuation<Void, Error>) in
            let connection = NSXPCConnection(
                machServiceName: machServiceName, options: .privileged
            )
            connection.remoteObjectInterface = NSXPCInterface(with: CompanionHelperProtocol.self)
            let gate = OnceContinuation(continuation, connection: connection)

            connection.interruptionHandler = {
                gate.finish(with: .failure(CompanionError.noHelper))
            }
            connection.invalidationHandler = {
                gate.finish(with: .failure(CompanionError.noHelper))
            }
            connection.resume()
            gate.startTimeout(seconds: 30.0) { .failure(CompanionError.noHelper) }

            let proxy = connection.remoteObjectProxyWithErrorHandler { _ in
                gate.finish(with: .failure(CompanionError.noHelper))
            } as? CompanionHelperProtocol

            guard let proxy else {
                gate.finish(with: .failure(CompanionError.noHelper))
                return
            }

            proxy.set(groups: groups, active: active) { errorString in
                if let wire = errorString as String? {
                    gate.finish(with: .failure(CompanionError.fromWire(wire)))
                } else {
                    gate.finish(with: .success(()))
                }
            }
        }
    }

    private func fetchBootNote(timeout: Double) async -> (reachable: Bool, note: BootNote?) {
        do {
            let data: Data? = try await withCheckedThrowingContinuation { continuation in
                let connection = NSXPCConnection(
                    machServiceName: machServiceName, options: .privileged
                )
                connection.remoteObjectInterface = NSXPCInterface(
                    with: CompanionHelperProtocol.self
                )
                let gate = OnceContinuation<Data?>(continuation, connection: connection)

                connection.interruptionHandler = {
                    gate.finish(with: .failure(CompanionError.noHelper))
                }
                connection.invalidationHandler = {
                    gate.finish(with: .failure(CompanionError.noHelper))
                }
                connection.resume()
                gate.startTimeout(seconds: timeout) { .failure(CompanionError.noHelper) }

                let proxy = connection.remoteObjectProxyWithErrorHandler { _ in
                    gate.finish(with: .failure(CompanionError.noHelper))
                } as? CompanionHelperProtocol

                guard let proxy else {
                    gate.finish(with: .failure(CompanionError.noHelper))
                    return
                }

                proxy.bootNote { replyData in
                    gate.finish(with: .success(replyData as Data?))
                }
            }
            if let data, let decoded = try? BootNote.decode(data) {
                return (true, decoded)
            }
            return (true, nil)
        } catch {
            return (false, nil)
        }
    }

    private static func trackedPids(
        groups: [ServiceGroup],
        systemPids: [String: Int32],
        userPids: [String: Int32]
    ) -> [Int32] {
        var pids: Set<Int32> = []
        for group in groups {
            for service in group.services {
                let table = service.domain == .system ? systemPids : userPids
                if let pid = table[service.label], pid > 0 {
                    pids.insert(pid)
                }
            }
        }
        return pids.sorted()
    }

    private static func readResidentBytes(pids: [Int32]) -> [Int32: UInt64] {
        guard !pids.isEmpty else { return [:] }
        let list = pids.map(String.init).joined(separator: ",")
        guard let result = try? ProcessRunner.run(
            executable: "/bin/ps",
            arguments: ["-o", "pid=,rss=", "-p", list],
            timeout: 10.0
        ), result.status == 0 else {
            return [:]
        }
        return parsePsRss(result.out)
    }
}

private final class OnceContinuation<T: Sendable>: @unchecked Sendable {
    private let lock = NSLock()
    private var continuation: CheckedContinuation<T, Error>?
    private var timer: DispatchSourceTimer?
    private var connection: NSXPCConnection?

    init(_ continuation: CheckedContinuation<T, Error>, connection: NSXPCConnection) {
        self.continuation = continuation
        self.connection = connection
    }

    func startTimeout(seconds: Double, onTimeout: @escaping @Sendable () -> Result<T, Error>) {
        let timer = DispatchSource.makeTimerSource(queue: .global(qos: .userInitiated))
        timer.schedule(deadline: .now() + seconds)
        timer.setEventHandler { [weak self] in
            self?.finish(with: onTimeout())
        }
        lock.lock()
        if continuation != nil {
            self.timer = timer
            timer.resume()
        }
        lock.unlock()
    }

    func finish(with result: Result<T, Error>) {
        lock.lock()
        let cont = continuation
        continuation = nil
        let activeTimer = timer
        timer = nil
        let conn = connection
        connection = nil
        lock.unlock()

        activeTimer?.cancel()
        conn?.invalidate()
        guard let cont else { return }
        switch result {
        case .success(let value):
            cont.resume(returning: value)
        case .failure(let error):
            cont.resume(throwing: error)
        }
    }
}
