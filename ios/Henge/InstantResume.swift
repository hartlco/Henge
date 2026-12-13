import Foundation
import UIKit

/// Pause, Instant Resume and macOS sleep share one single-use save per Mac. The engine
/// checks the disk and virtual hardware and retires the file immediately before guest execution.
/// Only an explicit Start Up Fresh can discard a save without resuming it.
enum InstantResume {
    static let key = "henge.instantResume"
    static var enabled: Bool { UserDefaults.standard.bool(forKey: key) }

    /// Saving and running on take turns on one queue, never on the main thread: a save takes a few seconds.
    private static let queue = DispatchQueue(label: "henge.instant-resume", qos: .userInitiated)

    /// Full guest sleep is independent of the preference for ordinary app switches. The engine
    /// owns the save and any racing wake, even if the scene is already inactive when sleep begins.
    static func protectSleep(of mac: VirtualMac, ramMB: UInt64, cpus: Int, sound: Bool) {
        let id = SavedSession.ident(for: mac, ramMB: ramMB, cpus: cpus, sound: sound)
        henge_vm_set_sleep_save(SavedSession.file(for: mac).path, id)
    }

    static var recovery: GuestSleep.Recovery {
        GuestSleep.Recovery(rawValue: henge_vm_sleep_save_status()) ?? .failed
    }

    @MainActor private static var sleepTime: BackgroundTime?

    @MainActor static func finishSleepSaveInBackground() {
        guard recovery == .saving, sleepTime == nil else { return }
        let time = BackgroundTime("Save sleeping Mac")
        sleepTime = time
        let generation = henge_vm_generation()
        Task {
            while time.active, generation == henge_vm_generation(), recovery == .saving {
                try? await Task.sleep(nanoseconds: 200_000_000)
            }
            time.end()
            sleepTime = nil
        }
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
            DispatchQueue.main.async {
                if generation == henge_vm_generation(), UIApplication.shared.applicationState != .active {
                    finishSleepSaveInBackground()
                }
                done()
            }
        }
    }

    /// Henge is in the background: write the paused Mac out, in case iOS closes Henge. It stays paused.
    @MainActor static func suspend(_ mac: VirtualMac, ramMB: UInt64, cpus: Int, sound: Bool, autoSleep: Bool = false) {
        if henge_vm_sleeping() != 0 { return finishSleepSaveInBackground() }
        guard enabled || autoSleep, henge_vm_state() == 1 || henge_vm_state() == 4 else { return }
        let generation = henge_vm_generation()
        let path = SavedSession.file(for: mac).path
        let id = SavedSession.ident(for: mac, ramMB: ramMB, cpus: cpus, sound: sound)
        let time = BackgroundTime("Henge save")
        queue.async {
            // SYSTEM_SUSPEND may win the race with a queued Pause. Cover the monitor's
            // write before giving up the background time reserved for this one.
            defer {
                DispatchQueue.main.async {
                    if generation == henge_vm_generation(), UIApplication.shared.applicationState != .active {
                        finishSleepSaveInBackground()
                    }
                    time.end()
                }
            }
            let t0 = Date()
            var buffer = [CChar](repeating: 0, count: 256)
            /* Paused already, unless Henge went straight to the background; nothing to save if Pause closed it meanwhile. */
            guard generation == henge_vm_generation(), henge_vm_sleeping() == 0,
                  henge_vm_state() == 1 || henge_vm_state() == 4 else { return }
            var rc = henge_vm_state() == 4 ? 0 : henge_vm_pause(&buffer, buffer.count)
            if rc == 0 { rc = henge_vm_save(path, id, &buffer, buffer.count) }
            let took = String(format: "%.1f", Date().timeIntervalSince(t0))
            if rc == 0 {
                let bytes = (try? FileManager.default.attributesOfItem(atPath: path)[.size] as? Int64) ?? 0
                HengeLog.log("resume", "saved the Mac in \(took) s (\(ByteText.string(UInt64(max(bytes, 0)))))")
            } else {
                HengeLog.log("resume", "not saved after \(took) s: \(String(cString: buffer))")
            }
        }
    }

    /// Pause: stops the running Mac where it is, saves it, and releases it, so the next start picks it up there. Henge
    /// has to be in the foreground (pausing needs the GPU). If it cannot be saved the Mac runs on. `done` gets nil once
    /// it is saved and released, or why not, on the main thread.
    @MainActor static func pauseAndRelease(_ mac: VirtualMac, ramMB: UInt64, cpus: Int, sound: Bool, done: @escaping (String?) -> Void) {
        let path = SavedSession.file(for: mac).path
        let id = SavedSession.ident(for: mac, ramMB: ramMB, cpus: cpus, sound: sound)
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
                if henge_vm_state() == 4 { henge_vm_continue() }
                HengeLog.log("resume", "not paused after \(took) s: \(reason)")
            } else {
                henge_vm_stop() /* paused: released at once, its disk left exactly as saved */
                let bytes = (try? FileManager.default.attributesOfItem(atPath: path)[.size] as? Int64) ?? 0
                HengeLog.log("resume", "paused and saved the Mac in \(took) s (\(ByteText.string(UInt64(max(bytes, 0))))); it is released")
            }
            DispatchQueue.main.async {
                time.end()
                done(reason)
            }
        }
    }

    /// Only the engine can retire a save at the moment it commits to running again.
    static func cameBack() {
        let generation = henge_vm_generation()
        queue.async {
            guard generation == henge_vm_generation(), henge_vm_state() == 4 else { return }
            HengeLog.log("resume", henge_vm_continue() == 0 ? "back: the Mac runs on" : "back: the Mac could not run on")
        }
    }
}

/// Time iOS gives Henge in the background to finish a save.
@MainActor private final class BackgroundTime {
    private var id = UIBackgroundTaskIdentifier.invalid
    var active: Bool { id != .invalid }

    init(_ name: String) {
        id = UIApplication.shared.beginBackgroundTask(withName: name) { self.end() }
    }

    func end() {
        guard id != .invalid else { return }
        UIApplication.shared.endBackgroundTask(id)
        id = .invalid
    }
}
