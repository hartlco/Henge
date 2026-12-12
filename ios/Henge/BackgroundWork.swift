import BackgroundTasks
import Foundation
import UIKit

/// Leaving Henge while the Mac is busy (an export, a denoise) no longer stops it there: the Mac works on in the
/// background under a continued-processing task (iPadOS 26), whose progress shows in the system's Live Activity, and
/// pauses once it has been quiet for a minute, as leaving Henge pauses it today.
///
/// The task asks for the GPU (Background GPU Access: M3 and later iPads). The Mac's GPU work must never meet a refusal:
/// iPadOS fails such a command buffer, and the Mac would take a job as done that never ran (a broken export). So
/// without the GPU nothing changes, and the Mac is always paused before the task ends.
///
/// The Mac is busy when its CPUs were awake for at least `busyToStart` CPUs' worth over the last ~10 s
/// (henge_vm_idle_ns). Log category "background".
@MainActor final class BackgroundWork {
    static let shared = BackgroundWork()

    /// Busy enough to work on in the background, in CPUs. iPad logs (builds 178-182): an idle Mac 0.1-0.7, editing
    /// and exports 0.8-4, boot 4-6.
    static let busyToStart = 1.0
    /// The work is done once the Mac stays below this for `quietSeconds`.
    static let quietBelow = 0.8
    static let quietSeconds: TimeInterval = 60

    /// A task is submitted or running: the Mac runs on while Henge is in the background.
    private(set) var active = false

    private struct Reading { let time: UInt64; let idle: UInt64; let cpus: Int }
    private var readings: [Reading] = []   /* every 2 s while a Mac session is on screen, the last 20 s */
    private var sampler: Timer?
    private var continued: AnyObject?      /* BGContinuedProcessingTask (iPadOS 26) */
    private var registered: String?
    private var watch: DispatchSourceTimer?
    private var last: Reading?
    private var started = Date()
    private var quietSince: Date?
    private var ending = false
    private var title = "The Mac keeps working"
    private var paused: (() -> Void)?      /* once the Mac is paused in the background: Instant Resume's save */
    private var saidNoGPU = false

    // MARK: Sampling

    /// A Mac session is on screen: keep the recent readings that tell whether the Mac is busy.
    func startSampling() {
        sampler?.invalidate()
        readings = []
        sampler = Timer.scheduledTimer(withTimeInterval: 2, repeats: true) { _ in
            MainActor.assumeIsolated { BackgroundWork.shared.sample() }
        }
    }

    func stopSampling() {
        sampler?.invalidate()
        sampler = nil
        readings = []
        if active && !ending { end(reason: "the session closed", pause: false) }
    }

    private func sample() {
        guard let now = Self.reading() else { readings = []; return }
        if let last = readings.last, now.idle < last.idle { readings = [] } /* another machine (resumed from a save) */
        readings.append(now)
        if readings.count > 10 { readings.removeFirst(readings.count - 10) }
    }

    private static func reading() -> Reading? {
        guard henge_vm_state() == 1, henge_vm_sleeping() == 0 else { return nil }
        let cpus = Int(henge_vm_cpus_on())
        guard cpus > 0 else { return nil }
        return Reading(time: DispatchTime.now().uptimeNanoseconds, idle: henge_vm_idle_ns(), cpus: cpus)
    }

    /// CPUs the Mac kept awake between two readings, or nil if they don't make a span (too short, another machine).
    private static func busy(_ a: Reading, _ b: Reading) -> Double? {
        guard b.time > a.time + 1_000_000_000, b.idle >= a.idle else { return nil }
        let asleep = Double(b.idle - a.idle) / Double(b.time - a.time)
        return min(Double(b.cpus), max(0, Double(b.cpus) - asleep))
    }

    // MARK: Leaving and coming back

    /// Henge stops being active. If the Mac is busy and iPadOS lends the GPU in the background, the Mac works on and
    /// this returns true; `paused` runs once it is paused in the background (to save it). False: pause it as before.
    func begin(macName: String, paused: @escaping () -> Void) -> Bool {
        if active { return true } // even while ending, this task still owns the pause
        guard let now = Self.reading() else { return false }
        let tenAgo = readings.last(where: { now.time - $0.time >= 8_000_000_000 }) ?? readings.first
        guard let then = tenAgo, let busy = Self.busy(then, now) else { return false }
        guard busy >= Self.busyToStart else { return false }
        #if compiler(>=6.2)
        if #available(iOS 26.0, *) { return submit(macName: macName, busy: busy, cpus: now.cpus, paused: paused) }
        #endif
        log(String(format: "the Mac was busy (%.1f CPUs) but working on in the background needs iPadOS 26", busy))
        return false
    }

    /// Henge is active again: the Mac simply runs on in the foreground.
    func cameBack() {
        guard active, !ending else { return }
        log(String(format: "back after %.0f s in the background: the Mac runs on", Date().timeIntervalSince(started)))
        complete(success: true)
        active = false
        paused = nil
    }

    /// Stops the Mac (while the GPU is still lent), then ends the task; in the background, `paused` saves it.
    private func end(reason: String, pause: Bool = true) {
        guard active, !ending else { return }
        ending = true
        log("ending after \(Int(Date().timeIntervalSince(started))) s: \(reason)")
        let finish = { [self] in
            complete(success: true)
            let save = paused
            paused = nil
            active = false
            ending = false
            if UIApplication.shared.applicationState == .background { save?() }
        }
        if pause { InstantResume.pauseForBackground(done: finish) } else { finish() }
    }

    // MARK: The task

    #if compiler(>=6.2)
    @available(iOS 26.0, *)
    private func submit(macName: String, busy: Double, cpus: Int, paused: @escaping () -> Void) -> Bool {
        guard BGTaskScheduler.supportedResources.contains(.gpu) else {
            if !saidNoGPU { log("this iPad lends no GPU in the background (or the build lacks the entitlement): the Mac pauses when Henge is left") }
            saidNoGPU = true
            return false
        }
        guard let identifier = Bundle.main.bundleIdentifier.map({ $0 + ".mac.work" }) else { return false }
        if registered != identifier {
            let ok = BGTaskScheduler.shared.register(forTaskWithIdentifier: identifier, using: .main) { task in
                guard let task = task as? BGContinuedProcessingTask else { task.setTaskCompleted(success: false); return }
                MainActor.assumeIsolated { BackgroundWork.shared.attach(task) }
            }
            guard ok else { log("register refused"); return false }
            registered = identifier
        }
        title = "\(macName) keeps working"
        let request = BGContinuedProcessingTaskRequest(identifier: identifier, title: title, subtitle: Self.subtitle(busy: busy, cpus: cpus))
        request.strategy = .fail
        request.requiredResources = .gpu
        do {
            try BGTaskScheduler.shared.submit(request)
        } catch {
            log("refused (\((error as NSError).code)): the Mac pauses as before")
            return false
        }
        active = true
        ending = false
        self.paused = paused
        started = Date()
        quietSince = nil
        last = Self.reading()
        log(String(format: "the Mac is busy (%.1f of %d CPUs): it works on in the background", busy, cpus))
        startWatch()
        return true
    }

    @available(iOS 26.0, *)
    private func attach(_ task: BGContinuedProcessingTask) {
        guard active, !ending else { task.setTaskCompleted(success: true); return }
        continued = task
        task.progress.totalUnitCount = 1_000_000
        task.expirationHandler = {
            DispatchQueue.main.async { BackgroundWork.shared.end(reason: "iPadOS or the user stopped it") }
        }
        log("running")
    }
    #endif

    private func complete(success: Bool) {
        watch?.cancel()
        watch = nil
        #if compiler(>=6.2)
        if #available(iOS 26.0, *) {
            if let task = continued as? BGContinuedProcessingTask {
                task.setTaskCompleted(success: success)
            } else if let registered {
                BGTaskScheduler.shared.cancel(taskRequestWithIdentifier: registered) /* submitted, never started */
            }
        }
        #endif
        continued = nil
    }

    // MARK: Watching the Mac in the background

    private func startWatch() {
        watch?.cancel()
        let timer = DispatchSource.makeTimerSource(queue: .main)
        timer.schedule(deadline: .now() + 5, repeating: 5)
        timer.setEventHandler { MainActor.assumeIsolated { BackgroundWork.shared.tick() } }
        timer.resume()
        watch = timer
    }

    private func tick() {
        guard active, !ending else { return }
        let elapsed = Date().timeIntervalSince(started)
        if continued == nil && elapsed > 10 { return end(reason: "iPadOS did not start the task") }
        guard let now = Self.reading() else { return end(reason: "the Mac is no longer running", pause: false) }
        defer { last = now }
        guard let before = last, let busy = Self.busy(before, now) else { return }
        if busy < Self.quietBelow {
            if quietSince == nil { quietSince = Date() }
            if let since = quietSince, Date().timeIntervalSince(since) >= Self.quietSeconds {
                return end(reason: String(format: "quiet for %.0f s", Self.quietSeconds))
            }
        } else {
            quietSince = nil
        }
        #if compiler(>=6.2)
        if #available(iOS 26.0, *), let task = continued as? BGContinuedProcessingTask {
            /* No end is known: the bar moves on and slows, so iPadOS sees progress for well over an hour. */
            task.progress.completedUnitCount = Int64(1_000_000 * (1 - exp(-elapsed / 900)))
            task.updateTitle(title, subtitle: quietSince == nil ? Self.subtitle(busy: busy, cpus: now.cpus)
                                                                : "Quiet now: it pauses after a minute of that")
        }
        #endif
    }

    private static func subtitle(busy: Double, cpus: Int) -> String {
        String(format: "Using %.1f of its %d processors", busy, cpus)
    }

    private func log(_ message: String) { HengeLog.log("background", message) }
}
