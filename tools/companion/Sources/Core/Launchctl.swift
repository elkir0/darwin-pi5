// Launchctl.swift: typed interface to /bin/launchctl and its output parsers.
// SPDX-License-Identifier: MIT
import Darwin
import Foundation

internal enum ProcessRunner {
    private final class DataBox: @unchecked Sendable {
        var data = Data()
    }

    static func run(
        executable: String,
        arguments: [String],
        timeout: TimeInterval
    ) throws -> (status: Int32, out: String, err: String) {
        let process = Process()
        process.executableURL = URL(fileURLWithPath: executable)
        process.arguments = arguments

        let outPipe = Pipe()
        let errPipe = Pipe()
        process.standardOutput = outPipe
        process.standardError = errPipe

        let done = DispatchSemaphore(value: 0)
        process.terminationHandler = { _ in done.signal() }

        do {
            try process.run()
        } catch {
            throw CompanionError.refused(error.localizedDescription)
        }

        let group = DispatchGroup()
        let outBox = DataBox()
        let errBox = DataBox()
        let ioQueue = DispatchQueue.global(qos: .userInitiated)

        group.enter()
        ioQueue.async {
            outBox.data = outPipe.fileHandleForReading.readDataToEndOfFile()
            group.leave()
        }
        group.enter()
        ioQueue.async {
            errBox.data = errPipe.fileHandleForReading.readDataToEndOfFile()
            group.leave()
        }

        if done.wait(timeout: .now() + timeout) == .timedOut {
            process.terminate()
            if done.wait(timeout: .now() + 1.0) == .timedOut {
                Darwin.kill(process.processIdentifier, SIGKILL)
                _ = done.wait(timeout: .now() + 1.0)
            }
            group.wait()
            throw CompanionError.refused("\(executable) timed out")
        }

        group.wait()
        let out = String(data: outBox.data, encoding: .utf8) ?? ""
        let err = String(data: errBox.data, encoding: .utf8) ?? ""
        return (process.terminationStatus, out, err)
    }
}

public struct Launchctl: Sendable {
    public typealias Runner = @Sendable ([String]) throws -> (status: Int32, out: String, err: String)

    public let run: Runner

    public init(run: @escaping Runner = { try Launchctl.defaultRun($0) }) {
        self.run = run
    }

    public static func defaultRun(
        _ arguments: [String]
    ) throws -> (status: Int32, out: String, err: String) {
        try ProcessRunner.run(executable: "/bin/launchctl", arguments: arguments, timeout: 20.0)
    }

    public static func target(for domain: ServiceDomain, uid: uid_t) -> String {
        switch domain {
        case .system: "system"
        case .user: "user/\(uid)"
        }
    }

    public func disabled(domain target: String) throws -> Set<String> {
        let result = try run(["print-disabled", target])
        guard result.status == 0 else {
            throw CompanionError.refused(Self.firstErrorLine(result, verb: "print-disabled"))
        }
        return Self.parseDisabled(result.out)
    }

    public func running(target: String) throws -> [String: Int32] {
        let result = try run(["print", target])
        guard result.status == 0 else {
            throw CompanionError.refused(Self.firstErrorLine(result, verb: "print"))
        }
        return Self.parseRunning(result.out)
    }

    public func setEnabled(_ on: Bool, target: String, label: String) throws {
        let verb = on ? "enable" : "disable"
        let result = try run([verb, "\(target)/\(label)"])
        guard result.status == 0 else {
            throw CompanionError.refused(Self.firstErrorLine(result, verb: verb))
        }
    }

    public static func parseDisabled(_ output: String) -> Set<String> {
        var result: Set<String> = []
        let lines = output.split(separator: "\n", omittingEmptySubsequences: false)
        let hasBlock = lines.contains {
            $0.trimmingCharacters(in: .whitespacesAndNewlines) == "disabled services = {"
        }
        var inside = !hasBlock

        for rawLine in lines {
            let trimmed = rawLine.trimmingCharacters(in: .whitespacesAndNewlines)
            if hasBlock {
                if !inside {
                    if trimmed == "disabled services = {" {
                        inside = true
                    }
                    continue
                }
                if trimmed == "}" {
                    inside = false
                    continue
                }
            }
            guard trimmed.hasPrefix("\"") else { continue }
            let afterOpen = trimmed.dropFirst()
            guard let closeQuote = afterOpen.firstIndex(of: "\"") else { continue }
            let label = String(afterOpen[..<closeQuote])
            let rest = afterOpen[afterOpen.index(after: closeQuote)...]
                .trimmingCharacters(in: .whitespaces)
            guard rest.hasPrefix("=>") else { continue }
            let value = rest.dropFirst(2).trimmingCharacters(in: .whitespaces)
            if value == "disabled" || value == "true" {
                result.insert(label)
            } else if value == "enabled" || value == "false" {
                result.remove(label)
            }
        }
        return result
    }

    public static func parseRunning(_ output: String) -> [String: Int32] {
        var result: [String: Int32] = [:]
        var inside = false

        for rawLine in output.split(separator: "\n", omittingEmptySubsequences: false) {
            let trimmed = rawLine.trimmingCharacters(in: .whitespacesAndNewlines)
            if !inside {
                if trimmed == "services = {" {
                    inside = true
                }
                continue
            }
            if trimmed == "}" {
                inside = false
                continue
            }
            if trimmed.isEmpty {
                continue
            }

            let tokens = trimmed.split(whereSeparator: { $0 == " " || $0 == "\t" })
            guard tokens.count >= 3 else { continue }
            guard let pid = Int32(tokens[0]), pid > 0 else { continue }
            let statusToken = tokens[1]
            let validStatus = statusToken == "-" || statusToken == "(pe)" || Int(statusToken) != nil
            guard validStatus else { continue }
            result[String(tokens[2])] = pid
        }
        return result
    }

    private static func firstErrorLine(
        _ result: (status: Int32, out: String, err: String),
        verb: String
    ) -> String {
        for text in [result.err, result.out] {
            for line in text.split(separator: "\n") {
                let trimmed = line.trimmingCharacters(in: .whitespacesAndNewlines)
                if !trimmed.isEmpty {
                    return trimmed
                }
            }
        }
        return "launchctl \(verb) exited with status \(result.status)"
    }
}
