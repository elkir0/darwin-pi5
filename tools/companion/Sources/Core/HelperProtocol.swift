// HelperProtocol.swift: XPC protocol and wire error encoding between the app and the helper.
// SPDX-License-Identifier: MIT
import Foundation

public let companionMachServiceName = "org.darwin-pi5.companion"
public let companionCataloguePath = "/usr/local/libexec/dtv/services.tsv"
public let companionBootNotePath = "/var/run/org.darwin-pi5.companion.plist"
public let companionHelperVersion = "1"

@objc public protocol CompanionHelperProtocol {
    func set(groups: [String], active: Bool, reply: @escaping (NSString?) -> Void)
    func bootNote(reply: @escaping (NSData?) -> Void)
    func version(reply: @escaping (NSString) -> Void)
}

extension CompanionError {
    private static let noCataloguePrefix = "noCatalogue:"
    private static let noHelperPrefix = "noHelper:"
    private static let notAllowedPrefix = "notAllowed:"
    private static let refusedPrefix = "refused:"

    public var wireString: String {
        switch self {
        case .noCatalogue(let reason):
            return Self.noCataloguePrefix + reason
        case .noHelper:
            return Self.noHelperPrefix
        case .notAllowed:
            return Self.notAllowedPrefix
        case .refused(let reason):
            return Self.refusedPrefix + reason
        }
    }

    public static func fromWire(_ value: String) -> CompanionError {
        if value.hasPrefix(noCataloguePrefix) {
            return .noCatalogue(String(value.dropFirst(noCataloguePrefix.count)))
        }
        if value == "noHelper" || value.hasPrefix(noHelperPrefix) {
            return .noHelper
        }
        if value == "notAllowed" || value.hasPrefix(notAllowedPrefix) {
            return .notAllowed
        }
        if value.hasPrefix(refusedPrefix) {
            return .refused(String(value.dropFirst(refusedPrefix.count)))
        }
        return .refused(value)
    }
}
