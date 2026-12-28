// Core.swift: what the shell works out without a window: the lines of the engine cut whole out of the
// pieces that the pipe gives, the Python that may start the engine, how the engine is started, and
// whether its work is going on, read from the lines that pass. Nothing of AppKit: the host test of
// the shell (tests/window_host.swift) compiles this file alone.
// SPDX-License-Identifier: MIT
import Foundation

/// Cuts the lines out of the pieces that the pipe gives: a line comes whole or it waits.
/// One over `longest` bytes is thrown away up to its end: the engine promises none over 1 MiB.
struct LineSplitter {
    var longest: Int
    private var buffer = Data()
    private var discarding = false

    init(longest: Int = 1 << 20) {
        self.longest = longest
    }

    /// The lines that end in these bytes, without their ends of line. An end of `\r\n` loses its `\r`.
    mutating func feed(_ data: Data) -> [String] {
        buffer.append(data)
        var lines: [String] = []
        var start = buffer.startIndex
        var index = start
        while index < buffer.endIndex {
            if buffer[index] == 0x0a {
                let tooLong = index - start > longest
                if !discarding && !tooLong {
                    lines.append(Self.text(buffer[start..<index]))
                }
                discarding = false
                start = buffer.index(after: index)
            }
            index = buffer.index(after: index)
        }
        let rest = buffer[start..<buffer.endIndex]
        if discarding || rest.count > longest {
            discarding = true
            buffer = Data()
        } else if start > buffer.startIndex {
            buffer = Data(rest)
        }
        return lines
    }

    /// The last line, when the pipe ends without an end of line after it.
    mutating func finish() -> [String] {
        defer {
            buffer = Data()
            discarding = false
        }
        if discarding || buffer.isEmpty {
            return []
        }
        return [Self.text(buffer[buffer.startIndex..<buffer.endIndex])]
    }

    private static func text(_ bytes: Data) -> String {
        var line = bytes
        if line.last == 0x0d {
            line = line.dropLast()
        }
        return String(decoding: line, as: UTF8.self)
    }
}

/// A version of Python, as "3.9" in what the program says of itself.
struct Version: Equatable {
    let major: Int
    let minor: Int

    /// The first "major.minor" of a text: "Python 3.9.6", "3.11".
    init?(_ text: String) {
        let pieces = text.split(whereSeparator: { !$0.isNumber })
        guard pieces.count >= 2, let major = Int(pieces[0]), let minor = Int(pieces[1]) else {
            return nil
        }
        self.major = major
        self.minor = minor
    }

    /// The engine runs on Python 3.9 or later, as the kit says.
    var accepted: Bool {
        major >= 4 || (major == 3 && minor >= 9)
    }
}

/// Where the Python of the engine may be, in the order of the choices. One is kept only when it says
/// 3.9 or later. `needsTools`: `/usr/bin/python3` is Apple's shim, which opens a dialog of the system
/// to install its command line tools when there are none: it is tried only when they are there.
struct PythonCandidate: Equatable {
    let path: String
    let needsTools: Bool
}

enum PythonFinder {
    static let toolQuestion = "/usr/bin/xcode-select"

    static func candidates(bundle: URL) -> [PythonCandidate] {
        let resources = bundle.appendingPathComponent("Contents/Resources").path
        return [
            PythonCandidate(path: resources + "/python/bin/python3", needsTools: false),
            PythonCandidate(path: "/usr/bin/python3", needsTools: true),
            PythonCandidate(path: "/opt/homebrew/bin/python3", needsTools: false),
            PythonCandidate(path: "/usr/local/bin/python3", needsTools: false),
            PythonCandidate(
                path: "/Library/Frameworks/Python.framework/Versions/Current/bin/python3",
                needsTools: false
            ),
        ]
    }

    /// The first candidate that is there and says 3.9 or later. `run` says what a program answers to
    /// `--version` ("" when it is not there); `toolsThere` says whether the command line tools are.
    static func pick(
        _ candidates: [PythonCandidate],
        run: (String) -> String,
        toolsThere: () -> Bool
    ) -> String? {
        for candidate in candidates where !candidate.needsTools || toolsThere() {
            if let version = Version(run(candidate.path)), version.accepted {
                return candidate.path
            }
        }
        return nil
    }

    /// The same, on this Mac.
    static func find(bundle: URL) -> String? {
        pick(candidates(bundle: bundle), run: says, toolsThere: commandLineTools)
    }

    private static func says(_ path: String) -> String {
        guard FileManager.default.isExecutableFile(atPath: path) else {
            return ""
        }
        let program = Process()
        program.executableURL = URL(fileURLWithPath: path)
        program.arguments = ["--version"]
        let out = Pipe()
        let err = Pipe()
        program.standardOutput = out
        program.standardError = err
        do {
            try program.run()
        } catch {
            return ""
        }
        let said = out.fileHandleForReading.readDataToEndOfFile()
        let complained = err.fileHandleForReading.readDataToEndOfFile()
        let text = said + complained
        program.waitUntilExit()
        return String(decoding: text, as: UTF8.self)
    }

    private static func commandLineTools() -> Bool {
        let program = Process()
        program.executableURL = URL(fileURLWithPath: toolQuestion)
        program.arguments = ["-p"]
        let out = Pipe()
        program.standardOutput = out
        do {
            try program.run()
        } catch {
            return false
        }
        _ = out.fileHandleForReading.readDataToEndOfFile()
        program.waitUntilExit()
        return program.terminationStatus == 0
    }
}

/// How the engine is started.
struct EnginePlan: Equatable {
    enum Missing: Error {
        case kit
        case python
    }

    var executable: String
    var arguments: [String]

    static let override = "DTV_INSTALLER_ENGINE"
    static let program = "Contents/Resources/kit/darwin-pi5-install"
    static let command = "serve"
    /// Nothing of the user's own Python (`-I`: no PYTHONPATH, no site of theirs), no file written in
    /// the application (`-B`), and each line as it is written, in UTF-8.
    static let options = ["-I", "-B", "-u", "-X", "utf8"]

    /// `DTV_INSTALLER_ENGINE` replaces the engine: the fake one, for a window under test. Without
    /// it, the kit's program with the Python that was found. What is missing is said, the kit first.
    static func make(
        bundle: URL,
        environment: [String: String],
        python: String?
    ) -> Result<EnginePlan, Missing> {
        let given = (environment[override] ?? "").trimmingCharacters(in: .whitespaces)
        let manager = FileManager.default
        if given.isEmpty {
            let kit = bundle.appendingPathComponent(program).path
            guard manager.fileExists(atPath: kit) else {
                return .failure(.kit)
            }
            guard let python else {
                return .failure(.python)
            }
            return .success(EnginePlan(executable: python, arguments: options + [kit, command]))
        }
        if manager.isExecutableFile(atPath: given) {
            return .success(EnginePlan(executable: given, arguments: [command]))
        }
        // A program that is not executable: a file of Python, run with the Python that was found.
        guard manager.fileExists(atPath: given), let python else {
            return .failure(.python)
        }
        return .success(EnginePlan(executable: python, arguments: options + [given, command]))
    }
}

/// Says whether the work of the engine is going on, from the lines that pass: from the answer that
/// accepts a `start` to the `finished` that ends it. The window is closed with a question then.
struct EngineWatcher {
    private(set) var working = false
    private var starting: Set<Int> = []

    /// A line on its way to the engine. Says whether `working` changed.
    mutating func sent(_ object: [String: Any]) -> Bool {
        if object["do"] as? String == "start", let id = Self.identifier(object) {
            starting.insert(id)
        }
        return false
    }

    /// A line from the engine. Says whether `working` changed.
    mutating func received(_ object: [String: Any]) -> Bool {
        if object["event"] as? String == "finished", working {
            working = false
            return true
        }
        if object["ok"] as? Bool == true, let id = Self.identifier(object), starting.remove(id) != nil {
            working = true
            return true
        }
        return false
    }

    /// The engine ended: nothing goes on any more. Says whether `working` changed.
    mutating func ended() -> Bool {
        starting = []
        guard working else {
            return false
        }
        working = false
        return true
    }

    private static func identifier(_ object: [String: Any]) -> Int? {
        guard let number = object["id"] as? NSNumber else {
            return nil
        }
        return number.intValue
    }
}
