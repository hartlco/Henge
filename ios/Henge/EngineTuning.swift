import Foundation

/// Engine settings, without a rebuild. Defaults below, then the Performance settings,
/// then Documents/henge-env.txt (KEY=VALUE per line, # comments; {Documents} in a value is that folder) overrides them all.
/// Applied at launch and again before each Mac starts, so changes need no relaunch.
enum EngineTuning {
    static let refreshKey = "henge.perf.hz"
    static let superblocksKey = "henge.perf.superblocks"
    static let wfiSpinKey = "henge.perf.wfiSpin"
    static let fastFlushKey = "henge.perf.fastFlush"
    static let groupsKey = "henge.perf.groups"
    static let earlyReadKey = "henge.perf.earlyRead"
    static let earlyReadDefault = Bundle.main.object(forInfoDictionaryKey: "HengeEarlyRead") as? Bool ?? false
    static let lookupProfileKey = "henge.perf.lookupProfile"
    static let lookupProfileDefault = Bundle.main.object(forInfoDictionaryKey: "HengeProfileLookups") as? Bool ?? false
    static let sipKey = "henge.perf.sip"

    /// System Integrity Protection as the next Mac boots (docs/sip-off.md): the engine holds the kernel's live
    /// csr_config for that boot — nothing on disk changes. Standard leaves it at the installer's policy.
    enum SIPMode: Int, CaseIterable, Identifiable {
        case standard = 0
        case filesystemOnly = 1
        case off = 2

        var id: Int { rawValue }

        var title: String {
            switch self {
            case .standard: return "On (default)"
            case .filesystemOnly: return "Filesystem protections off"
            case .off: return "Off"
            }
        }

        /// The engine setting (HV_SIP) that holds it: CSR_ALLOW_UNRESTRICTED_FS (0x2), or what a real
        /// `csrutil disable` leaves (0x7f; the kernel strips the AppleInternal bit).
        var engineValue: String? {
            switch self {
            case .standard: return nil
            case .filesystemOnly: return "0x2"
            case .off: return "0x7f"
            }
        }
    }

    static let defaults: [String: String] = [
        // 60, not 120: every frame macOS draws is emulated and replayed, so 120 Hz
        // halves the CPU left for apps for animation few will notice.
        "HV_HZ": "60",         // the refresh rate macOS is told its display has
        "HV_WFI_SPIN": "0",    // microseconds an idle CPU watches for work before sleeping
        "HV_FLUSH": "2",       // disk flush: F_BARRIERFSYNC, ordered but without a full fsync
        // The Mac's disk writes go straight to storage, not through iPadOS's file cache (host/disk.c). An 8 GB Mac
        // already keeps iPadOS at its memory limit, and a cached write needs a fresh page of the iPad's memory for
        // every 16 KB: an unarchive writing ~120 MB/s added ~7,000 page requests a second to the guest's own, until
        // iPadOS ran out and killed Henge (2026-12-09 log). Straight writes also make the Mac wait for the storage
        // itself, so it slows down instead of piling its writes up in the iPad's memory. 1 = cached, as before.
        "HV_WRITE_CACHE": "0",
        // The shared folder's reads and writes skip iPadOS's file cache too (devices/virtio_fs.c): the Mac keeps its own
        // copy of what it reads there (lab: a second read of 1 GB sent nothing to the host), so a host copy only takes
        // iPadOS's memory. Lab: 1 GB written in 1.85 s vs 1.59 s cached, read in 2.6 s either way. 1 = cached.
        "HV_FS_CACHE": "0",
        // An iPad measured 11% more frames with grouped accesses (one TLB check for several on one register, issue #164).
        "HV_GROUPS": "1",
        "HV_STATS": "10",      // seconds between engine stats lines in the log; 0 = off
        "HV_STATS_HASH": "0",  // 1 also walks the full translated-block table on the guest CPU thread
        // While scrolling: frames shown more than 25 ms apart, and what Henge did in that gap (core/scroll_trace.c). On by
        // default to find the stutters users still see (2026-12-10); a few lines per scroll, no cost while not scrolling.
        "HV_SCROLL_TRACE": "1",
    ]

    static func apply() {
        var env = defaults
        let d = UserDefaults.standard
        if [30, 120].contains(d.integer(forKey: refreshKey)) { env["HV_HZ"] = String(d.integer(forKey: refreshKey)) }
        // Superblocks default ON (ship posture): only an explicit stored off turns it off.
        if d.object(forKey: superblocksKey) == nil || d.bool(forKey: superblocksKey) { env["HV_SUPERBLOCKS"] = "1" } else { unsetenv("HV_SUPERBLOCKS") }
        if d.object(forKey: groupsKey) as? Bool == false { env["HV_GROUPS"] = "0" }
        let earlyRead = d.object(forKey: earlyReadKey) as? Bool ?? earlyReadDefault
        env["HV_EARLY_READ"] = earlyRead ? "1" : "0"
        let profile = d.object(forKey: lookupProfileKey) as? Bool ?? lookupProfileDefault
        env["HV_PROF_LOOKUPS"] = profile ? "1" : "0"
        if d.bool(forKey: wfiSpinKey) { env["HV_WFI_SPIN"] = "50" }
        if d.object(forKey: fastFlushKey) as? Bool == false { env["HV_FLUSH"] = "0" }
        // SIP: off by default, so the tree's own configuration stays; henge-env.txt can still override it below.
        if let v = (SIPMode(rawValue: d.integer(forKey: sipKey)) ?? .standard).engineValue { env["HV_SIP"] = v } else { unsetenv("HV_SIP") }
        let docs = FileManager.default.urls(for: .documentDirectory, in: .userDomainMask)[0]
        // GPU command trace: on while Documents/trace-on exists (it is checked every frame, so it can be toggled live).
        env["HV_PVG_TRACE_FILE"] = docs.appendingPathComponent("trace-on").path
        // Test builds: how the iPad's own video decoders do on short clips of each codec, logged once at the first
        // start (devices/vt_bench.c), to see which codecs Henge could decode for the Mac itself.
        if let bench = Bundle.main.path(forResource: "video-bench", ofType: "bin") { env["HV_VT_BENCH"] = bench }
        let url = docs.appendingPathComponent("henge-env.txt")
        if let text = try? String(contentsOf: url, encoding: .utf8) {
            for raw in text.split(whereSeparator: \.isNewline) {
                let line = raw.split(separator: "#", maxSplits: 1, omittingEmptySubsequences: false).first.map(String.init)?
                    .trimmingCharacters(in: .whitespaces) ?? ""
                guard let eq = line.firstIndex(of: "="), eq != line.startIndex else { continue }
                // {Documents} stands for this folder: its absolute path changes when Henge is reinstalled.
                env[String(line[..<eq]).trimmingCharacters(in: .whitespaces)] = String(line[line.index(after: eq)...])
                    .trimmingCharacters(in: .whitespaces).replacingOccurrences(of: "{Documents}", with: docs.path)
            }
        }
        for (k, v) in env.sorted(by: { $0.key < $1.key }) {
            setenv(k, v, 1)
            HengeLog.log("tuning", "\(k)=\(v)")
        }
    }
}
