/// Read-only evidence for Details. A memory setting can only be changed on the stopped Mac.
struct SessionMemory: Equatable {
    var windows: UInt32 = 0
    var waitMS: UInt32 = 0
    var readMB: UInt32 = 0
    var decompressedMB: UInt32 = 0
    var guestPressure: Int32 = 0
    var guestSwapMB: UInt32 = 0

    var guestSummary: String? {
        let level: String
        switch guestPressure {
        case 1: level = "Normal"
        case 2: level = "Elevated"
        case 4: level = "Critical"
        default: return nil
        }
        return "\(level) · \(guestSwapMB) MB swap"
    }

    var repeated: Bool { windows >= 3 && waitMS >= 100 }

    /// A busy guest can get slower with less RAM. Keep the existing recommendation for
    /// this iPad, and offer it as a comparison only when both sides have reported.
    func suggestion(runningMB: UInt64, suggestedGB: Int) -> Int? {
        guard repeated, guestPressure == 1, guestSwapMB < 256, suggestedGB >= 4,
              runningMB >= UInt64(suggestedGB + 1) * 1024 else { return nil }
        return suggestedGB
    }
}
