// Options.swift: the words after the program's name, for trials only (tools/companion/README.md).
// SPDX-License-Identifier: MIT
import Foundation

/// The made-up states of `--snapshot`.
enum MadeUpState: String, CaseIterable { case fast, full, custom, readonly }

struct Options {
    static let usage = """
        usage: PiCompanion [--demo] [--catalogue FILE] [--lang en|fr]
               PiCompanion --snapshot FILE.png [--state fast|full|custom|readonly] [--dark] [--lang en|fr]
                           [--size WxH] [--catalogue FILE]
        """

    var demo = false
    var snapshot: String?
    var state = MadeUpState.custom
    var dark = false
    var language: String?
    var size = CGSize(width: Layout.width, height: Layout.height)
    var catalogue: String?

    struct Wrong: Error { let words: String }

    /// What the program was started with; a wrong option is said, and ends it.
    static let current: Options = {
        do {
            return try Options(Array(CommandLine.arguments.dropFirst()))
        } catch {
            leave((error as? Wrong)?.words ?? "\(error)", usage: true)
        }
    }()

    static func leave(_ words: String, usage: Bool = false) -> Never {
        FileHandle.standardError.write(Data("PiCompanion: \(words)\n\(usage ? Self.usage + "\n" : "")".utf8))
        exit(usage ? 64 : 1)
    }

    /// Words with one dash, or none, are macOS's own (`-AppleLanguages (fr)`): left alone.
    init(_ arguments: [String]) throws {
        var rest = arguments[...]
        func value(of option: String) throws -> String {
            guard let value = rest.popFirst(), !value.hasPrefix("--") else {
                throw Wrong(words: "\(option) wants a value")
            }
            return value
        }
        while let option = rest.popFirst() {
            switch option {
            case "--demo": demo = true
            case "--dark": dark = true
            case "--snapshot": snapshot = try value(of: option)
            case "--catalogue": catalogue = try value(of: option)
            case "--state":
                guard let state = MadeUpState(rawValue: try value(of: option)) else {
                    throw Wrong(words: "--state is one of fast, full, custom, readonly")
                }
                self.state = state
            case "--lang":
                let language = try value(of: option)
                guard ["en", "fr"].contains(language) else { throw Wrong(words: "--lang is en or fr") }
                self.language = language
            case "--size":
                let sides = try value(of: option).split(separator: "x").compactMap { Int($0) }
                guard sides.count == 2, sides.allSatisfy({ (100...4000).contains($0) }) else {
                    throw Wrong(words: "--size is WIDTHxHEIGHT, in points")
                }
                size = CGSize(width: sides[0], height: sides[1])
            default:
                if option.hasPrefix("--") { throw Wrong(words: "unknown option \(option)") }
            }
        }
    }

    /// The list for the made-up control: the one named, else the Pi's, else the one of the source tree around
    /// this program.
    func catalogueText() throws -> String {
        var candidates = [URL(fileURLWithPath: "/usr/local/libexec/dtv/services.tsv")]
        var folder = Bundle.main.bundleURL.resolvingSymlinksInPath()
        while folder.path != "/" {
            folder.deleteLastPathComponent()
            candidates.append(folder.appendingPathComponent("tools/guest-update/services.tsv"))
        }
        if let catalogue { candidates = [URL(fileURLWithPath: catalogue)] }
        let files = FileManager.default
        guard let found = candidates.first(where: { files.isReadableFile(atPath: $0.path) }) else {
            throw Wrong(words: "no services.tsv: name one with --catalogue")
        }
        return try String(contentsOf: found, encoding: .utf8)
    }
}
