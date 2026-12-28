// InstallerWindow.swift: the window: a page of ui/ in a WKWebView, the engine behind it, and the
// bridge of the contract between the two. Nothing is navigated to but the page of the bundle.
// SPDX-License-Identifier: MIT
import AppKit
import WebKit

final class InstallerWindow: NSObject, NSWindowDelegate, WKNavigationDelegate, WKUIDelegate {
    static let size = NSSize(width: 900, height: 640)
    static let least = NSSize(width: 760, height: 560)

    /// What the shell puts in the page before it is read: the window's `send` of the contract.
    static let listening = """
    window.shell = window.shell || {};
    window.shell.send = function (object) { window.webkit.messageHandlers.shell.postMessage(object); };
    """

    let window: NSWindow
    let webView: WKWebView
    private let bridge = Bridge()
    private(set) var link: EngineLink?
    private(set) var watcher = EngineWatcher()
    private var page: URL
    private var engineStarted = false
    /// What the page asked before the engine was there: it asks as soon as it is read, and the
    /// engine starts when the page is whole.
    private var waiting: [[String: Any]] = []
    private var activity: NSObjectProtocol?
    /// The question of the end was answered with "stop": the window is not asked again.
    private(set) var stopping = false

    override init() {
        let configuration = WKWebViewConfiguration()
        configuration.userContentController.add(bridge, name: "shell")
        let script = WKUserScript(
            source: Self.listening,
            injectionTime: .atDocumentStart,
            forMainFrameOnly: true
        )
        configuration.userContentController.addUserScript(script)
        configuration.defaultWebpagePreferences.allowsContentJavaScript = true
        configuration.preferences.javaScriptCanOpenWindowsAutomatically = false
        webView = WKWebView(frame: NSRect(origin: .zero, size: Self.size), configuration: configuration)
        webView.autoresizingMask = [.width, .height]
        webView.allowsMagnification = true
        let name = Bundle.main.object(forInfoDictionaryKey: "CFBundleName") as? String
        window = NSWindow(
            contentRect: NSRect(origin: .zero, size: Self.size),
            styleMask: [.titled, .closable, .miniaturizable, .resizable],
            backing: .buffered,
            defer: false
        )
        window.title = name ?? "darwin-pi5 Installer"
        window.contentMinSize = Self.least
        window.isReleasedWhenClosed = false
        window.contentView = webView
        window.center()
        page = Bundle.main.url(forResource: "index", withExtension: "html", subdirectory: "ui")
            ?? Bundle.main.bundleURL.appendingPathComponent("Contents/Resources/ui/index.html")
        super.init()
        window.delegate = self
        webView.navigationDelegate = self
        webView.uiDelegate = self
        bridge.owner = self
    }

    func show() {
        window.makeKeyAndOrderFront(nil)
        window.makeFirstResponder(webView)
        webView.loadFileURL(page, allowingReadAccessTo: page.deletingLastPathComponent())
    }

    // ---- the engine ----------------------------------------------------------------------

    private func startEngine() {
        let bundle = Bundle.main.bundleURL
        let environment = ProcessInfo.processInfo.environment
        let python = PythonFinder.find(bundle: bundle)
        switch EnginePlan.make(bundle: bundle, environment: environment, python: python) {
        case .failure(let missing):
            showMissing(missing == .kit ? "no-kit" : "no-python")
        case .success(let plan):
            let link = EngineLink(plan: plan, environment: environment)
            link.onLine = { [weak self] object in
                self?.received(object)
            }
            link.onGone = { [weak self] code in
                guard let self else {
                    return
                }
                if self.watcher.ended() {
                    self.updateSleep()
                }
                self.received(["event": "engine-gone", "code": code])
            }
            self.link = link
            do {
                try link.start()
            } catch {
                self.link = nil
                showMissing("no-start")
                return
            }
            let asked = waiting
            waiting = []
            asked.forEach(link.send)
        }
    }

    /// The page of the window for an engine that cannot be started, in the language of the system.
    private func showMissing(_ why: String) {
        guard let base = Bundle.main.url(forResource: "missing", withExtension: "html", subdirectory: "ui")
        else {
            return
        }
        var components = URLComponents(url: base, resolvingAgainstBaseURL: false)!
        components.queryItems = [
            URLQueryItem(name: "why", value: why),
            URLQueryItem(name: "lang", value: Shell.language),
        ]
        page = base
        guard let url = components.url else {
            return
        }
        webView.loadFileURL(url, allowingReadAccessTo: base.deletingLastPathComponent())
    }

    private func received(_ object: [String: Any]) {
        if watcher.received(object) {
            updateSleep()
        }
        deliver(object)
    }

    /// A line to the page, as an object: `window.shell.receive(object)`.
    private func deliver(_ object: [String: Any]) {
        webView.callAsyncJavaScript(
            "window.shell.receive(line)",
            arguments: ["line": object],
            in: nil,
            in: .page
        ) { (_: Result<Any, Error>) in
            // a page that is gone is not told
        }
    }

    /// While the work goes on, the Mac does not sleep.
    private func updateSleep() {
        if watcher.working, activity == nil {
            activity = ProcessInfo.processInfo.beginActivity(
                options: [.idleSystemSleepDisabled, .suddenTerminationDisabled],
                reason: "The installer makes a disk"
            )
        } else if !watcher.working, let activity {
            ProcessInfo.processInfo.endActivity(activity)
            self.activity = nil
        }
    }

    // ---- what the page sends -------------------------------------------------------------

    func sent(_ object: [String: Any]) {
        let what = object["do"] as? String ?? ""
        switch what {
        case "shell.pick-image":
            Panels.pickImage(in: window) { [weak self] path in
                self?.answered(object, path: path)
            }
        case "shell.pick-save":
            let name = object["name"] as? String ?? "darwin-pi5.img"
            Panels.pickSave(named: name, in: window) { [weak self] path in
                self?.answered(object, path: path)
            }
        case "shell.open":
            Panels.open(object["what"] as? String ?? "")
        default:
            _ = watcher.sent(object)
            if let link {
                link.send(object)
            } else if !engineStarted {
                waiting.append(object)
            } else {
                let error: [String: Any] = [
                    "key": "no-engine", "text": "the engine is not here", "hint": "", "code": 1,
                ]
                deliver(answer(object, to: ["ok": false, "error": error]))
            }
        }
    }

    private func answered(_ request: [String: Any], path: String?) {
        deliver(answer(request, to: ["path": path ?? NSNull()]))
    }

    private func answer(_ request: [String: Any], to fields: [String: Any]) -> [String: Any] {
        var line = fields
        if let id = request["id"] {
            line["id"] = id
        }
        return line
    }

    // ---- the end ---------------------------------------------------------------------------

    /// Before the window closes: the question when the work goes on. False: it stays open.
    func windowShouldClose(_ sender: NSWindow) -> Bool {
        prepareToQuit()
    }

    /// Before the application ends: the question when the work goes on, once. False: it stays.
    func prepareToQuit() -> Bool {
        if watcher.working && !stopping {
            guard askToStop() else {
                return false
            }
            stopping = true
        }
        return true
    }

    private func askToStop() -> Bool {
        let alert = NSAlert()
        alert.alertStyle = .warning
        alert.messageText = Shell.text("quit.title")
        alert.informativeText = Shell.text("quit.body")
        alert.addButton(withTitle: Shell.text("nav.cancel"))
        alert.addButton(withTitle: Shell.text("quit.stop"))
        return alert.runModal() == .alertSecondButtonReturn
    }

    // ---- the text of the page ----------------------------------------------------------------

    func zoom(by factor: CGFloat) {
        webView.pageZoom = min(3, max(0.5, webView.pageZoom * factor))
    }

    func actualSize() {
        webView.pageZoom = 1
    }

    // ---- the navigation ------------------------------------------------------------------------

    func webView(
        _ webView: WKWebView,
        decidePolicyFor action: WKNavigationAction,
        decisionHandler: @escaping (WKNavigationActionPolicy) -> Void
    ) {
        let mainFrame = action.targetFrame?.isMainFrame ?? true
        let url = action.request.url
        let allowed = url.map { Self.allowed($0, page: page) } == true
        decisionHandler(mainFrame && allowed ? .allow : .cancel)
    }

    func webView(
        _ webView: WKWebView,
        decidePolicyFor response: WKNavigationResponse,
        decisionHandler: @escaping (WKNavigationResponsePolicy) -> Void
    ) {
        // A page of the bundle is HTML: anything else is not shown.
        let type = response.response.mimeType ?? "text/html"
        decisionHandler(response.isForMainFrame && !Self.isPage(type) ? .cancel : .allow)
    }

    private static func isPage(_ type: String) -> Bool {
        ["text/html", "application/xhtml+xml", "application/xml", "text/xml"].contains(type)
    }

    /// Only the page of the bundle, as it was loaded: a file beside it, with the same path.
    private static func allowed(_ url: URL, page: URL) -> Bool {
        url.scheme == "file" && url.path == page.path
    }

    func webView(_ webView: WKWebView, didFinish navigation: WKNavigation!) {
        // The engine waits for the page: nothing it says is lost.
        guard !engineStarted, webView.url?.lastPathComponent == "index.html" else {
            return
        }
        engineStarted = true
        startEngine()
    }

    func webView(
        _ webView: WKWebView,
        createWebViewWith configuration: WKWebViewConfiguration,
        for action: WKNavigationAction,
        windowFeatures: WKWindowFeatures
    ) -> WKWebView? {
        nil // no other window
    }

    // The page asks its questions in its own dialogs: nothing of JavaScript's is shown.
    func webView(
        _ webView: WKWebView,
        runJavaScriptAlertPanelWithMessage message: String,
        initiatedByFrame frame: WKFrameInfo,
        completionHandler: @escaping () -> Void
    ) {
        completionHandler()
    }

    func webView(
        _ webView: WKWebView,
        runJavaScriptConfirmPanelWithMessage message: String,
        initiatedByFrame frame: WKFrameInfo,
        completionHandler: @escaping (Bool) -> Void
    ) {
        completionHandler(false)
    }

    func webView(
        _ webView: WKWebView,
        runJavaScriptTextInputPanelWithPrompt prompt: String,
        defaultText: String?,
        initiatedByFrame frame: WKFrameInfo,
        completionHandler: @escaping (String?) -> Void
    ) {
        completionHandler(nil)
    }
}

/// What the page sends to `window.shell.send`: handed to the window, which holds it weakly.
final class Bridge: NSObject, WKScriptMessageHandler {
    weak var owner: InstallerWindow?

    func userContentController(_ controller: WKUserContentController, didReceive message: WKScriptMessage) {
        guard message.name == "shell", let object = message.body as? [String: Any] else {
            return
        }
        owner?.sent(object)
    }
}
