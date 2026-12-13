import Foundation

/// One foreground session. Check with macOS at the idle deadline and again before falling back to
/// Pause. A busy reply starts a fresh attempt later, never a countdown to a forced pause.
struct GuestSleep {
    static let batteryKey = "henge.guestSleep.batteryMinutes"
    static let pluggedKey = "henge.guestSleep.pluggedMinutes"
    static let defaultMinutes = 5
    static let grace: TimeInterval = 60

    enum Power { case battery, plugged, unknown }
    enum Answer: Int32 { case waiting, clear, system, display, unknown } // host/share.h
    enum Action { case none, askToSleep, checkBeforeSave, save }
    enum Recovery: Int32 { case failed = -1, none, saving, saved } // henge_vm_sleep_save_status

    func keepScreenAwake(asleep: Bool, recovery: Recovery, lockDuringSleep: Bool) -> Bool {
        if asleep && recovery == .saving { return true }
        return !allowLock && !(asleep && lockDuringSleep)
    }
    private enum Phase {
        case active
        case checking(until: TimeInterval, forSave: Bool)
        case deferred(until: TimeInterval)
        case grace(until: TimeInterval)
    }

    private var phase = Phase.active
    private var power: Power = .unknown
    private var input: UInt64 = 0
    private var lastActivity: TimeInterval = 0
    private(set) var blocker: Answer?

    var checking: Bool {
        if case .checking = phase { return true }
        return false
    }

    var allowLock: Bool {
        switch phase {
        case .grace, .checking(_, true): return true
        default: return false
        }
    }

    /// The screen can lock before the grace period ends. If a busy Mac goes to the background
    /// on the user's behalf, let BackgroundWork finish before saving it.
    var saveOnExit: Bool { allowLock || blocker == .system || blocker == .display }

    mutating func update(now: TimeInterval, input: UInt64, power: Power, batteryMinutes: Int, pluggedMinutes: Int,
                         answer: Answer = .waiting) -> Action {
        let minutes = power == .battery ? batteryMinutes : power == .plugged ? pluggedMinutes : 0
        if input != self.input || power != self.power || minutes <= 0 {
            self = GuestSleep()
            self.input = input
            self.power = power
            lastActivity = now
            return .none
        }
        switch phase {
        case .active:
            guard now - lastActivity >= Double(minutes) * 60 else { return .none }
        case .deferred(let until):
            guard now >= until else { return .none }
        case .checking(let until, let forSave):
            if now < until && answer == .waiting { return .none }
            if now < until && answer == .clear {
                blocker = nil
                if forSave {
                    self = GuestSleep()
                    return .save
                }
                phase = .grace(until: now + Self.grace)
            } else {
                blocker = now < until ? answer : .unknown
                phase = .deferred(until: now + 15)
            }
            return .none
        case .grace(let until):
            guard now >= until else { return .none }
            phase = .checking(until: now + 10, forSave: true)
            return .checkBeforeSave
        }
        phase = .checking(until: now + 10, forSave: false)
        return .askToSleep
    }
}
