import Foundation

/// Keep the original Omarchy preferences across app updates.
struct OmarchyResources: Equatable, Sendable {
    static let memoryKey = "henge.omarchy.memoryGB"
    static let cpuKey = "henge.omarchy.cpus"
    static let soundKey = "henge.omarchy.audio"
    static let retinaKey = "henge.omarchy.retina"
    static let pointerKey = "henge.omarchy.capturePointer"
    static let hintsKey = "henge.omarchy.controlHints"

    static let memoryChoices = 2...16
    // The Omarchy kernel was built with CONFIG_NR_CPUS=4.
    static let cpuChoices = 1...4
    static let defaultMemoryGB = 2
    static let defaultCPUs = 2

    let memoryGB: Int
    let cpus: Int
    var ramMB: UInt64 { UInt64(memoryGB) * 1024 }

    init(memoryGB: Int, cpus: Int) {
        self.memoryGB = Self.memoryChoices.contains(memoryGB) ? memoryGB : Self.defaultMemoryGB
        self.cpus = Self.cpuChoices.contains(cpus) ? cpus : Self.defaultCPUs
    }

    static func load(from defaults: UserDefaults = .standard) -> Self {
        Self(memoryGB: defaults.integer(forKey: memoryKey), cpus: defaults.integer(forKey: cpuKey))
    }
}
