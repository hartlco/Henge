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
        print("Guest sleep policy passed")
    }
}
