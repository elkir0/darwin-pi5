// Words.swift: the words of the window, from Localizable.strings (en, fr).
// SPDX-License-Identifier: MIT
import Foundation

enum Words {
    /// `--lang` chooses for a picture; otherwise macOS does, as for any application.
    private static let bundle: Bundle = {
        guard let language = Options.current.language,
            let path = Bundle.main.path(forResource: language, ofType: "lproj")
        else { return .main }
        return Bundle(path: path) ?? .main
    }()

    /// For the numbers: the language of the words, not the region of the machine.
    static let locale = Locale(
        identifier: Options.current.language ?? Bundle.main.preferredLocalizations.first ?? "en"
    )

    static func text(_ key: String) -> String {
        bundle.localizedString(forKey: key, value: nil, table: nil)
    }

    static func text(_ key: String, _ values: any CVarArg...) -> String {
        String(format: text(key), locale: locale, arguments: values)
    }

    /// A word of a group. A group this window does not know yet has none: nil, never a raw key.
    static func known(_ key: String) -> String? {
        let words = bundle.localizedString(forKey: key, value: "", table: nil)
        return words.isEmpty || words == key ? nil : words
    }

    static func memory(_ bytes: UInt64) -> String {
        Int64(clamping: bytes).formatted(.byteCount(style: .memory, allowedUnits: [.mb, .gb]).locale(locale))
    }
}
