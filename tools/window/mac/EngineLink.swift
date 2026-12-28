// EngineLink.swift: the engine, a process that talks JSON lines on its standard input and output.
// Its lines are cut whole out of the pieces that the pipe gives and given on the main thread; what
// goes to it is written from one queue, in order. When it ends by itself, the window is told.
// SPDX-License-Identifier: MIT
import Foundation

final class EngineLink {
    /// A line of the engine, on the main thread.
    typealias Line = (_ object: [String: Any]) -> Void

    /// After it ended: the code, on the main thread.
    typealias Gone = (_ code: Int) -> Void

    /// After its end was waited for, on the main thread: once.
    typealias Ended = () -> Void

    private let process = Process()
    private let input = Pipe()
    private let output = Pipe()
    private let errors = Pipe()
    private let writer = DispatchQueue(label: "org.darwin-pi5.installer.engine.writer")
    private let lock = NSLock()
    private var stdout = LineSplitter()
    private var stderr = LineSplitter()
    private var outputEnded = false
    private var exitCode: Int?
    private var goneSent = false
    private var inputClosed = false
    private var afterExit: Ended? // the main thread only
    private var exitTold = false // the main thread only
    private var ownIdentifier = 1_000_000_000 // the window's numbers are its own; these are far

    var onLine: Line?
    var onGone: Gone?

    init(plan: EnginePlan, environment inherited: [String: String]) {
        process.executableURL = URL(fileURLWithPath: plan.executable)
        process.arguments = plan.arguments
        process.environment = inherited
        process.currentDirectoryURL = URL(fileURLWithPath: "/")
        process.standardInput = input
        process.standardOutput = output
        process.standardError = errors
    }

    var isRunning: Bool {
        process.isRunning
    }

    func start() throws {
        process.terminationHandler = { [weak self] finished in
            self?.exited(with: finished)
        }
        try process.run()
        output.fileHandleForReading.readabilityHandler = { [weak self] pipe in
            self?.readOutput(pipe)
        }
        errors.fileHandleForReading.readabilityHandler = { [weak self] pipe in
            self?.readErrors(pipe)
        }
    }

    /// A request to the engine, as one line of JSON, written after those before it.
    func send(_ object: [String: Any]) {
        guard let data = try? JSONSerialization.data(withJSONObject: object) else {
            return
        }
        write(data + Data([0x0a]))
    }

    /// `stop`, then `quit`, then the end of its standard input: all three end the work. The window
    /// waits `timeout` seconds for the engine, then ends it; `then` is called once it is gone.
    func stopAndQuit(timeout: TimeInterval, then: @escaping Ended) {
        guard process.isRunning else {
            DispatchQueue.main.async(execute: then)
            return
        }
        afterExit = then
        let first = ownIdentifier
        ownIdentifier += 2
        send(["id": first, "do": "stop"])
        send(["id": first + 1, "do": "quit"])
        closeInput()
        DispatchQueue.main.asyncAfter(deadline: .now() + timeout) { [weak self] in
            guard let self, self.process.isRunning else {
                return
            }
            self.process.terminate()
            DispatchQueue.main.asyncAfter(deadline: .now() + 2) { [weak self] in
                guard let self, self.process.isRunning else {
                    return
                }
                kill(self.process.processIdentifier, SIGKILL)
            }
        }
        // A child of the engine may hold the pipe open: the window does not wait for it.
        DispatchQueue.main.asyncAfter(deadline: .now() + timeout + 4) { [weak self] in
            self?.tellExited()
        }
    }

    private func write(_ data: Data) {
        writer.async { [weak self] in
            guard let self else {
                return
            }
            self.lock.lock()
            let closed = self.inputClosed
            self.lock.unlock()
            guard !closed else {
                return
            }
            do {
                try self.input.fileHandleForWriting.write(contentsOf: data)
            } catch {
                // The engine is gone: its end is told by its standard output.
            }
        }
    }

    private func closeInput() {
        writer.async { [weak self] in
            guard let self else {
                return
            }
            self.lock.lock()
            self.inputClosed = true
            self.lock.unlock()
            try? self.input.fileHandleForWriting.close()
        }
    }

    /// What the engine wrote. At the end of the pipe, the last line comes, then the end of all.
    private func readOutput(_ pipe: FileHandle) {
        let data = pipe.availableData
        if data.isEmpty {
            pipe.readabilityHandler = nil
            let rest = pipe.readDataToEndOfFile()
            deliver(stdout.feed(rest) + stdout.finish())
            lock.lock()
            outputEnded = true
            lock.unlock()
            maybeGone()
            return
        }
        deliver(stdout.feed(data))
    }

    /// What the engine says on its standard error: the window shows it in its log.
    private func readErrors(_ pipe: FileHandle) {
        let data = pipe.availableData
        if data.isEmpty {
            pipe.readabilityHandler = nil
            let rest = pipe.readDataToEndOfFile()
            for line in stderr.feed(rest) + stderr.finish() {
                log(line)
            }
            return
        }
        for line in stderr.feed(data) {
            log(line)
        }
    }

    /// A line that is not JSON goes to the log as well: it is all there is to see of a problem.
    private func deliver(_ lines: [String]) {
        for line in lines {
            if let object = Self.object(line) {
                onMainThread { self.onLine?(object) }
            } else {
                log(line)
            }
        }
    }

    private func log(_ line: String) {
        onMainThread { self.onLine?(["event": "log", "text": line]) }
    }

    private func exited(with process: Process) {
        let status = Int(process.terminationStatus)
        let code = process.terminationReason == .exit ? status : 128 + status
        lock.lock()
        exitCode = code
        lock.unlock()
        maybeGone()
    }

    /// The end of the engine is told once, after its last line: when its standard output ended and
    /// the process is gone. Both may come in either order.
    private func maybeGone() {
        lock.lock()
        let ready = outputEnded && exitCode != nil && !goneSent
        if ready {
            goneSent = true
        }
        let code = exitCode ?? 0
        lock.unlock()
        guard ready else {
            return
        }
        onMainThread {
            self.onGone?(code)
            self.tellExited()
        }
    }

    private func tellExited() {
        guard !exitTold else {
            return
        }
        exitTold = true
        afterExit?()
    }

    private func onMainThread(_ work: @escaping () -> Void) {
        DispatchQueue.main.async(execute: work)
    }

    private static func object(_ line: String) -> [String: Any]? {
        guard let data = line.data(using: .utf8),
            let object = try? JSONSerialization.jsonObject(with: data) as? [String: Any]
        else {
            return nil
        }
        return object
    }
}
