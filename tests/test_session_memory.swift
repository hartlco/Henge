@main
struct TestSessionMemory {
    static func main() {
        var sample = SessionMemory(windows: 2, waitMS: 350, readMB: 40, guestPressure: 1)
        func suggestion(_ ram: UInt64 = 8192, _ normal: Int = 6) -> Int? {
            sample.suggestion(runningMB: ram, suggestedGB: normal)
        }
        precondition(!sample.repeated && suggestion() == nil)
        sample.windows = 3
        precondition(sample.repeated && suggestion() == 6)
        precondition(suggestion(6144) == nil && suggestion(6656) == nil)
        precondition(suggestion(8192, 8) == nil && suggestion(4096, 3) == nil)
        for pressure: Int32 in [0, 2, 4, 7] {
            sample.guestPressure = pressure
            precondition(suggestion() == nil)
            precondition((sample.guestSummary != nil) == [2, 4].contains(pressure))
        }
        sample.guestPressure = 1
        sample.guestSwapMB = 256
        precondition(suggestion() == nil)
        sample.guestSwapMB = 0
        sample.waitMS = 99
        precondition(!sample.repeated && suggestion() == nil)
        print("Session memory advice: all checks passed")
    }
}
