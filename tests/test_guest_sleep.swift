import Foundation

@main
struct GuestSleepTests {
    static func main() {
        var policy = GuestSleep()
        precondition(policy.keepScreenAwake(asleep: false, recovery: .none, lockDuringSleep: true))
        precondition(policy.keepScreenAwake(asleep: true, recovery: .saving, lockDuringSleep: true))
        precondition(!policy.keepScreenAwake(asleep: true, recovery: .saved, lockDuringSleep: true))
        precondition(policy.keepScreenAwake(asleep: true, recovery: .saved, lockDuringSleep: false))
        var input: UInt64 = 0
        func step(_ at: TimeInterval, _ answer: GuestSleep.Answer = .waiting, power: GuestSleep.Power = .battery,
                  battery: Int = GuestSleep.defaultMinutes, plugged: Int = 0) -> GuestSleep.Action {
            policy.update(now: at, input: input, power: power, batteryMinutes: battery, pluggedMinutes: plugged, answer: answer)
        }

        precondition(step(0) == .none && step(299) == .none)
        input += 1
        precondition(step(300) == .none && step(599) == .none)
        precondition(step(600) == .askToSleep && policy.checking && !policy.allowLock)
        precondition(step(601, .system) == .none && policy.blocker == .system && !policy.allowLock && policy.saveOnExit)
        precondition(step(615) == .none && step(616) == .askToSleep)
        precondition(step(617, .clear) == .none && policy.allowLock && policy.saveOnExit)
        // Sleep can arrive during the helper's grace period. Hold Auto-Lock until the write finishes.
        precondition(policy.keepScreenAwake(asleep: true, recovery: .saving, lockDuringSleep: true))
        precondition(!policy.keepScreenAwake(asleep: true, recovery: .saved, lockDuringSleep: true))
        precondition(step(676) == .none && step(677) == .checkBeforeSave)
        precondition(step(678, .display) == .none && policy.blocker == .display && !policy.allowLock)
        precondition(step(693) == .askToSleep && step(694, .clear) == .none)
        precondition(step(754) == .checkBeforeSave && step(755, .clear) == .save)
        precondition(step(756, .clear) == .none && !policy.checking && !policy.saveOnExit)

        // Activity cancels the grace period, even when a clear reply is in flight.
        precondition(step(1056) == .askToSleep && step(1057, .clear) == .none)
        input += 1
        precondition(step(1117) == .none && !policy.allowLock)
        precondition(step(1417) == .askToSleep && step(1418, .clear) == .none)
        precondition(step(1478) == .checkBeforeSave)
        input += 1
        precondition(step(1479, .clear) == .none && !policy.checking && !policy.saveOnExit)

        // Neither a missing helper nor a late clear can authorize a pause.
        precondition(step(1779) == .askToSleep && step(1789, .clear) == .none)
        precondition(policy.blocker == .unknown && !policy.allowLock && !policy.saveOnExit)
        precondition(step(1804) == .askToSleep && step(1805, .unknown) == .none && policy.blocker == .unknown)
        precondition(step(1820) == .askToSleep && step(1821, .clear) == .none)
        precondition(step(1881) == .checkBeforeSave && step(1891) == .none && policy.blocker == .unknown)

        // A power transition gets its own full interval. Unknown and Never have no deadline.
        precondition(step(1900, power: .plugged) == .none && step(8000, power: .plugged) == .none)
        precondition(step(8001, power: .unknown) == .none && step(9000, power: .unknown) == .none)
        precondition(step(9001, battery: 0) == .none && step(9999, battery: 0) == .none)
        precondition(step(10000, power: .plugged, plugged: 15) == .none)
        precondition(step(10899, power: .plugged, plugged: 15) == .none)
        precondition(step(10900, power: .plugged, plugged: 15) == .askToSleep)
        precondition(step(10901, .clear) == .none && !policy.allowLock)
        precondition(step(10961, battery: 1) == .askToSleep)
        testDisplaySleep()
        print("Guest sleep policy passed")
    }

    static func testDisplaySleep() {
        precondition(GuestSleep.DisplayLock.battery.enabled(on: .battery))
        precondition(!GuestSleep.DisplayLock.battery.enabled(on: .plugged))
        precondition(!GuestSleep.DisplayLock.always.enabled(on: .unknown))
        precondition(GuestSleep.DisplayLock.always.enabled(on: .plugged))
        precondition(!GuestSleep.DisplayLock.never.enabled(on: .battery))
        var policy = GuestSleep()
        var input: UInt64 = 10
        func step(_ at: TimeInterval, _ panel: GuestSleep.Display, _ answer: GuestSleep.Answer = .waiting,
                  _ minutes: Int = 0) -> GuestSleep.Action {
            policy.update(now: at, input: input, power: .battery, batteryMinutes: minutes,
                          pluggedMinutes: 0, answer: answer, display: panel)
        }
        precondition(step(0, .on) == .none)
        // A display-only check must never ask macOS to go to sleep.
        precondition(step(10, .checkHelper) == .checkDisplay && !policy.allowLock)
        precondition(step(12, .checkHelper, .system) == .none && !policy.allowLock)
        precondition(step(26, .checkHelper) == .none)
        precondition(step(27, .checkHelper) == .checkDisplay)
        precondition(step(28, .checkHelper, .clear) == .none && policy.allowLock && policy.saveOnExit)
        precondition(step(43, .checkHelper) == .checkDisplay && policy.allowLock)
        precondition(step(44, .checkHelper, .display) == .none && !policy.allowLock)
        precondition(step(59, .checkHelper) == .checkDisplay)
        precondition(step(69, .checkHelper, .clear) == .none && !policy.allowLock)
        precondition(step(84, .checkHelper) == .checkDisplay)
        input += 1
        precondition(step(85, .checkHelper, .clear) == .none && !policy.allowLock && !policy.checking)
        precondition(step(86, .checkHelper) == .checkDisplay)
        precondition(step(88, .on, .clear) == .none && !policy.allowLock && !policy.checking)
        // Absent helper. Busy work, audio, input or a lit screen break the quiet period.
        precondition(step(100, .quietWithoutHelper) == .none)
        precondition(step(109, .quietWithoutHelper) == .none && !policy.allowLock)
        precondition(step(110, .on) == .none && !policy.allowLock)
        precondition(step(111, .quietWithoutHelper) == .none && !policy.allowLock)
        precondition(step(121, .quietWithoutHelper) == .none && policy.allowLock && policy.saveOnExit)
        precondition(policy.keepScreenAwake(asleep: true, recovery: .saving, lockDuringSleep: true))
        precondition(policy.keepScreenAwake(asleep: true, recovery: .failed, lockDuringSleep: true))
        precondition(!policy.keepScreenAwake(asleep: true, recovery: .saved, lockDuringSleep: true))
        precondition(step(122, .on) == .none && !policy.allowLock && !policy.saveOnExit)
        // Display sleep never overrides a timed guest sleep or reuses its reply.
        precondition(step(140, .checkHelper, .waiting, 1) == .checkDisplay)
        precondition(step(142, .checkHelper, .clear, 1) == .none && policy.displayCleared)
        precondition(step(182, .checkHelper, .waiting, 1) == .askToSleep)
        precondition(step(183, .checkHelper, .system, 1) == .none && !policy.allowLock)
        precondition(step(198, .checkHelper, .waiting, 1) == .askToSleep)
        precondition(step(199, .checkHelper, .clear, 1) == .none && policy.allowLock)
        precondition(step(259, .checkHelper, .waiting, 1) == .checkBeforeSave)
        precondition(step(260, .checkHelper, .clear, 1) == .save && !policy.allowLock)
    }
}
