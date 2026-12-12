import Foundation
import UIKit

/// A Mac saved where it is, to pick up there later. Two things save one: Pause (the session's pause button, or the Home
/// Screen's Pause Mac action), which saves the Mac and closes it, and Instant Resume (Settings), which saves the running
/// Mac whenever Henge leaves the foreground and lets it run on if Henge comes straight back. Starting a Mac with a save
/// picks it up in a few seconds, whichever made it. The engine keeps a saved Mac only for its disk exactly as it was
/// and for the same virtual hardware (host/snapshot.c), so it survives an update of Henge that leaves the hardware as it
/// was, and uses a file once; this side decides when to save, and says which Mac and settings a file belongs to.
enum InstantResume {
    static let key = "henge.instantResume"
    static var enabled: Bool { UserDefaults.standard.bool(forKey: key) }

    /// Saving and running on take turns on one queue, never on the main thread: a save takes a few seconds.
    private static let queue = DispatchQueue(label: "henge.instant-resume", qos: .userInitiated)

    static func file(for mac: VirtualMac) -> URL { mac.directory.appendingPathComponent("resume.hsnap") }

    /// What a saved Mac is for: the Mac and what it was started with. Not the build of Henge: the engine checks that
    /// a later build gives the Mac the same hardware (host/snapshot.c), and adds the disk's own identity.
    private static func ident(for mac: VirtualMac, ramMB: UInt64, cpus: Int, sound: Bool) -> String {
        "Henge mac \(mac.id.uuidString) ram \(ramMB) cpus \(cpus) "
            + "screen \(mac.screen.width)x\(mac.screen.height) retina \(mac.isRetina)" + (sound ? "" : " sound off")
            + identity(of: mac)
    }

    /// A Mac that reports a Mac identity was started with that serial, model and en0 address; one that changed it
    /// since starts from cold (and so does a Mac saved by a build before every Mac had one).
    private static func identity(of mac: VirtualMac) -> String {
        guard mac.reportHostIdentity != true else { return "" }
        return " identity \(mac.resolvedModelID) \(mac.resolvedSerial) \(mac.resolvedMacAddress)"
    }

    /// Why a saved Mac that is there does not fit this start: its memory size or other settings, or a build of Henge
    /// that gives the Mac other hardware.
    static func misfit(for mac: VirtualMac, ramMB: UInt64, cpus: Int, preferredSound: Bool) -> String {
        let id = ident(for: mac, ramMB: ramMB, cpus: cpus, sound: preferredSound)
        switch henge_vm_saved_ok(file(for: mac).path, id, nil, nil) {
        case -3: return "This version of Henge gives the Mac different hardware."
        case -2: return "It was saved with another memory size or other settings."
        default: return "The save is incomplete."
        }
    }

    /// A saved Mac resumes with its original hardware: its CPUs and sound card as they were, even if the next boot
    /// would use other settings.
    static func saved(for mac: VirtualMac, ramMB: UInt64, cpus: Int, preferredSound: Bool) -> (at: Date, sound: Bool, cpus: Int, id: String)? {
        guard hasSave(for: mac) else { return nil }
        for n in [cpus] + (1...8).filter({ $0 != cpus }) {
            for sound in [preferredSound, !preferredSound] where !sound || getenv("HV_NO_SOUND") == nil {
                let id = ident(for: mac, ramMB: ramMB, cpus: n, sound: sound)
                var at: Int64 = 0
                if henge_vm_saved_ok(file(for: mac).path, id, nil, &at) == 0 {
                    return (Date(timeIntervalSince1970: TimeInterval(at)), sound, n, id)
                }
            }
        }
        return nil
    }

    /// Whether a file is there at all (the Home screen's hint; the start checks it properly).
    static func hasSave(for mac: VirtualMac) -> Bool { FileManager.default.fileExists(atPath: file(for: mac).path) }

    /// When the file there was written, for the Home screen.
    static func savedAt(for mac: VirtualMac) -> Date? {
        (try? FileManager.default.attributesOfItem(atPath: file(for: mac).path))?[.modificationDate] as? Date
    }

    /// The file, and a half-written one from a save iOS cut short (the engine writes beside it, then renames).
    static func discard(for mac: VirtualMac) {
        try? FileManager.default.removeItem(at: file(for: mac))
        try? FileManager.default.removeItem(at: mac.directory.appendingPathComponent("resume.hsnap.part"))
    }

    /// Henge stopped being active (the app switcher, a call, Control Center, going home): stop the Mac where it is
    /// while the GPU is still Henge's, so what only the GPU holds goes back into the Mac's memory.
    static func pause(autoSleep: Bool = false) {
        guard enabled || autoSleep else { return }
        pauseForBackground {}
    }

    /// The Mac worked on in the background (BackgroundWork) and is done, or iPadOS ends that: stop it where it is while
    /// the GPU is still lent, whether or not Instant Resume is on, so no GPU work of the Mac's meets a refusal. `done`
    /// runs on the main thread once it is paused (or could not be).
    static func pauseForBackground(done: @escaping () -> Void) {
        let generation = henge_vm_generation()
        queue.async {
            if generation == henge_vm_generation(), henge_vm_state() == 1, henge_vm_sleeping() == 0 {
                var buffer = [CChar](repeating: 0, count: 256)
                if henge_vm_pause(&buffer, buffer.count) != 0 { HengeLog.log("resume", "not paused: \(String(cString: buffer))") }
            }
            DispatchQueue.main.async(execute: done)
        }
    }

    /// Henge is in the background: write the paused Mac out, in case iOS closes Henge. It stays paused.
    static func suspend(_ mac: VirtualMac, ramMB: UInt64, cpus: Int, sound: Bool, autoSleep: Bool = false) {
        guard enabled || autoSleep, henge_vm_sleeping() == 0, henge_vm_state() == 1 || henge_vm_state() == 4 else { return }
        let generation = henge_vm_generation()
        let path = file(for: mac).path, id = ident(for: mac, ramMB: ramMB, cpus: cpus, sound: sound)
        let time = BackgroundTime("Henge save")
        queue.async {
            let t0 = Date()
            var buffer = [CChar](repeating: 0, count: 256)
            /* Paused already, unless Henge went straight to the background; nothing to save if Pause closed it meanwhile. */
            guard generation == henge_vm_generation(), henge_vm_sleeping() == 0,
                  henge_vm_state() == 1 || henge_vm_state() == 4 else { return time.end() }
            var rc = henge_vm_state() == 4 ? 0 : henge_vm_pause(&buffer, buffer.count)
            if rc == 0 { rc = henge_vm_save(path, id, &buffer, buffer.count) }
            let took = String(format: "%.1f", Date().timeIntervalSince(t0))
            if rc == 0 {
                let bytes = (try? FileManager.default.attributesOfItem(atPath: path)[.size] as? Int64) ?? 0
                HengeLog.log("resume", "saved the Mac in \(took) s (\(ByteText.string(UInt64(max(bytes, 0)))))")
            } else {
                HengeLog.log("resume", "not saved after \(took) s: \(String(cString: buffer))")
            }
            time.end()
        }
    }

    /// Pause: stops the running Mac where it is, saves it, and releases it, so the next start picks it up there. Henge
    /// has to be in the foreground (pausing needs the GPU). If it cannot be saved the Mac runs on. `done` gets nil once
    /// it is saved and released, or why not, on the main thread.
    static func pauseAndRelease(_ mac: VirtualMac, ramMB: UInt64, cpus: Int, sound: Bool, done: @escaping (String?) -> Void) {
        let path = file(for: mac).path, id = ident(for: mac, ramMB: ramMB, cpus: cpus, sound: sound)
        let time = BackgroundTime("Henge pause") /* Henge may be sent to the background mid-save */
        queue.async {
            let t0 = Date()
            var buffer = [CChar](repeating: 0, count: 256)
            let before = henge_vm_state()
            var reason: String? = "The Mac is not running."
            if henge_vm_sleeping() != 0 {
                reason = "The Mac is asleep"
            } else if before == 1 || before == 4 {
                /* Saved afresh even if Instant Resume saved it in the background: this is the Mac as it is now. */
                var rc = before == 4 ? 0 : henge_vm_pause(&buffer, buffer.count)
                if rc == 0 { rc = henge_vm_save(path, id, &buffer, buffer.count) }
                reason = rc == 0 ? nil : String(cString: buffer)
            }
            let took = String(format: "%.1f", Date().timeIntervalSince(t0))
            if let reason {
                discard(for: mac)
                if henge_vm_state() == 4 { henge_vm_continue() }
                HengeLog.log("resume", "not paused after \(took) s: \(reason)")
            } else {
                henge_vm_stop() /* paused: released at once, its disk left exactly as saved */
                let bytes = (try? FileManager.default.attributesOfItem(atPath: path)[.size] as? Int64) ?? 0
                HengeLog.log("resume", "paused and saved the Mac in \(took) s (\(ByteText.string(UInt64(max(bytes, 0))))); it is released")
            }
            time.end()
            DispatchQueue.main.async { done(reason) }
        }
    }

    /// Back in the foreground before iOS closed Henge (or active again after a moment inactive): the saved file, if
    /// any, is out of date the moment the Mac runs on.
    static func cameBack(_ mac: VirtualMac) {
        queue.async {
            guard henge_vm_state() == 4 else { return }
            discard(for: mac)
            HengeLog.log("resume", henge_vm_continue() == 0 ? "back: the Mac runs on" : "back: the Mac could not run on")
        }
    }
}

/// Time iOS gives Henge in the background to finish a save (about 30 s). Made on the main thread; ended from any.
private final class BackgroundTime {
    private var id = UIBackgroundTaskIdentifier.invalid

    init(_ name: String) {
        id = UIApplication.shared.beginBackgroundTask(withName: name) { self.finish() }
    }

    func end() { DispatchQueue.main.async { self.finish() } }

    private func finish() {
        guard id != .invalid else { return }
        UIApplication.shared.endBackgroundTask(id)
        id = .invalid
    }
}
