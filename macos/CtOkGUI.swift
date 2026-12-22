import SwiftUI
import AppKit
import Security
import Foundation
import UniformTypeIdentifiers

// CtOkGUI — SwiftUI frontend for ctok, built as libctok_gui.dylib and
// dlopen'd by `ctok gui` (or the CtOk.app launcher). Never loaded during
// normal CLI use, so no GUI appears unless explicitly invoked.

// MARK: - entry point

@_cdecl("ctok_gui_main")
public func ctok_gui_main() -> Int32 {
    let app = NSApplication.shared
    app.setActivationPolicy(.regular)

    let win = NSWindow(
        contentRect: NSRect(x: 0, y: 0, width: 880, height: 620),
        styleMask: [.titled, .closable, .miniaturizable, .resizable, .fullSizeContentView],
        backing: .buffered, defer: false)
    win.title = "CtOk"
    win.titlebarAppearsTransparent = true
    win.toolbarStyle = .unified
    win.contentView = NSHostingView(rootView: RootView())
    win.center()
    win.makeKeyAndOrderFront(nil)
    app.activate(ignoringOtherApps: true)
    app.run()
    return 0
}

// MARK: - command runner

enum Cmd {
    struct Result {
        var code: Int32 = -1
        var out = ""
        var err = ""
    }

    private final class Box: @unchecked Sendable {
        private var d = Data()
        private let l = NSLock()
        func add(_ x: Data) { l.lock(); d.append(x); l.unlock() }
        func str() -> String { l.lock(); defer { l.unlock() }; return String(data: d, encoding: .utf8) ?? "" }
    }

    static func run(_ path: String, _ args: [String], env extra: [String: String] = [:]) -> Result {
        let p = Process()
        p.executableURL = URL(fileURLWithPath: path)
        p.arguments = args
        var e = ProcessInfo.processInfo.environment
        for (k, v) in extra { e[k] = v }
        p.environment = e
        let op = Pipe(), ep = Pipe()
        p.standardOutput = op
        p.standardError = ep
        p.standardInput = FileHandle.nullDevice   // never let children prompt on our tty
        let ob = Box(), eb = Box()
        do { try p.run() } catch {
            return Result(code: -1, out: "", err: "\(error.localizedDescription)")
        }
        let g = DispatchGroup()
        g.enter(); DispatchQueue.global().async { ob.add(op.fileHandleForReading.readDataToEndOfFile()); g.leave() }
        g.enter(); DispatchQueue.global().async { eb.add(ep.fileHandleForReading.readDataToEndOfFile()); g.leave() }
        p.waitUntilExit()
        g.wait()
        return Result(code: p.terminationStatus, out: ob.str(), err: eb.str())
    }
}

// MARK: - keychain

enum Keychain {
    private static let service = "com.ctok.pool"
    private static let account = "passphrase"

    static func save(_ s: String) {
        let q: [String: Any] = [
            kSecClass as String: kSecClassGenericPassword,
            kSecAttrService as String: service,
            kSecAttrAccount as String: account,
        ]
        SecItemDelete(q as CFDictionary)
        var add = q
        add[kSecValueData as String] = Data(s.utf8)
        SecItemAdd(add as CFDictionary, nil)
    }

    static func read() -> String? {
        let q: [String: Any] = [
            kSecClass as String: kSecClassGenericPassword,
            kSecAttrService as String: service,
            kSecAttrAccount as String: account,
            kSecReturnData as String: true,
            kSecMatchLimit as String: kSecMatchLimitOne,
        ]
        var out: AnyObject?
        guard SecItemCopyMatching(q as CFDictionary, &out) == errSecSuccess,
              let d = out as? Data else { return nil }
        return String(data: d, encoding: .utf8)
    }

    static func delete() {
        let q: [String: Any] = [
            kSecClass as String: kSecClassGenericPassword,
            kSecAttrService as String: service,
            kSecAttrAccount as String: account,
        ]
        SecItemDelete(q as CFDictionary)
    }
}

// MARK: - models

struct AccountRow: Identifiable, Hashable {
    let id: Int
    var type = ""
    var label = ""
    var status = ""
    var plan = ""
    var models = ""
}

enum ProvState { case pending, running, ok, failed, skipped }

struct ProvStep: Identifiable {
    let id = UUID()
    var name: String
    var state: ProvState = .pending
    var log = ""
}

// MARK: - store

@MainActor
final class Store: ObservableObject {
    @Published var poolDir = ""
    @Published var unlocked = false
    @Published var poolExists = false
    @Published var proxyUp = false
    @Published var port = 8317
    @Published var accounts: [AccountRow] = []
    @Published var passphrase = ""
    @Published var saveToKeychain = true
    @Published var busy = false
    @Published var notice = ""
    @Published var activity: [String] = []
    @Published var steps: [ProvStep] = []
    @Published var provRunning = false
    @Published var selection = 0

    private var timer: Timer?
    private var triedKeychain = false
    private var lastListTick = 0

    var ctok: String? { Self.resolveCtOk() }

    static func resolveCtOk() -> String? {
        let fm = FileManager.default
        if let e = ProcessInfo.processInfo.environment["CTOK_BIN"], fm.isExecutableFile(atPath: e) { return e }
        if let exe = Bundle.main.executableURL {
            let sibling = exe.deletingLastPathComponent().appendingPathComponent("ctok").path
            if fm.isExecutableFile(atPath: sibling) { return sibling }
        }
        let home = NSHomeDirectory()
        for p in ["\(home)/.claude-pool/bin/ctok", "\(home)/.ctok/ctok"] {
            if fm.isExecutableFile(atPath: p) { return p }
        }
        return nil
    }

    func start() {
        refresh()
        timer?.invalidate()
        timer = Timer.scheduledTimer(withTimeInterval: 2.0, repeats: true) { [weak self] _ in
            Task { @MainActor in self?.tick() }
        }
    }

    private func tick() {
        refresh()
        lastListTick += 1
        refreshActivity()
    }

    // MARK: refresh

    func refresh() {
        guard let ctok else { notice = "ctok binary not found — use Setup to provision"; return }
        DispatchQueue.global().async { [weak self] in
            let st = Cmd.run(ctok, ["status"])
            let ls = Cmd.run(ctok, ["list"])
            DispatchQueue.main.async { self?.apply(status: st, list: ls) }
        }
    }

    private func apply(status st: Cmd.Result, list ls: Cmd.Result) {
        let text = st.out + st.err
        for line in text.split(separator: "\n") {
            let l = String(line)
            if l.hasPrefix("pool dir:") { poolDir = l.dropFirst(9).trimmingCharacters(in: .whitespaces) }
            if l.hasPrefix("unlocked:") { unlocked = l.contains("yes") }
            if l.hasPrefix("proxy :") {
                let rest = l.dropFirst("proxy :".count)
                proxyUp = rest.contains("running")
                let digits = rest.prefix(while: { $0.isNumber })
                if let n = Int(digits), n > 0 { port = n }
            }
        }
        poolExists = FileManager.default.fileExists(atPath: "\(poolDir)/pool.tok")
        accounts = Self.parseAccounts(ls.out.isEmpty ? st.out : ls.out)
        if !unlocked, !triedKeychain, poolExists, let saved = Keychain.read() {
            triedKeychain = true
            unlock(with: saved, silent: true)
        }
    }

    private static func parseAccounts(_ text: String) -> [AccountRow] {
        var rows: [AccountRow] = []
        // " 1. [agy   ] agy-cli                active     agy  plan=cli-acp models=8"
        let re = try? NSRegularExpression(pattern: #"^\s*(\d+)\.\s+\[([^\]]+)\]\s+(\S+)\s+(\S+)\s*(.*)$"#)
        let planRe = try? NSRegularExpression(pattern: #"plan=(\S+)"#)
        let modelRe = try? NSRegularExpression(pattern: #"models=(\d+)"#)
        for line in text.split(separator: "\n") {
            let l = String(line)
            guard let m = re?.firstMatch(in: l, range: NSRange(l.startIndex..., in: l)), m.numberOfRanges >= 5 else { continue }
            func g(_ i: Int) -> String {
                guard let r = Range(m.range(at: i), in: l) else { return "" }
                return String(l[r])
            }
            var row = AccountRow(id: Int(g(1)) ?? 0, type: g(2).trimmingCharacters(in: .whitespaces),
                                 label: g(3), status: g(4), plan: "", models: "")
            let rest = g(5)
            if !rest.isEmpty {
                if let r = planRe?.firstMatch(in: rest, range: NSRange(rest.startIndex..., in: rest)),
                   let rr = Range(r.range(at: 1), in: rest) { row.plan = String(rest[rr]) }
                if let r = modelRe?.firstMatch(in: rest, range: NSRange(rest.startIndex..., in: rest)),
                   let rr = Range(r.range(at: 1), in: rest) { row.models = String(rest[rr]) }
                if row.label.isEmpty { row.label = rest }
            }
            rows.append(row)
        }
        return rows.sorted { $0.id < $1.id }
    }

    // MARK: activity log tail

    private func refreshActivity() {
        guard selection == 1 else { return }   // only when Activity tab visible
        let path = "\(poolDir)/requests.log"
        activity = Self.tail(path, maxBytes: 192 * 1024, maxLines: 250)
    }

    static func tail(_ path: String, maxBytes: Int, maxLines: Int) -> [String] {
        guard let h = FileHandle(forReadingAtPath: path) else { return [] }
        defer { try? h.close() }
        let size = h.seekToEndOfFile()
        let start = size > UInt64(maxBytes) ? size - UInt64(maxBytes) : 0
        h.seek(toFileOffset: start)
        guard let d = try? h.readToEnd() else { return [] }
        var s = String(data: d, encoding: .utf8) ?? ""
        if start > 0, let r = s.firstIndex(of: "\n") { s = String(s[s.index(after: r)...]) }
        var lines = s.components(separatedBy: "\n")
        if lines.count > maxLines { lines = Array(lines.suffix(maxLines)) }
        return lines
    }

    // MARK: actions

    func unlock(with pass: String? = nil, silent: Bool = false) {
        guard let ctok, !busy else { return }
        let pass = pass ?? passphrase
        guard !pass.isEmpty else { if !silent { notice = "enter a passphrase" }; return }
        busy = true
        if !silent { notice = "unlocking…" }
        DispatchQueue.global().async { [weak self] in
            let r = Cmd.run(ctok, ["unlock"], env: ["CTOK_POOL_PASS": pass])
            DispatchQueue.main.async {
                guard let self else { return }
                self.busy = false
                if r.code == 0 {
                    if self.saveToKeychain { Keychain.save(pass) }
                    if !silent {
                        self.notice = self.poolExistsNow() ? "unlocked" : "pool created"
                        self.passphrase = ""
                    }
                    self.refresh()
                } else if !silent {
                    self.notice = "unlock failed: \(r.err.trimmingCharacters(in: .whitespacesAndNewlines))"
                } else {
                    Keychain.delete()
                }
            }
        }
    }

    private func poolExistsNow() -> Bool {
        FileManager.default.fileExists(atPath: "\(poolDir)/pool.tok")
    }

    func lockPool() {
        guard let ctok else { return }
        DispatchQueue.global().async { [weak self] in
            _ = Cmd.run(ctok, ["lock"])
            DispatchQueue.main.async { self?.refresh() }
        }
    }

    func refreshPool() {
        guard let ctok, unlocked else { return }
        busy = true
        DispatchQueue.global().async { [weak self] in
            let r = Cmd.run(ctok, ["refresh"])
            DispatchQueue.main.async {
                self?.busy = false
                self?.notice = r.code == 0 ? "pool refreshed" : "refresh failed: \(r.err.trimmingCharacters(in: .whitespacesAndNewlines))"
                self?.refresh()
            }
        }
    }

    private nonisolated var agentPlist: String { "\(NSHomeDirectory())/Library/LaunchAgents/com.ctok.serve.plist" }
    private nonisolated var agentLabel: String { "gui/\(getuid())/com.ctok.serve" }

    func startProxy() {
        guard let ctok, unlocked else { notice = "unlock the pool first"; return }
        busy = true
        DispatchQueue.global().async { [weak self] in
            let r: Cmd.Result
            if FileManager.default.fileExists(atPath: self?.agentPlist ?? "") {
                r = Cmd.run("/bin/launchctl", ["kickstart", "-k", self?.agentLabel ?? ""])
            } else {
                r = Cmd.run(ctok, ["serve", "--daemon"])
            }
            DispatchQueue.main.async {
                self?.busy = false
                self?.notice = r.code == 0 ? "proxy starting…" : "start failed: \(r.err.trimmingCharacters(in: .whitespacesAndNewlines))"
                self?.refresh()
            }
        }
    }

    func stopProxy() {
        busy = true
        DispatchQueue.global().async { [weak self] in
            let r: Cmd.Result
            if FileManager.default.fileExists(atPath: self?.agentPlist ?? "") {
                r = Cmd.run("/bin/launchctl", ["bootout", self?.agentLabel ?? ""])
            } else {
                r = Cmd.run("/usr/bin/pkill", ["-f", "ctok serve"])
            }
            DispatchQueue.main.async {
                self?.busy = false
                self?.notice = r.code == 0 ? "proxy stopped" : "stop: \(r.err.trimmingCharacters(in: .whitespacesAndNewlines))"
                self?.refresh()
            }
        }
    }

    func removeAccount(_ row: AccountRow) {
        guard let ctok else { return }
        DispatchQueue.global().async { [weak self] in
            _ = Cmd.run(ctok, ["remove", "\(row.id)"])
            DispatchQueue.main.async { self?.refresh() }
        }
    }

    func importTok() {
        guard let ctok else { return }
        let panel = NSOpenPanel()
        panel.allowedContentTypes = [UTType(filenameExtension: "tok") ?? .data]
        panel.allowsMultipleSelection = false
        panel.canChooseDirectories = false
        panel.message = "Choose a .tok export"
        guard panel.runModal() == .OK, let url = panel.url else { return }

        let alert = NSAlert()
        alert.messageText = "Pool passphrase"
        alert.informativeText = "Password for the .tok file (also becomes the pool passphrase)."
        let field = NSSecureTextField(frame: NSRect(x: 0, y: 0, width: 260, height: 24))
        alert.accessoryView = field
        alert.addButton(withTitle: "Import")
        alert.addButton(withTitle: "Cancel")
        guard alert.runModal() == .alertFirstButtonReturn, !field.stringValue.isEmpty else { return }

        busy = true
        notice = "importing…"
        let pass = field.stringValue
        DispatchQueue.global().async { [weak self] in
            let r = Cmd.run(ctok, ["import", url.path], env: ["CTOK_IMPORT_PASS": pass])
            DispatchQueue.main.async {
                guard let self else { return }
                self.busy = false
                self.notice = r.code == 0 ? "imported — proxy restarted" : "import failed: \(r.err.trimmingCharacters(in: .whitespacesAndNewlines))"
                if r.code == 0, self.saveToKeychain { Keychain.save(pass) }
                self.refresh()
            }
        }
    }

    // MARK: provisioning

    func provision() {
        guard !provRunning else { return }
        provRunning = true
        steps = []
        let home = NSHomeDirectory()
        let repo = "\(home)/.ctok"

        DispatchQueue.global().async { [weak self] in
            guard let self else { return }

            var local: [ProvStep] = []
            func commit() {
                let snapshot = local
                DispatchQueue.main.async { self.steps = snapshot }
            }
            func addStep(_ name: String, _ body: (inout ProvStep) -> Void) {
                var s = ProvStep(name: name, state: .running)
                body(&s)
                local.append(s)
                commit()
            }

            // 1. brew
            let brew = ["/opt/homebrew/bin/brew", "/usr/local/bin/brew"].first {
                FileManager.default.isExecutableFile(atPath: $0)
            }
            if let brew {
                addStep("Homebrew dependencies") { s in
                    var log = ""
                    var failed = false
                    for pkg in ["curl-impersonate", "openssl@3", "bun"] {
                        let chk = Cmd.run(brew, ["list", "--versions", pkg])
                        if chk.code == 0 {
                            log += "$ pkg already installed\n"
                        } else {
                            log += "$ installing \(pkg)…\n"
                            let inst = Cmd.run(brew, ["install", pkg])
                            log += inst.out + inst.err
                            if inst.code != 0 { failed = true; break }
                        }
                    }
                    s.state = failed ? .failed : .ok
                    s.log = log
                }
            } else {
                addStep("Homebrew dependencies") { s in
                    s.state = .failed
                    s.log = "brew not found — install Homebrew first (https://brew.sh)"
                }
            }

            // 2. bun shim path expected by the LaunchAgent
            addStep("bun shim path (~/.bun/bin/bun)") { s in
                let link = "\(home)/.bun/bin/bun"
                if FileManager.default.fileExists(atPath: link) {
                    s.state = .ok; s.log = "present"
                } else {
                    let target = "/opt/homebrew/bin/bun"
                    if FileManager.default.fileExists(atPath: target) {
                        try? FileManager.default.createDirectory(atPath: "\(home)/.bun/bin", withIntermediateDirectories: true)
                        try? FileManager.default.createSymbolicLink(atPath: link, withDestinationPath: target)
                        s.state = .ok; s.log = "symlinked → \(target)"
                    } else {
                        s.state = .skipped; s.log = "bun not installed yet"
                    }
                }
            }

            // 3. repo
            addStep("ctok repo (~/.ctok)") { s in
                let gitDir = "\(repo)/.git"
                if FileManager.default.fileExists(atPath: gitDir) {
                    let r = Cmd.run("/usr/bin/git", ["-C", repo, "pull", "--ff-only"])
                    s.state = .ok
                    s.log = "pulled: \(r.out.trimmingCharacters(in: .whitespacesAndNewlines))"
                } else {
                    var r = Cmd.run("/opt/homebrew/bin/gh", ["repo", "clone", "abmonkey2014/ctok", repo])
                    if r.code != 0 {
                        r = Cmd.run("/usr/bin/git", ["clone", "https://github.com/abmonkey2014/ctok.git", repo])
                    }
                    s.state = r.code == 0 ? .ok : .failed
                    s.log = (r.out + r.err).trimmingCharacters(in: .whitespacesAndNewlines)
                }
            }

            // 4. build + 5. install (only if the repo step produced a checkout)
            if FileManager.default.fileExists(atPath: "\(repo)/Makefile") {
                addStep("build (make)") { s in
                    let r = Cmd.run("/usr/bin/make", ["-C", repo, "-j8"])
                    s.state = r.code == 0 ? .ok : .failed
                    s.log = (r.out + r.err).suffix(4000).description
                }
                // 5. install
                addStep("install → ~/.claude-pool/bin") { s in
                    let r = Cmd.run("/usr/bin/make", ["-C", repo, "install"])
                    s.state = r.code == 0 ? .ok : .failed
                    s.log = (r.out + r.err).suffix(4000).description
                }
            } else {
                addStep("build (make)") { s in s.state = .skipped; s.log = "no repo" }
                addStep("install → ~/.claude-pool/bin") { s in s.state = .skipped; s.log = "no repo" }
            }

            // 6. LaunchAgents
            addStep("LaunchAgents") { s in
                let fm = FileManager.default
                try? fm.createDirectory(atPath: "\(home)/Library/LaunchAgents", withIntermediateDirectories: true)
                var log = ""
                var failed = false
                for (name, xml) in Self.agentPlists {
                    let dst = "\(home)/Library/LaunchAgents/\(name)"
                    let body = xml.replacingOccurrences(of: "@@HOME@@", with: home)
                    do { try body.write(toFile: dst, atomically: true, encoding: .utf8) }
                    catch { log += "write \(name) failed: \(error)\n"; failed = true; continue }
                    let label = name.replacingOccurrences(of: ".plist", with: "")
                    _ = Cmd.run("/bin/launchctl", ["bootout", "gui/\(getuid())/\(label)"])
                    var r = Cmd.run("/bin/launchctl", ["bootstrap", "gui/\(getuid())", dst])
                    if r.code != 0 { r = Cmd.run("/bin/launchctl", ["load", "-w", dst]) }
                    if r.code != 0 { log += "load \(name) failed: \(r.err)\n"; failed = true }
                    else { log += "loaded \(name)\n" }
                }
                s.state = failed ? .failed : .ok
                s.log = log
            }

            // 7. freebuff shim secrets (optional — can't be invented)
            addStep("freebuff-shim secrets") { s in
                let d = "\(repo)/freebuff-shim"
                let ok = self.fm2(d, "config.json") && self.fm2(d, "device-key.json")
                s.state = ok ? .ok : .skipped
                s.log = ok ? "present" : "missing config.json/device-key.json — copy them into \(d) manually"
            }

            // 8. proxy
            addStep("start proxy") { s in
                let r = Cmd.run("/bin/launchctl", ["kickstart", "-k", "gui/\(getuid())/com.ctok.serve"])
                s.state = r.code == 0 ? .ok : .skipped
                s.log = r.code == 0 ? "com.ctok.serve kicked" : "agent not loaded — run `ctok serve --daemon` or reopen this app"
            }

            DispatchQueue.main.async {
                self.provRunning = false
                self.notice = "provisioning finished"
                self.refresh()
            }
        }
    }

    private nonisolated func fm2(_ dir: String, _ f: String) -> Bool {
        FileManager.default.fileExists(atPath: "\(dir)/\(f)")
    }

    // plist templates — @@HOME@@ is replaced with the real home at install time
    nonisolated static let agentPlists: [(String, String)] = [
        ("com.ctok.serve.plist", """
        <?xml version="1.0" encoding="UTF-8"?>
        <!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
        <plist version="1.0"><dict>
          <key>Label</key><string>com.ctok.serve</string>
          <key>ProgramArguments</key><array>
            <string>@@HOME@@/.claude-pool/bin/ctok</string><string>serve</string>
            <string>--port</string><string>8317</string>
          </array>
          <key>RunAtLoad</key><true/><key>KeepAlive</key><true/><key>ThrottleInterval</key><integer>10</integer>
          <key>StandardOutPath</key><string>@@HOME@@/.claude-pool/serve.log</string>
          <key>StandardErrorPath</key><string>@@HOME@@/.claude-pool/serve.log</string>
          <key>EnvironmentVariables</key><dict>
            <key>PATH</key><string>@@HOME@@/.bun/bin:@@HOME@@/.local/bin:/opt/homebrew/bin:/usr/local/bin:/usr/bin:/bin</string>
          </dict>
        </dict></plist>
        """),
        ("com.ctok.fb-shim.plist", """
        <?xml version="1.0" encoding="UTF-8"?>
        <!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
        <plist version="1.0"><dict>
          <key>Label</key><string>com.ctok.fb-shim</string>
          <key>ProgramArguments</key><array>
            <string>@@HOME@@/.bun/bin/bun</string>
            <string>@@HOME@@/.ctok/freebuff-shim/shim.mjs</string>
          </array>
          <key>WorkingDirectory</key><string>@@HOME@@/.ctok/freebuff-shim</string>
          <key>RunAtLoad</key><true/><key>KeepAlive</key><true/><key>ThrottleInterval</key><integer>10</integer>
          <key>StandardOutPath</key><string>@@HOME@@/.ctok/freebuff-shim/shim.log</string>
          <key>StandardErrorPath</key><string>@@HOME@@/.ctok/freebuff-shim/shim.log</string>
          <key>EnvironmentVariables</key><dict>
            <key>PATH</key><string>@@HOME@@/.bun/bin:/opt/homebrew/bin:/usr/local/bin:/usr/bin:/bin</string>
          </dict>
        </dict></plist>
        """),
        ("com.ctok.autoupdate.plist", """
        <?xml version="1.0" encoding="UTF-8"?>
        <!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
        <plist version="1.0"><dict>
          <key>Label</key><string>com.ctok.autoupdate</string>
          <key>ProgramArguments</key><array>
            <string>/bin/bash</string><string>@@HOME@@/.ctok/auto-update.sh</string>
          </array>
          <key>StartInterval</key><integer>21600</integer><key>RunAtLoad</key><false/>
          <key>StandardOutPath</key><string>@@HOME@@/.ctok/autoupdate.log</string>
          <key>StandardErrorPath</key><string>@@HOME@@/.ctok/autoupdate.log</string>
          <key>EnvironmentVariables</key><dict>
            <key>PATH</key><string>@@HOME@@/.bun/bin:/opt/homebrew/bin:/usr/local/bin:/usr/bin:/bin</string>
          </dict>
        </dict></plist>
        """),
    ]
}

// MARK: - views

struct RootView: View {
    @StateObject private var store = Store()

    var body: some View {
        VStack(spacing: 0) {
            header
            Divider()
            content
        }
        .frame(minWidth: 780, minHeight: 560)
        .onAppear { store.start() }
    }

    private var header: some View {
        HStack(spacing: 10) {
            Text("CtOk").font(.title2.weight(.semibold))
            Spacer()
            pill(store.proxyUp ? "proxy :\(store.port)" : "proxy down",
                 color: store.proxyUp ? .green : .secondary)
            pill(store.unlocked ? "unlocked" : (store.poolExists ? "locked" : "no pool"),
                 color: store.unlocked ? .green : .orange)
            Button("Refresh") { store.refresh() }.disabled(store.busy)
        }
        .padding(.horizontal, 14).padding(.vertical, 10)
    }

    private func pill(_ text: String, color: Color) -> some View {
        Text(text)
            .font(.caption.weight(.medium))
            .padding(.horizontal, 8).padding(.vertical, 3)
            .background(Capsule().fill(color.opacity(0.18)))
            .foregroundStyle(color)
    }

    @ViewBuilder private var content: some View {
        if !store.unlocked {
            unlockPanel
        } else {
            TabView(selection: $store.selection) {
                accountsTab.tag(0)
                activityTab.tag(1)
                setupTab.tag(2)
            }
            .padding(.top, 6)
        }
        if !store.notice.isEmpty {
            Divider()
            Text(store.notice)
                .font(.caption)
                .foregroundStyle(.secondary)
                .frame(maxWidth: .infinity, alignment: .leading)
                .padding(.horizontal, 14).padding(.vertical, 5)
        }
    }

    private var unlockPanel: some View {
        VStack(alignment: .leading, spacing: 14) {
            Text(store.poolExists ? "Pool is locked" : "No pool yet — create one")
                .font(.headline)
            SecureField("Pool passphrase", text: $store.passphrase)
                .textFieldStyle(.roundedBorder)
                .frame(maxWidth: 320)
            Toggle("Save passphrase to Keychain", isOn: $store.saveToKeychain)
            HStack {
                Button(store.poolExists ? "Unlock" : "Create pool") { store.unlock() }
                    .buttonStyle(.borderedProminent)
                    .disabled(store.busy || store.passphrase.isEmpty)
                if store.poolExists {
                    Button("Lock") { store.lockPool() }
                }
            }
            Text("The passphrase encrypts ~/.claude-pool/pool.tok. Stored in your login Keychain only if you opt in.")
                .font(.caption).foregroundStyle(.secondary)
        }
        .padding(24)
        .frame(maxWidth: .infinity, maxHeight: .infinity, alignment: .topLeading)
    }

    private var accountsTab: some View {
        VStack(alignment: .leading, spacing: 8) {
            HStack {
                Text("Accounts").font(.headline)
                Spacer()
                Button("Import .tok…") { store.importTok() }
                Button("Refresh pool") { store.refreshPool() }.disabled(store.busy)
                Button(store.proxyUp ? "Stop proxy" : "Start proxy") {
                    if store.proxyUp { store.stopProxy() } else { store.startProxy() }
                }
            }
            .padding(.horizontal, 14)
            if store.accounts.isEmpty {
                Spacer()
                Text("No accounts. Import a .tok export or add keys via `ctok add-*`.")
                    .foregroundStyle(.secondary).frame(maxWidth: .infinity, alignment: .center)
                Spacer()
            } else {
                List(store.accounts) { a in
                    HStack {
                        Text("#\(a.id)").foregroundStyle(.secondary).frame(width: 30, alignment: .trailing)
                        Text("[\(a.type)]").font(.callout.weight(.medium)).frame(width: 90, alignment: .leading)
                        Text(a.label).lineLimit(1)
                        Spacer()
                        if !a.plan.isEmpty { Text(a.plan).font(.caption).foregroundStyle(.secondary) }
                        if !a.models.isEmpty { Text("\(a.models) models").font(.caption).foregroundStyle(.secondary) }
                        Text(a.status).font(.caption)
                            .foregroundStyle(a.status == "active" ? .green : .orange)
                        Button(role: .destructive) { store.removeAccount(a) } label: {
                            Image(systemName: "trash")
                        }.buttonStyle(.borderless).help("Remove account")
                    }
                }
            }
        }
    }

    private var activityTab: some View {
        VStack(alignment: .leading, spacing: 6) {
            HStack {
                Text("Activity — requests.log").font(.headline)
                Spacer()
                Text("\(store.activity.count) lines").font(.caption).foregroundStyle(.secondary)
            }
            .padding(.horizontal, 14).padding(.top, 8)
            ScrollViewReader { proxy in
                ScrollView {
                    LazyVStack(alignment: .leading, spacing: 2) {
                        ForEach(Array(store.activity.enumerated()), id: \.offset) { _, line in
                            Text(line)
                                .font(.system(.caption, design: .monospaced))
                                .foregroundStyle(.primary)
                                .textSelection(.enabled)
                                .frame(maxWidth: .infinity, alignment: .leading)
                        }
                    }
                    .padding(.horizontal, 10).padding(.vertical, 6)
                    .id("bottom")
                }
                .onChange(of: store.activity.count) { _, _ in
                    withAnimation(.linear(duration: 0.1)) { proxy.scrollTo("bottom", anchor: .bottom) }
                }
            }
            .background(Color(nsColor: .textBackgroundColor))
            .clipShape(RoundedRectangle(cornerRadius: 8))
            .padding(.horizontal, 14).padding(.bottom, 12)
        }
    }

    private var setupTab: some View {
        ScrollView {
            VStack(alignment: .leading, spacing: 14) {
                HStack {
                    Text("Provision this Mac").font(.headline)
                    Spacer()
                    Button(store.provRunning ? "Running…" : "Run provisioning") { store.provision() }
                        .buttonStyle(.borderedProminent)
                        .disabled(store.provRunning)
                }
                Text("Installs brew deps (curl-impersonate, openssl@3, bun), clones/builds/installs ctok, writes LaunchAgents, and starts the proxy. Safe to re-run.")
                    .font(.caption).foregroundStyle(.secondary)

                if store.steps.isEmpty {
                    Text("Nothing run yet.").foregroundStyle(.secondary)
                } else {
                    ForEach(store.steps) { s in
                        VStack(alignment: .leading, spacing: 4) {
                            HStack(spacing: 8) {
                                stepIcon(s.state)
                                Text(s.name).font(.callout.weight(.medium))
                            }
                            if !s.log.isEmpty {
                                Text(s.log)
                                    .font(.system(.caption, design: .monospaced))
                                    .foregroundStyle(.secondary)
                                    .lineLimit(6)
                                    .textSelection(.enabled)
                            }
                        }
                        .padding(10)
                        .frame(maxWidth: .infinity, alignment: .leading)
                        .background(RoundedRectangle(cornerRadius: 8).fill(Color(nsColor: .controlBackgroundColor)))
                    }
                }

                Divider()
                Text("Claude Code wrapper").font(.headline)
                Text("`ctok setup` installs the claude wrapper + profile (interactive).")
                    .font(.caption).foregroundStyle(.secondary)
                Button("Open in Terminal") {
                    let path = store.ctok ?? "ctok"
                    _ = Cmd.run("/usr/bin/osascript", ["-e",
                        "tell application \"Terminal\" to do script \"\\\"\(path) setup\\\"\""])
                }
            }
            .padding(16)
        }
    }

    @ViewBuilder private func stepIcon(_ s: ProvState) -> some View {
        switch s {
        case .pending: Image(systemName: "circle").foregroundStyle(.secondary)
        case .running: ProgressView().controlSize(.small)
        case .ok: Image(systemName: "checkmark.circle.fill").foregroundStyle(.green)
        case .failed: Image(systemName: "xmark.circle.fill").foregroundStyle(.red)
        case .skipped: Image(systemName: "minus.circle").foregroundStyle(.secondary)
        }
    }
}
