// window_host.swift: host-side unit tests for the shell of the window (tools/window/mac/Core.swift):
// the lines of the engine cut whole, the Python that may start it, how it is started, whether its
// work is going on. Compiled with Core.swift alone: no window, no AppKit.
// SPDX-License-Identifier: MIT
import Foundation

private struct TestFailure: Error, CustomStringConvertible {
	let description: String
}

private func check(_ condition: Bool, _ message: String, line: Int = #line) throws {
	if !condition {
		throw TestFailure(description: "line \(line): \(message)")
	}
}

private func same<T: Equatable>(_ got: T, _ wanted: T, _ what: String, line: Int = #line) throws {
	try check(got == wanted, "\(what): got \(got), wanted \(wanted)", line: line)
}

private func failure(_ result: Result<EnginePlan, EnginePlan.Missing>) throws -> EnginePlan.Missing {
	guard case .failure(let missing) = result else {
		throw TestFailure(description: "expected a failure, got \(result)")
	}
	return missing
}

private func plan(_ result: Result<EnginePlan, EnginePlan.Missing>) throws -> EnginePlan {
	guard case .success(let made) = result else {
		throw TestFailure(description: "expected a plan, got \(result)")
	}
	return made
}

private func testLineSplitter() throws {
	// A line comes in pieces: it is given whole, or it waits.
	var splitter = LineSplitter()
	try same(splitter.feed(Data("{\"id\":1".utf8)), [], "a piece without an end")
	try same(splitter.feed(Data("}\n{\"id\":2".utf8)), ["{\"id\":1}"], "the first line, whole")
	try same(splitter.feed(Data("}\r\n".utf8)), ["{\"id\":2}"], "a line, its \\r dropped")
	try same(splitter.feed(Data("last".utf8)), [], "the last line waits")
	try same(splitter.finish(), ["last"], "the last line at the end of the pipe")
	try same(splitter.finish(), [], "nothing more")

	// A character of two bytes cut in two: the text is still right.
	var cut = LineSplitter()
	let bytes = Data("é\n".utf8)
	try same(cut.feed(bytes.prefix(2)), [], "the first byte of the character")
	try same(cut.feed(bytes.suffix(1)), ["é"], "the second byte, and the end")

	// Nothing, then empty lines.
	var empty = LineSplitter()
	try same(empty.feed(Data()), [], "nothing")
	try same(empty.feed(Data("\n\n".utf8)), ["", ""], "two empty lines")
	try same(empty.finish(), [], "nothing at the end")

	// A line over the longest is thrown away up to its end; the next one is kept.
	var long = LineSplitter(longest: 8)
	try same(long.feed(Data("0123456789".utf8)), [], "too long already: thrown away")
	try same(long.feed(Data("abc\nok\n".utf8)), ["ok"], "its end is skipped, the next line is kept")
	// Too long with its end in the same piece.
	var closed = LineSplitter(longest: 4)
	try same(closed.feed(Data("012345\nx\n".utf8)), ["x"], "a whole line that is too long")
	// The last line, too long: nothing.
	var tail = LineSplitter(longest: 4)
	try same(tail.feed(Data("0123456789".utf8)), [], "a last line too long")
	try same(tail.finish(), [], "nothing")

	// Many lines in one piece, a line of a megabyte that is allowed.
	var many = LineSplitter()
	var text = ""
	for number in 0..<500 {
		text += "{\"n\":\(number)}\n"
	}
	try same(many.feed(Data(text.utf8)).count, 500, "five hundred lines in one piece")
	let allowed = String(repeating: "a", count: 1 << 20)
	try same(many.feed(Data(allowed.utf8)), [], "a line of a mebibyte waits")
	try same(many.feed(Data("\n".utf8)), [allowed], "and is given whole")
}

private func testVersions() throws {
	try same(Version("Python 3.9.6\n")?.minor, 9, "the minor of Apple's answer")
	try same(Version("Python 3.9.6\n")?.major, 3, "the major")
	try same(Version("3.11")?.minor, 11, "what `--version` says in short")
	try check(Version("Python 3.9.6")!.accepted, "3.9 is accepted")
	try check(Version("Python 3.14.1")!.accepted, "3.14 is accepted")
	try check(Version("Python 4.0")!.accepted, "4 is accepted")
	try check(!Version("Python 3.8.9")!.accepted, "3.8 is refused")
	try check(Version("Python 2.7.16").map { !$0.accepted } == true, "2.7 is refused")
	try same(Version("nothing"), nil, "no version in that")
	try same(Version(""), nil, "nothing at all")
}

private func testPythonFinder() throws {
	let bundle = URL(fileURLWithPath: "/Applications/Installer.app")
	let candidates = PythonFinder.candidates(bundle: bundle)
	try same(
		candidates.map(\.path),
		[
			"/Applications/Installer.app/Contents/Resources/python/bin/python3",
			"/usr/bin/python3",
			"/opt/homebrew/bin/python3",
			"/usr/local/bin/python3",
			"/Library/Frameworks/Python.framework/Versions/Current/bin/python3",
		],
		"the order of the choices"
	)
	try same(candidates.filter(\.needsTools).map(\.path), ["/usr/bin/python3"], "only Apple's shim")
	let said = [
		"/usr/bin/python3": "Python 3.9.6",
		"/opt/homebrew/bin/python3": "Python 3.14.1",
		"/usr/local/bin/python3": "Python 3.12.0",
	]
	// Nothing in the bundle, Apple's says 3.9: it is taken.
	try same(
		PythonFinder.pick(candidates, run: { said[$0] ?? "" }, toolsThere: { true }),
		"/usr/bin/python3",
		"the first accepted, in order"
	)
	// Without the command line tools, Apple's shim is never run: it would open a dialog.
	var asked: [String] = []
	try same(
		PythonFinder.pick(
			candidates,
			run: { asked.append($0); return said[$0] ?? "" },
			toolsThere: { false }
		),
		"/opt/homebrew/bin/python3",
		"the next one"
	)
	try same(asked, [candidates[0].path, "/opt/homebrew/bin/python3"], "Apple's shim was not run")
	// The one of the bundle wins when it is 3.9.
	try same(
		PythonFinder.pick(
			candidates,
			run: { $0 == candidates[0].path ? "3.9.0" : "Python 3.14.1" },
			toolsThere: { true }
		),
		candidates[0].path,
		"the bundle first"
	)
	// Too old everywhere: nothing.
	try same(
		PythonFinder.pick(candidates, run: { _ in "Python 3.8.2" }, toolsThere: { true }),
		nil,
		"nothing accepted"
	)
	// Nothing there at all: nothing, and nothing asked of Apple's shim without the tools.
	try same(
		PythonFinder.pick(candidates, run: { _ in "" }, toolsThere: { false }),
		nil,
		"nothing there"
	)
}

private func testEnginePlan() throws {
	let bundle = URL(fileURLWithPath: "/Applications/Installer.app")
	// The kit is not there: said first, even without a Python.
	try same(
		try failure(EnginePlan.make(bundle: bundle, environment: [:], python: nil)),
		.kit,
		"no kit"
	)
	try same(
		try failure(EnginePlan.make(bundle: bundle, environment: [:], python: "/usr/bin/python3")),
		.kit,
		"no kit, with a Python"
	)
	// A bundle with the kit.
	let folder = FileManager.default.temporaryDirectory.appendingPathComponent("plan-\(UUID().uuidString)")
	defer { try? FileManager.default.removeItem(at: folder) }
	let made = folder.appendingPathComponent("Installer.app")
	let kit = made.appendingPathComponent(EnginePlan.program)
	try FileManager.default.createDirectory(
		at: kit.deletingLastPathComponent(),
		withIntermediateDirectories: true
	)
	try Data("#!/usr/bin/env python3\n".utf8).write(to: kit)
	try same(
		try failure(EnginePlan.make(bundle: made, environment: [:], python: nil)),
		.python,
		"no Python"
	)
	try same(
		try plan(EnginePlan.make(bundle: made, environment: [:], python: "/usr/bin/python3")),
		EnginePlan(executable: "/usr/bin/python3", arguments: EnginePlan.options + [kit.path, "serve"]),
		"the kit's program with the Python found"
	)
	// The override: a program.
	let program = folder.appendingPathComponent("fake-engine")
	try Data("#!/bin/sh\n".utf8).write(to: program)
	try FileManager.default.setAttributes([.posixPermissions: 0o755], ofItemAtPath: program.path)
	try same(
		try plan(EnginePlan.make(
			bundle: made,
			environment: [EnginePlan.override: "  \(program.path)  "],
			python: nil
		)),
		EnginePlan(executable: program.path, arguments: ["serve"]),
		"the override, a program, found even without a Python"
	)
	// The override: a file of Python that is not executable, run with the Python that was found.
	let script = folder.appendingPathComponent("fake_engine.py")
	try Data("print('hi')\n".utf8).write(to: script)
	try same(
		try plan(EnginePlan.make(
			bundle: made,
			environment: [EnginePlan.override: script.path],
			python: "/usr/bin/python3"
		)),
		EnginePlan(executable: "/usr/bin/python3", arguments: EnginePlan.options + [script.path, "serve"]),
		"the override, a script"
	)
	try same(
		try failure(EnginePlan.make(
			bundle: made,
			environment: [EnginePlan.override: script.path],
			python: nil
		)),
		.python,
		"a script without a Python"
	)
	try same(
		try failure(EnginePlan.make(
			bundle: bundle,
			environment: [EnginePlan.override: folder.appendingPathComponent("elsewhere").path],
			python: nil
		)),
		.python,
		"an override that is not there"
	)
	// A blank override is none.
	try same(
		try failure(EnginePlan.make(bundle: bundle, environment: [EnginePlan.override: " "], python: nil)),
		.kit,
		"a blank override"
	)
}

private func testEngineWatcher() throws {
	var watcher = EngineWatcher()
	try check(!watcher.working, "nothing goes on at the start")
	// A start that is refused: nothing goes on.
	try same(watcher.sent(["id": 7, "do": "start"]), false, "a request changes nothing")
	try same(watcher.received(["id": 7, "ok": false, "error": ["key": "settings"]]), false, "refused")
	try check(!watcher.working, "no work after a refusal")
	// A start that is accepted: the work goes on until `finished`.
	try same(watcher.sent(["id": 8, "do": "start"]), false, "the request")
	try same(watcher.received(["id": 8, "ok": true, "result": ["stages": []]]), true, "the work begins")
	try check(watcher.working, "the work goes on")
	try same(watcher.received(["event": "stage", "key": "write"]), false, "a stage changes nothing")
	try same(watcher.received(["id": 9, "ok": true, "result": [:]]), false, "another answer")
	try check(watcher.working, "the work still goes on")
	try same(watcher.received(["event": "finished", "ok": true, "target": [:], "seconds": 5]), true, "the end")
	try check(!watcher.working, "nothing goes on after the end")
	try same(watcher.received(["event": "finished", "ok": false, "error": ["key": "stopped"]]), false, "a second end")
	// The requests of the shell itself (an id far away) and a line without a number: not a start.
	try same(watcher.sent(["id": 1_000_000_000, "do": "stop"]), false, "the shell's stop")
	try same(watcher.received(["id": 1_000_000_000, "ok": true, "result": [:]]), false, "its answer")
	try same(watcher.sent(["id": "ten", "do": "start"]), false, "an id that is not a number")
	try same(watcher.received(["id": 10, "ok": true]), false, "no start with that id")
	// The engine ends while the work goes on.
	try same(watcher.sent(["id": 10, "do": "start"]), false, "another start")
	try same(watcher.received(["id": 10, "ok": true]), true, "accepted")
	try same(watcher.ended(), true, "the engine ended")
	try check(!watcher.working, "nothing goes on")
	try same(watcher.ended(), false, "already ended")
	// A start sent, the engine ends before the answer: the id is forgotten.
	try same(watcher.sent(["id": 11, "do": "start"]), false, "a start")
	try same(watcher.ended(), false, "ended before the answer")
	try same(watcher.received(["id": 11, "ok": true]), false, "a late answer is not a start")
	// The id as JSON gives it: a double.
	try same(watcher.sent(["id": 3.0, "do": "start"]), false, "a start with a double")
	try same(watcher.received(["id": 3, "ok": true]), true, "the same id as a whole number")
}

@main
struct WindowHostTests {
	static func main() {
		do {
			try testLineSplitter()
			try testVersions()
			try testPythonFinder()
			try testEnginePlan()
			try testEngineWatcher()
			print("window_host: all tests passed")
		} catch {
			fputs("window_host: FAILED: \(error)\n", stderr)
			Darwin.exit(1)
		}
	}
}
