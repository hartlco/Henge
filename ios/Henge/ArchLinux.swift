import Foundation
import UIKit

/// The app carries an installer manifest, preview and small display update.
/// Once installed, the machine boots offline from its own disk and kernel.
enum ArchLinux {
    static let payload = Bundle.main.bundleURL.appendingPathComponent("ArchLinux", isDirectory: true)
    static let preview = payload.appendingPathComponent("desktop.png")
    static let directory = URL.applicationSupportDirectory.appendingPathComponent("ArchLinux", isDirectory: true)
    static let installer = try? ArchInstaller(directory: directory, index: payload.appendingPathComponent("installer.json"))
    typealias Failure = ArchInstaller.Failure
    static let memoryMB: UInt64 = 2048
    static let soundKey = "henge.arch.audio"

    static func prepare() throws -> UInt64 {
        guard let installer, installer.installed else { throw Failure("Install Arch Linux first.") }
        try installer.validateDisk()
        try FileManager.default.createDirectory(at: Sharing.folder, withIntermediateDirectories: true)
        var ticket: UInt64 = 0
        var error = [CChar](repeating: 0, count: 512)
        let sound = UserDefaults.standard.object(forKey: soundKey) as? Bool ?? true
        let boot = installer.bootFiles(in: payload.appendingPathComponent("display"))
        let result = henge_vm_prepare_arch(installer.kernel.path, boot.tree.path, boot.initrd?.path, installer.disk.path,
                                           Sharing.folder.path, sound ? 1 : 0, &ticket, &error, error.count)
        guard result == 0 else { throw Failure(String(cString: error)) }
        return ticket
    }
}

@MainActor @Observable
final class ArchSession {
    enum Phase: Equatable {
        case preparing, installing(ArchInstaller.Progress), starting, running, paused, stopping, failed(String)
    }

    private(set) var phase: Phase = .preparing
    private(set) var resumeFailed = false
    private(set) var cancelling = false
    private var active = true
    private var shutdownRequested = false
    private var installation: Task<Void, Error>?
    private var monitorSleep: Task<Void, Never>?
    private var backgroundTask: UIBackgroundTaskIdentifier = .invalid

    func cancel() {
        cancelling = true
        installation?.cancel()
    }

    func sceneChanged(active: Bool) {
        self.active = active
        monitorSleep?.cancel()
        if active {
            HardwareMouse.shared.refresh()
        } else {
            HardwareMouse.shared.focusArch(active: false, capture: false)
            HardwareKeys.releaseAll()
            StickyKeys.shared.releaseAll()
            HardwareMouse.shared.releaseButtons()
            if phase == .running || phase == .stopping {
                if backgroundTask == .invalid {
                    backgroundTask = UIApplication.shared.beginBackgroundTask(withName: "Pause Arch Linux") { [weak self] in
                        Task { @MainActor in self?.endBackgroundTask() }
                    }
                }
            }
        }
    }

    private func endBackgroundTask() {
        if backgroundTask != .invalid {
            UIApplication.shared.endBackgroundTask(backgroundTask)
            backgroundTask = .invalid
        }
    }

    func shutDown() {
        guard phase == .running || phase == .stopping else { return }
        shutdownRequested = true
        phase = .stopping
        monitorSleep?.cancel()
        let generation = henge_vm_generation()
        Task.detached {
            if henge_vm_generation() == generation { henge_vm_power_button() }
        }
    }

    func forceStop() {
        guard phase == .running || phase == .paused || phase == .stopping else { return }
        phase = .stopping
        monitorSleep?.cancel()
        henge_vm_stop()
    }

    func retryResume() {
        resumeFailed = false
        monitorSleep?.cancel()
    }

    private func install(_ source: ArchInstaller.Source) async throws {
        guard let installer = ArchLinux.installer else { throw ArchLinux.Failure("Arch Linux is unavailable.") }
        let idle = UIApplication.shared.isIdleTimerDisabled
        UIApplication.shared.isIdleTimerDisabled = true
        defer {
            installation = nil
            UIApplication.shared.isIdleTimerDisabled = idle
        }
        phase = .installing(.preparing)
        let work = Task.detached(priority: .userInitiated) { [weak self] in
            try await installer.install(from: source) { [weak self] update in
                Task { @MainActor in
                    guard let self, !self.cancelling, case .installing = self.phase else { return }
                    self.phase = .installing(update)
                }
            }
        }
        installation = work
        try await withTaskCancellationHandler { try await work.value } onCancel: { work.cancel() }
    }

    func run(source: ArchInstaller.Source?, close: @MainActor () -> Void) async {
        defer { endBackgroundTask() }
        do {
            if let source {
                try await install(source)
                close()
                return
            }
            guard JITBootstrap.ready, henge_vm_can_start() != 0 else {
                throw ArchLinux.Failure("Turn on JIT and finish any running session before starting Arch Linux.")
            }
            repeat {
                if cancelling || Task.isCancelled { throw CancellationError() }
                try await start()
                await monitor()
                if Task.isCancelled { return }
            } while henge_vm_exit_outcome() == Int32(HENGE_VM_OUTCOME_RESTART.rawValue)
            let outcome = henge_vm_exit_outcome()
            if outcome == Int32(HENGE_VM_OUTCOME_SHUTDOWN.rawValue) || outcome == Int32(HENGE_VM_OUTCOME_HOST_STOP.rawValue) {
                close()
            } else {
                throw ArchLinux.Failure("Arch Linux stopped unexpectedly (\(String(cString: henge_vm_exit_reason()))).")
            }
        } catch is CancellationError {
            close()
        } catch {
            if cancelling || Task.isCancelled { close() }
            else { phase = .failed(error.localizedDescription) }
        }
    }

    private func start() async throws {
        phase = .starting
        shutdownRequested = false
        guard GuestMemory.prepare(directory: ArchLinux.directory, requestedMB: ArchLinux.memoryMB) >= ArchLinux.memoryMB else {
            throw ArchLinux.Failure("Arch Linux needs 2 GB of guest memory. Free up storage or reopen Henge and try again.")
        }
        JITBootstrap.releaseLingeringDebugger()
        let ticket = try await Task.detached(priority: .userInitiated) { try ArchLinux.prepare() }.value
        while !active && !cancelling && !Task.isCancelled {
            try? await Task.sleep(for: .milliseconds(100))
        }
        guard !cancelling && !Task.isCancelled else {
            _ = henge_vm_finish_start(ticket, 0, nil, 0)
            throw CancellationError()
        }
        var error = [CChar](repeating: 0, count: 512)
        guard henge_vm_finish_start(ticket, 1, &error, error.count) == 0 else {
            throw ArchLinux.Failure(String(cString: error))
        }
        phase = .running
        HardwareMouse.shared.start(forLinux: true)
        UIApplication.shared.isIdleTimerDisabled = true
    }

    /// Pause CPUs and drain storage while offscreen. RAM stays in this
    /// process only. The Mac's instant-resume files are never consulted.
    private func monitor() async {
        let generation = henge_vm_generation()
        var nextSample = ContinuousClock.now.advanced(by: .seconds(30))
        var thermal = ProcessInfo.processInfo.thermalState
        let device = UIDevice.current
        let wasMonitoring = device.isBatteryMonitoringEnabled
        device.isBatteryMonitoringEnabled = true
        var host = ArchHostStatus()
        HengeLog.logFootprint("arch-start")
        defer {
            monitorSleep = nil
            device.isBatteryMonitoringEnabled = wasMonitoring
            HardwareKeys.releaseAll()
            StickyKeys.shared.releaseAll()
            HardwareMouse.shared.stop()
            UIApplication.shared.isIdleTimerDisabled = false
            endBackgroundTask()
        }
        while henge_vm_generation() == generation && henge_vm_state() != 2 {
            if Task.isCancelled {
                henge_vm_stop()
                return
            }
            if !active && henge_vm_state() == 1 {
                let paused = await Task.detached(priority: .userInitiated) {
                    var error = [CChar](repeating: 0, count: 256)
                    return henge_vm_pause(&error, error.count) == 0
                }.value
                if paused { phase = .paused }
            } else if active && henge_vm_state() == 4 && !resumeFailed {
                let resumed = await Task.detached(priority: .userInitiated) { henge_vm_continue() == 0 }.value
                if resumed {
                    phase = shutdownRequested ? .stopping : .running
                    HardwareMouse.shared.refresh()
                } else {
                    resumeFailed = true
                }
            }
            if active || henge_vm_state() == 4 { endBackgroundTask() }
            if active && phase == .running {
                host.update(device)
            } else {
                host = ArchHostStatus()
            }
            if active && ContinuousClock.now >= nextSample {
                nextSample = .now.advanced(by: .seconds(30))
                HengeLog.logFootprint("arch")
                let state = ProcessInfo.processInfo.thermalState
                if thermal != state {
                    HengeLog.log("arch", "Thermal state changed from \(thermal.rawValue) to \(state.rawValue)")
                    thermal = state
                }
            }
            // Scene changes wake this immediately, even during a long
            // idle period. Recheck if the scene changed during pause/resume.
            if active && henge_vm_state() == 4 && !resumeFailed { continue }
            let delay: Duration = phase == .stopping || (!active && phase != .paused) ? .milliseconds(100) : .seconds(1)
            let wait = Task<Void, Never> { try? await Task.sleep(for: delay) }
            monitorSleep = wait
            await withTaskCancellationHandler { await wait.value } onCancel: { wait.cancel() }
        }
    }
}

/// Reuse the session monitor's wakeups. A fresh sample after resume keeps
/// time spent suspended out of the CPU readout in the Wayland panel.
private struct ArchHostStatus {
    private var wall: UInt64 = 0
    private var cpu: UInt64 = 0

    @MainActor mutating func update(_ device: UIDevice) {
        let now = DispatchTime.now().uptimeNanoseconds
        guard wall == 0 || now - wall >= 2_000_000_000 else { return }
        let used = clock_gettime_nsec_np(CLOCK_PROCESS_CPUTIME_ID)
        let percent = wall == 0 ? 0 : (100 * Double(used &- cpu) / Double(now - wall)).rounded()
        let plugged = device.batteryState == .charging || device.batteryState == .full
        let level = device.batteryLevel
        let charge = level >= 0 ? Int32((100 * level).rounded()) : -1
        henge_vm_arch_status(wall == 0 ? TimeZone.current.identifier : nil, charge, plugged ? 1 : 0,
                             Int32(ProcessInfo.processInfo.thermalState.rawValue) + 1, Int32(min(percent, 65_535)))
        wall = now
        cpu = used
    }
}
