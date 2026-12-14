import Foundation

// The native bridge is exercised in test_vm_lifecycle. Hold a load open
// here so scene and task changes can be tested independently of disk speed.
struct VirtualMac {
    let ecid: UInt64 = 123, seed: UInt64 = 0
    let disk = URL(filePath: "/disk"), rom = URL(filePath: "/rom"), aux = URL(filePath: "/aux")
}

struct SavedSession {
    let id = "test"
    static func file(for mac: VirtualMac) -> URL { URL(filePath: "/save") }
}

private final class Bridge: @unchecked Sendable {
    static let shared = Bridge()
    let loading = DispatchSemaphore(value: 0)
    let proceed = DispatchSemaphore(value: 0)
    let lock = NSLock()
    var finished: [Int32] = []
    var outcomes: [Int32] { lock.withLock { finished } }
    func waitForWorker() -> Bool { loading.wait(timeout: .now() + 5) == .success }
}

func henge_vm_prepare_start(_ rom: String, _ disk: String, _ aux: String, _ ecid: UInt64, _ seed: UInt64,
                            _ ram: UInt64, _ cpus: Int32, _ path: String?, _ id: String?,
                            _ progress: (UInt64, UInt64) -> Int32, _ ticket: inout UInt64,
                            _ error: UnsafeMutablePointer<CChar>, _ size: Int) -> Int32 {
    precondition(cpus == 4 && ram == 6144)
    if let path {
        precondition(id == "test" && path == "/save")
        if progress(25, 100) != 0 { return -1 }
        Bridge.shared.loading.signal()
        precondition(Bridge.shared.proceed.wait(timeout: .now() + 5) == .success)
        if progress(100, 100) != 0 { return -1 }
    } else {
        precondition(id == nil)
    }
    ticket = 555
    return 0
}

func henge_vm_finish_start(_ ticket: UInt64, _ run: Int32, _ error: UnsafeMutablePointer<CChar>?, _ size: Int) -> Int32 {
    precondition(ticket == 555)
    Bridge.shared.lock.withLock { Bridge.shared.finished.append(run) }
    return 0
}

@main
struct TestSessionStart {
    static func load() -> SessionStart {
        SessionStart(mac: VirtualMac(), ram: 6144, cpus: 4, saved: SavedSession())
    }

    static func waitForRead() async {
        let started = await Task.detached { Bridge.shared.waitForWorker() }.value
        precondition(started)
    }

    @MainActor static func main() async {
        let bridge = Bridge.shared
        let first = load()
        let attempt = Task { await first.start { true } }
        await waitForRead()
        // The main actor can handle a Cancel tap while the read is blocked.
        precondition(first.fraction == 0.25 && !first.cancelled)
        first.cancel()
        bridge.proceed.signal()
        guard case .cancelled = await attempt.value else { fatalError() }
        precondition(bridge.outcomes.isEmpty)

        let second = load()
        let closed = Task { await second.start { false } }
        await waitForRead()
        bridge.proceed.signal()
        for _ in 0..<500 where second.fraction != 1 { try? await Task.sleep(for: .milliseconds(5)) }
        precondition(second.fraction == 1 && bridge.outcomes.isEmpty)
        closed.cancel()
        guard case .cancelled = await closed.value else { fatalError() }
        precondition(bridge.outcomes == [0])

        let third = load()
        var active = false
        let resumed = Task { await third.start { active } }
        await waitForRead()
        bridge.proceed.signal()
        try? await Task.sleep(for: .milliseconds(250))
        precondition(bridge.outcomes == [0])
        active = true
        guard case .running = await resumed.value else { fatalError() }
        precondition(bridge.outcomes == [0, 1])

        let fresh = SessionStart(mac: VirtualMac(), ram: 6144, cpus: 4, saved: nil)
        guard case .running = await fresh.start(whileActive: { true }) else { fatalError() }
        precondition(bridge.outcomes == [0, 1, 1] && !fresh.restoring)
        print("Session load, cancellation, dismissal, foreground return and cold boot passed")
    }
}
