// Shell.swift: the words of the shell itself (its menus, its question before the end), from the
// words of the window. The language is the one macOS chose for this application.
// SPDX-License-Identifier: MIT
import Foundation

enum Shell {
    private static let languages = ["fr", "en"]

    private static let tables: [String: [String: String]] = {
        var tables = [String: [String: String]]()
        for language in languages {
            let file = Bundle.main.url(
                forResource: language,
                withExtension: "json",
                subdirectory: "ui/words"
            )
            guard let file, let data = try? Data(contentsOf: file),
                let table = try? JSONSerialization.jsonObject(with: data) as? [String: String]
            else {
                continue
            }
            tables[language] = table
        }
        return tables
    }()

    /// The language of the words: French or English, as macOS chose for this application.
    static var language: String {
        let chosen = Bundle.main.preferredLocalizations.first ?? "en"
        return languages.contains(chosen) ? chosen : "en"
    }

    static func text(_ key: String) -> String {
        tables[language]?[key] ?? tables["en"]?[key] ?? key
    }
}
