import Foundation

/// One load, owned by a session view. The worker never waits for the main
/// thread. It reports bytes and checks cancellation between disk reads.
final class SessionStart: @unchecked Sendable {
    enum Outcome { case running, cancelled, failed(String) }
    private let lock = NSLock()
    private var stopped = false
    private var readFraction: Double?
    private let mac: VirtualMac
    private let ram: UInt64
    private let cpus: Int
    private let saved: SavedSession?

    init(mac: VirtualMac, ram: UInt64, cpus: Int, saved: SavedSession?) {
        self.mac = mac
        self.ram = ram
        self.cpus = cpus
        self.saved = saved
    }

    var restoring: Bool { saved != nil }
    var fraction: Double? { lock.withLock { readFraction } }
    var cancelled: Bool { lock.withLock { stopped } }
    func cancel() { lock.withLock { stopped = true } }

    private func prepare() -> (UInt64, String) {
        guard !cancelled else { return (0, "") }
        var ticket: UInt64 = 0
        var buffer = [CChar](repeating: 0, count: 256)
        let path = restoring ? SavedSession.file(for: mac).path : nil
        let rc = henge_vm_prepare_start(mac.rom.path, mac.disk.path, mac.aux.path, mac.ecid, mac.seed,
                                        ram, Int32(cpus), path, saved?.id, { [self] done, size in
            lock.withLock {
                readFraction = min(Double(done) / Double(max(size, 1)), 1)
                return stopped ? 1 : 0
            }
        }, &ticket, &buffer, buffer.count)
        return (rc == 0 ? ticket : 0, String(cString: buffer))
    }

    /// The load may finish after the scene has disappeared. Only an active
    /// scene may consume the save, start CPUs or submit guest GPU work.
    @MainActor func start(whileActive active: @MainActor () -> Bool) async -> Outcome {
        let (ticket, message) = await withTaskCancellationHandler {
            await Task.detached(priority: .userInitiated) { self.prepare() }.value
        } onCancel: { self.cancel() }
        guard ticket != 0 else {
            return Task.isCancelled || cancelled ? .cancelled : .failed(message)
        }
        while !Task.isCancelled && !cancelled && !active() {
            try? await Task.sleep(for: .milliseconds(100))
        }
        if Task.isCancelled || cancelled {
            await Task.detached(priority: .userInitiated) {
                _ = henge_vm_finish_start(ticket, 0, nil, 0)
            }.value
            return .cancelled
        }
        var buffer = [CChar](repeating: 0, count: 256)
        if henge_vm_finish_start(ticket, 1, &buffer, buffer.count) != 0 {
            return .failed(String(cString: buffer))
        }
        return .running
    }
}
