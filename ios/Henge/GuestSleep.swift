import Foundation

/// One foreground session. Check with macOS at the idle deadline and again before falling back to
/// Pause. A busy reply starts a fresh attempt later, never a countdown to a forced pause.
struct GuestSleep {
    static let batteryKey = "henge.guestSleep.batteryMinutes"
    static let pluggedKey = "henge.guestSleep.pluggedMinutes"
    static let lockKey = "henge.guestSleep.displayLock"
    static let defaultMinutes = 5
    static let grace: TimeInterval = 60

    enum Power { case battery, plugged, unknown }
    enum Answer: Int32 { case waiting, clear, system, display, unknown } // host/share.h
    enum Action { case none, askToSleep, checkBeforeSave, checkDisplay, save }
    enum Recovery: Int32 { case failed = -1, none, saving, saved } // henge_vm_sleep_save_status
    enum DisplayLock: String {
        case never, battery, always

        func enabled(on power: Power) -> Bool {
            switch power {
            case .battery: return self != .never
            case .plugged: return self == .always
            case .unknown: return false
            }
        }
    }

    enum Display {
        case on, checkHelper, quietWithoutHelper
    }

    func keepScreenAwake(asleep: Bool, recovery: Recovery, lockDuringSleep: Bool) -> Bool {
        if asleep { return !lockDuringSleep || recovery != .saved }
        return !allowLock
    }
    private enum Phase {
        case active
        case checking(until: TimeInterval, forSave: Bool)
        case checkingDisplay(until: TimeInterval)
        case deferred(until: TimeInterval)
        case grace(until: TimeInterval)
    }

    private var phase = Phase.active
    private var power: Power = .unknown
    private var input: UInt64 = 0
    private var lastActivity: TimeInterval = 0
    private var display = Display.on
    private var checkDisplayAt: TimeInterval = 0
    private(set) var displayCleared = false
    private(set) var blocker: Answer?

    var checking: Bool {
        if case .checking = phase { return true }
        if case .checkingDisplay = phase { return true }
        return false
    }

    var allowLock: Bool {
        switch phase {
        case .grace, .checking(_, true): return true
        default: return displayCleared
        }
    }

    /// Auto-Lock can happen while macOS is awake. Save on that transition
    /// even when the ordinary app switch is set to pause only in memory.
    var saveOnExit: Bool { allowLock || blocker == .system || blocker == .display }

    mutating func update(now: TimeInterval, input: UInt64, power: Power, batteryMinutes: Int, pluggedMinutes: Int,
                         answer: Answer = .waiting, display: Display = .on) -> Action {
        let minutes = power == .battery ? batteryMinutes : power == .plugged ? pluggedMinutes : 0
        if input != self.input || power != self.power || (minutes <= 0 && display == .on) {
            self = GuestSleep()
            self.input = input
            self.power = power
            lastActivity = now
            return .none
        }
        if display != self.display {
            self.display = display
            displayCleared = false
            checkDisplayAt = now + (display == .quietWithoutHelper ? 10 : 0)
            if case .checkingDisplay = phase {
                phase = .active
                blocker = nil
            }
        }
        // A hardware display-off signal is available without the helper.
        // Require ten quiet seconds there and never ask macOS to sleep on
        // the strength of the display signal alone.
        if display == .quietWithoutHelper && now >= checkDisplayAt {
            displayCleared = blocker != .system && blocker != .display
        }
        switch phase {
        case .active:
            if minutes <= 0 || now - lastActivity < Double(minutes) * 60 {
                guard display == .checkHelper, now >= checkDisplayAt else { return .none }
                phase = .checkingDisplay(until: now + 10)
                return .checkDisplay
            }
        case .checkingDisplay(let until):
            if now < until && answer == .waiting { return .none }
            displayCleared = now < until && answer == .clear
            blocker = displayCleared ? nil : (now < until ? answer : .unknown)
            checkDisplayAt = now + 15
            phase = .active
            return .none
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
                if display != .quietWithoutHelper || blocker != .unknown { displayCleared = false }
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
