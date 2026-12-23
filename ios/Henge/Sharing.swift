import SwiftUI
import UIKit
import UniformTypeIdentifiers

/// What a running Mac shares with this device: the Shared folder in Files, the clipboard, and this device's status.
/// Inside the Mac, Henge Helper (tools/henge-helper.m, a menu bar app) mounts the folder, follows the clipboard, shows
/// the battery and temperature, and can ask for the Mac to be paused (host/share.c). Macs set up before it have the
/// first, clipboard-only helper (tools/henge-agent.m).
enum Sharing {
    static var folder: URL {
        FileManager.default.urls(for: .documentDirectory, in: .userDomainMask)[0].appendingPathComponent("Shared", isDirectory: true)
    }

    static let setUpCommand = "curl -s http://10.0.2.4/.henge/install | sh"
    /// Less background work and drawing in macOS (host/share.c, lighten_script), and back.
    static let lightenCommand = "curl -s http://10.0.2.4/.henge/lighten | sh"
    static let unlightenCommand = "curl -s http://10.0.2.4/.henge/unlighten | sh"

    // The audio tool reopens its script under lockf. Download a private copy before asking for sudo.
    private static let runAudioTool = #"sh -c 'f=$(mktemp) || exit 1; cleanup() { rm -f "$f"; }; trap cleanup 0; "# +
        #"curl --noproxy "*" -fsS http://10.0.2.4/.henge/audio-routing -o "$f" && sudo /bin/sh "$f" "$1"' sh "#
    static let restoreAudioCommand = runAudioTool + "restore"

    /// Before a Mac starts.
    static func prepare() {
        try? FileManager.default.createDirectory(at: folder, withIntermediateDirectories: true)
        // A Unix socket's path can't be long, so the short temporary folder.
        let socket = (NSTemporaryDirectory() as NSString).appendingPathComponent("s.sock")
        henge_vm_share(folder.path, socket, Bundle.main.path(forResource: "henge-agent", ofType: "gz"),
                       Bundle.main.path(forResource: "guest-audio-routing", ofType: "sh"))
        SharedFolders.shareAll()
        if let helper = Bundle.main.path(forResource: "henge-helper", ofType: "tar.gz"),
           let version = try? String(contentsOfFile: Bundle.main.path(forResource: "henge-helper", ofType: "version") ?? "", encoding: .utf8) {
            henge_vm_share_helper(helper, version.trimmingCharacters(in: .whitespacesAndNewlines))
        }
    }

    /// The menu bar helper's version if it was heard from lately (nil: not running, or only the first helper).
    static var helperVersion: String? {
        var buffer = [CChar](repeating: 0, count: 64)
        let seen = henge_share_helper_seen(&buffer, buffer.count)
        return seen >= 0 && seen < 40 ? String(cString: buffer) : nil
    }

    /// The version this Henge brings; a running helper with another one updates itself within a minute.
    static var bundledHelperVersion: String? {
        guard let path = Bundle.main.path(forResource: "henge-helper", ofType: "version") else { return nil }
        return (try? String(contentsOfFile: path, encoding: .utf8))?.trimmingCharacters(in: .whitespacesAndNewlines)
    }

    /// The helper asks the server for news at most 25 s apart.
    static var helperRunning: Bool {
        let seen = henge_share_agent_seen()
        return seen >= 0 && seen < 40
    }

    /// "Send iPad copies to the Mac" (on unless turned off): what is copied on this device goes to the Mac's clipboard as
    /// well, checked whenever Henge is in front, so also on coming back to it. iPadOS asks each time an app reads the
    /// clipboard on its own, unless Paste from Other Apps is set to Allow for Henge.
    static let sendCopiesKey = "henge.clipboard.sendCopies"
    static var sendCopies: Bool { UserDefaults.standard.object(forKey: sendCopiesKey) as? Bool ?? true }

    /// Henge's controls (the floating bar) hidden whenever Henge Helper runs in the Mac; the helper's menu can show or
    /// hide them, and four fingers on the screen still bring them back.
    static let autoHideKey = "henge.controls.autoHideWithHelper"
    static let controlsRequest = Notification.Name("henge.sharing.controlsRequest") /* userInfo["hidden"]: Bool */
    /// The Mac turned its display off or on (userInfo["off"]: Bool). It turns it off after some idle minutes, 2 on
    /// battery; any input from here turns it on again.
    static let macDisplayChanged = Notification.Name("henge.sharing.macDisplayChanged")
    @MainActor static var controlsHidden = false /* as the session shows them, for the helper's menu */
    @MainActor private static var pastedChange: Int?
    /// Recent process CPU seconds per second. A stale sample from before a
    /// switch cannot authorize Auto-Lock in the absence of Henge Helper.
    @MainActor private static var activity: (time: UInt64, busy: Double)?
    @MainActor static var quiet: Bool {
        guard let activity, DispatchTime.now().uptimeNanoseconds &- activity.time < 4_000_000_000 else { return false }
        return activity.busy < 0.75
    }
    /// Shut Down asked Henge Helper to shut macOS down: a new value each time, kept while the session waits for the Mac
    /// to end (the helper acts on each value once).
    @MainActor static var shutDownRequest: String?

    @MainActor private static var sleepCheck: UInt64?

    @MainActor static func checkSleep(allowSleep: Bool) {
        let ticket = UInt64.random(in: 1...UInt64.max)
        henge_share_sleep_check(ticket, allowSleep ? 1 : 0)
        sleepCheck = ticket
    }

    @MainActor static func cancelSleepCheck() {
        guard sleepCheck != nil else { return }
        henge_share_cancel_sleep()
        sleepCheck = nil
    }

    /// Henge Helper can shut macOS down: it runs, and is this Henge's own version (an older one updates itself first).
    @MainActor static var helperCanShutDown: Bool {
        guard let running = helperVersion else { return false }
        return running == bundledHelperVersion
    }

    @MainActor private static func requestControls(hidden: Bool) {
        NotificationCenter.default.post(name: controlsRequest, object: nil, userInfo: ["hidden": hidden])
    }

    /// While a Mac runs: what is copied on the Mac is copied here too (text, rich text, links, images); with
    /// sendCopiesKey, what is copied here goes to the Mac; this device's status goes to the helper's menu; and a pause
    /// the helper asks for goes where the Home Screen's Pause Mac goes.
    @MainActor static func bridge() async {
        UIDevice.current.isBatteryMonitoringEnabled = true
        var sentChange = UIPasteboard.general.changeCount
        pastedChange = nil
        var tick = 0
        var helperWasThere = false
        var loggedBattery = ""
        var exactBattery: Int?
        var displayOff = false

        var lastCPU = clock_gettime_nsec_np(CLOCK_PROCESS_CPUTIME_ID), lastTime = DispatchTime.now().uptimeNanoseconds
        var busy = 0.0
        activity = nil
        while !Task.isCancelled {
            // A sleeping or paused guest cannot exchange clipboard items or
            // consume new status. Exclude that time from the first CPU sample.
            guard henge_vm_state() == 1, henge_vm_sleeping() == 0 else {
                tick = 0
                lastTime = 0
                busy = 0
                activity = nil
                try? await Task.sleep(for: .seconds(1))
                continue
            }
            var count = 0
            if let items = henge_share_take_clipboard_items(&count) {
                let data = Data(bytes: items, count: count)
                free(items)
                let parsed = ClipItems.parse(data)
                if !parsed.isEmpty {
                    UIPasteboard.general.setItems([ClipItems.pasteboardItem(parsed)])
                    sentChange = UIPasteboard.general.changeCount /* ours: not to be sent back */
                }
            }
            let asked = henge_share_take_requests() /* host/share.h HV_SHARE_* */
            if asked & 1 != 0 {
                HengeLog.log("sharing", "the Mac's Henge Helper asked to pause")
                NotificationCenter.default.post(name: QuickActions.pauseRequested, object: nil)
            }
            if asked & 2 != 0 { requestControls(hidden: false) }
            if asked & 4 != 0 { requestControls(hidden: true) }
            if asked & 8 != 0 {
                UserDefaults.standard.set(true, forKey: autoHideKey)
                requestControls(hidden: true)
            }
            if asked & 16 != 0 { UserDefaults.standard.set(false, forKey: autoHideKey) }
            let off = henge_vm_display_off() != 0
            if off != displayOff {
                displayOff = off
                HengeLog.log("sharing", "the Mac turned its display \(off ? "off" : "on")")
                NotificationCenter.default.post(name: macDisplayChanged, object: nil, userInfo: ["off": off])
            }
            let board = UIPasteboard.general
            // A user paste already sent this change. A second automatic write would replace its ticket.
            if let change = pastedChange {
                if change == board.changeCount { sentChange = change }
                pastedChange = nil
            }
            if board.changeCount != sentChange && sendCopies && UIApplication.shared.applicationState == .active {
                sentChange = board.changeCount /* once per change, even if iPadOS asks and the answer is no */
                let items = ClipItems.from(board)
                if !items.isEmpty { items.withUnsafeBytes { henge_share_set_clipboard_items($0.baseAddress, $0.count) } }
            }
            if tick % 4 == 0 { /* every 2 s */
                let helperThere = helperVersion != nil
                if helperThere && !helperWasThere && UserDefaults.standard.bool(forKey: autoHideKey) { requestControls(hidden: true) }
                helperWasThere = helperThere
                let cpu = clock_gettime_nsec_np(CLOCK_PROCESS_CPUTIME_ID), now = DispatchTime.now().uptimeNanoseconds
                if lastTime > 0, now > lastTime {
                    let elapsed = now - lastTime
                    busy = Double(cpu &- lastCPU) / Double(elapsed)
                    activity = (1_000_000_000...4_000_000_000).contains(elapsed) ? (now, busy) : nil
                }
                lastCPU = cpu
                lastTime = now
                if tick % 20 == 0 { /* every 10 s: the battery moves slowly */
                    exactBattery = Battery.percent
                    /* Both readings, when either changes: which one this iPad gives, and how often it moves. */
                    let level = UIDevice.current.batteryLevel
                    let exact = exactBattery.map { "\($0)%" } ?? "unavailable"
                    let rounded = level >= 0 ? "\(Int((level * 100).rounded()))%" : "unknown"
                    let battery = "\(exact) exact, \(rounded) from UIDevice"
                    if battery != loggedBattery {
                        HengeLog.log("sharing", "battery: \(battery)")
                        loggedBattery = battery
                    }
                }
                /* The Mac shows this iPad's battery as its own (devices/virtio_power.c) and runs its laptop power
                   policy on it: the charge, and whether the iPad is plugged in. */
                let state = UIDevice.current.batteryState, level = UIDevice.current.batteryLevel
                let percent = exactBattery.map(Double.init) ?? (level >= 0 ? Double(level) * 100 : -1)
                if percent >= 0 && state != .unknown {
                    henge_vm_set_battery(percent, state == .unplugged ? 0 : 1, state == .charging ? 1 : 0, state == .full ? 1 : 0)
                }
                henge_share_set_status(statusJSON(busy: busy, battery: exactBattery))
            }
            tick += 1
            try? await Task.sleep(nanoseconds: 500_000_000)
        }
    }

    /// For the helper's menu (tools/henge-helper.m reads these keys).
    @MainActor static func statusJSON(busy: Double, battery exact: Int?) -> String {
        let device = UIDevice.current
        var status: [String: Any] = [:]
        if let exact { status["battery"] = exact }
        else if device.batteryLevel >= 0 { status["battery"] = Int((device.batteryLevel * 100).rounded()) }
        switch device.batteryState {
        case .charging: status["charging"] = "charging"
        case .full: status["charging"] = "full"
        case .unplugged: status["charging"] = "unplugged"
        default: status["charging"] = "unknown"
        }
        switch ProcessInfo.processInfo.thermalState {
        case .fair: status["thermal"] = "fair"
        case .serious: status["thermal"] = "serious"
        case .critical: status["thermal"] = "critical"
        default: status["thermal"] = "nominal"
        }
        let info = Bundle.main.infoDictionary
        status["henge"] = "\(info?["CFBundleShortVersionString"] as? String ?? "?") (\(info?["CFBundleVersion"] as? String ?? "?"))"
        status["jit"] = henge_vm_state() == 1
        switch henge_vm_cpu_class() {
        case 0: status["cpus"] = "fast"
        case 1: status["cpus"] = "efficiency"
        case 2: status["cpus"] = "pointer"
        default: break
        }
        status["busy"] = (busy * 10).rounded() / 10
        status["controls"] = controlsHidden ? "hidden" : "shown"
        status["autoHide"] = UserDefaults.standard.bool(forKey: autoHideKey)
        if let shutDownRequest { status["shutDown"] = shutDownRequest }
        if let sleepCheck { status["sleepCheck"] = sleepCheck }
        guard let data = try? JSONSerialization.data(withJSONObject: status, options: [.sortedKeys]) else { return "{}" }
        return String(decoding: data, as: UTF8.self)
    }

    /// Command-V must follow the matching write to the Mac's clipboard. A timeout, a new
    /// copy or input in another window must never paste whatever happened to be there.
    @MainActor static func paste(_ text: String, into target: Keys.TextTarget) async -> String? {
        guard target.current, !text.isEmpty else { return nil }
        guard helperRunning else {
            let keys = text.replacingOccurrences(of: "\r\n", with: "\n")
            guard Keys.canType(keys) else {
                return "This text needs henge-ngx Helper. Set it up in Details to paste all characters."
            }
            await Keys.typeSlowly(keys, into: target)
            return nil
        }
        guard let running = helperVersion, running == bundledHelperVersion else {
            return "Wait for henge-ngx Helper to update, then paste again. If you have the original clipboard helper, install henge-ngx Helper in Details."
        }
        guard text.utf8.count <= ClipItems.maxBytes, !text.utf8.contains(0) else {
            return "Choose up to 15 MB of text without null characters."
        }
        let ticket = henge_share_begin_paste(text)
        guard ticket != 0 else { return "henge-ngx couldn’t send this text to the Mac." }
        pastedChange = UIPasteboard.general.changeCount
        defer { henge_share_end_paste(ticket) }
        let deadline = ContinuousClock.now + .seconds(4)
        while target.current && ContinuousClock.now < deadline {
            let status = henge_share_paste_status(ticket)
            if status == 1 {
                Keys.chord(Keys.command, "v")
                return nil
            }
            if status < 0 { break }
            do { try await Task.sleep(for: .milliseconds(20)) } catch { return nil }
        }
        return target.current ? "The Mac didn’t confirm the clipboard. Check Sync Clipboard with iPad in the henge-ngx Helper menu, then try again." : nil
    }
}

/// The clipboard as it travels to and from the Mac (host/share.h): items of a type name, a NUL, the length in decimal,
/// a NUL and the bytes. Types: text, rtf, png, url.
enum ClipItems {
    static let maxBytes = 15 * 1024 * 1024 /* the server takes 16 MB */

    static func parse(_ data: Data) -> [String: Data] {
        var out: [String: Data] = [:]
        let bytes = [UInt8](data)
        var at = 0
        while at < bytes.count {
            guard let nul = bytes[at...].firstIndex(of: 0), nul > at,
                  let nul2 = bytes[(nul + 1)...].firstIndex(of: 0),
                  let length = Int(String(decoding: bytes[(nul + 1)..<nul2], as: UTF8.self)),
                  length >= 0, nul2 + 1 + length <= bytes.count else { return [:] }
            out[String(decoding: bytes[at..<nul], as: UTF8.self)] = Data(bytes[(nul2 + 1)..<(nul2 + 1 + length)])
            at = nul2 + 1 + length
        }
        return out
    }

    static func add(_ out: inout Data, _ type: String, _ bytes: Data) {
        out.append(contentsOf: Array(type.utf8) + [0] + Array(String(bytes.count).utf8) + [0])
        out.append(bytes)
    }

    /// One pasteboard item with each representation the Mac sent.
    static func pasteboardItem(_ items: [String: Data]) -> [String: Any] {
        var item: [String: Any] = [:]
        if let text = items["text"].flatMap({ String(data: $0, encoding: .utf8) }) { item[UTType.utf8PlainText.identifier] = text }
        if let rtf = items["rtf"] { item[UTType.rtf.identifier] = rtf }
        if let png = items["png"] { item[UTType.png.identifier] = png }
        if let url = items["url"].flatMap({ String(data: $0, encoding: .utf8) }).flatMap(URL.init(string:)) {
            item[UTType.url.identifier] = url
            if item[UTType.utf8PlainText.identifier] == nil { item[UTType.utf8PlainText.identifier] = url.absoluteString }
        }
        return item
    }

    /// What is on this device's clipboard, as items. Reading it is what iPadOS may ask about.
    static func from(_ board: UIPasteboard) -> Data {
        var out = Data()
        if let text = board.string, !text.isEmpty { add(&out, "text", Data(text.utf8)) }
        if let rtf = board.data(forPasteboardType: UTType.rtf.identifier), out.count + rtf.count < maxBytes { add(&out, "rtf", rtf) }
        if let url = board.url, !url.isFileURL { add(&out, "url", Data(url.absoluteString.utf8)) }
        if board.hasImages {
            let png = board.data(forPasteboardType: UTType.png.identifier) ?? board.image?.pngData()
            if let png, out.count + png.count < maxBytes { add(&out, "png", png) }
        }
        return out
    }
}

/// The battery's charge to the percent, as the status bar shows it. UIDevice.batteryLevel comes in 5% steps (85, 80,
/// ...), so the helper's menu sat at 85% while the iPad said 83% (2026-12-01). IOKit's power source description has
/// the charge itself; it is looked up at run time, and nil (UIDevice then) where it isn't there or says nothing.
enum Battery {
    private typealias CopyInfo = @convention(c) () -> Unmanaged<CFTypeRef>?
    private typealias CopyList = @convention(c) (CFTypeRef) -> Unmanaged<CFArray>?
    private typealias Describe = @convention(c) (CFTypeRef, CFTypeRef) -> Unmanaged<CFDictionary>?

    private static let calls: (CopyInfo, CopyList, Describe)? = {
        guard let kit = dlopen("/System/Library/Frameworks/IOKit.framework/IOKit", RTLD_LAZY),
              let info = dlsym(kit, "IOPSCopyPowerSourcesInfo"), let list = dlsym(kit, "IOPSCopyPowerSourcesList"),
              let describe = dlsym(kit, "IOPSGetPowerSourceDescription") else { return nil }
        return (unsafeBitCast(info, to: CopyInfo.self), unsafeBitCast(list, to: CopyList.self), unsafeBitCast(describe, to: Describe.self))
    }()

    static var percent: Int? {
        guard let (copyInfo, copyList, describe) = calls, let info = copyInfo()?.takeRetainedValue(),
              let sources = copyList(info)?.takeRetainedValue() as? [CFTypeRef] else { return nil }
        for source in sources {
            guard let found = describe(info, source)?.takeUnretainedValue() as? [String: Any],
                  let current = (found["Current Capacity"] as? NSNumber)?.doubleValue,
                  let maximum = (found["Max Capacity"] as? NSNumber)?.doubleValue, maximum > 0 else { continue }
            return min(100, max(0, Int((current * 100 / maximum).rounded())))
        }
        return nil
    }
}

/// Folders picked in Files (an SD card, a drive, another app's folder, iCloud Drive) that the Mac sees inside its
/// shared folder, each as a folder of its own (devices/virtio_fs.c). They are kept as bookmarks and shared again before
/// each Mac starts; one on a drive that isn't connected is left out until it is. Adding and removing works while the
/// Mac runs.
enum SharedFolders {
    struct Entry: Codable, Identifiable, Equatable {
        var name: String
        var bookmark: Data
        var id: String { name }
    }

    private static let key = "henge.sharedFolders"
    /// The folders being shared now, by name, kept open for as long as they are (and whether that took a scope).
    private static var opened: [String: (url: URL, scoped: Bool)] = [:]

    static var entries: [Entry] {
        get {
            guard let data = UserDefaults.standard.data(forKey: key) else { return [] }
            return (try? JSONDecoder().decode([Entry].self, from: data)) ?? []
        }
        set { UserDefaults.standard.set(try? JSONEncoder().encode(newValue), forKey: key) }
    }

    static func isShared(_ name: String) -> Bool { opened[name] != nil }

    /// Every saved folder that can be reached now. One shared before is checked again: a drive taken out is left out
    /// until it is back, and one connected again is opened afresh.
    static func shareAll() {
        for entry in entries {
            if let open = opened[entry.name] {
                if henge_vm_share_folder(entry.name, open.url.path) == 0 { continue }
                henge_vm_unshare_folder(entry.name)
                if open.scoped { open.url.stopAccessingSecurityScopedResource() }
                opened[entry.name] = nil
            }
            share(entry)
        }
    }

    @discardableResult
    private static func share(_ entry: Entry) -> Bool {
        var stale = false
        guard let url = try? URL(resolvingBookmarkData: entry.bookmark, bookmarkDataIsStale: &stale) else {
            HengeLog.log("sharing", "folder \(entry.name): not reachable now")
            return false
        }
        let scoped = url.startAccessingSecurityScopedResource()
        let error = henge_vm_share_folder(entry.name, url.path)
        guard error == 0 else {
            if scoped { url.stopAccessingSecurityScopedResource() }
            HengeLog.log("sharing", "folder \(entry.name): \(String(cString: strerror(error)))")
            return false
        }
        opened[entry.name] = (url, scoped)
        if stale, let fresh = try? url.bookmarkData() {
            entries = entries.map { $0.name == entry.name ? Entry(name: entry.name, bookmark: fresh) : $0 }
        }
        return true
    }

    /// A folder picked in Files: shared under its own name (made unique), now and from then on. Nil, or what went wrong.
    static func add(_ url: URL) -> String? {
        let scoped = url.startAccessingSecurityScopedResource()
        defer { if scoped { url.stopAccessingSecurityScopedResource() } }
        guard let bookmark = try? url.bookmarkData() else { return "henge-ngx can't keep this folder. Try another one." }
        let taken = Set(entries.map(\.name))
        var base = url.lastPathComponent.replacingOccurrences(of: "/", with: "-")
        if base.isEmpty || base == "." || base == ".." { base = "Folder" }
        base = String(base.prefix(200))
        var name = base
        var n = 2
        // Also not the name of something in Shared, which the Mac couldn't see while this folder takes its place.
        while taken.contains(name) || FileManager.default.fileExists(atPath: Sharing.folder.appendingPathComponent(name).path) {
            name = "\(base) \(n)"
            n += 1
        }
        let entry = Entry(name: name, bookmark: bookmark)
        entries.append(entry)
        return share(entry) ? nil : "\(name) is saved, but the Mac can't read it now."
    }

    static func remove(_ name: String) {
        henge_vm_unshare_folder(name)
        if let open = opened.removeValue(forKey: name), open.scoped { open.url.stopAccessingSecurityScopedResource() }
        entries.removeAll { $0.name == name }
    }
}
