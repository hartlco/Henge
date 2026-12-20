import Foundation

/// Each Linux guest has independent settings, separate from the Mac machines.
struct ArchResources: Equatable, Sendable {
    static let memoryChoices = 2...16
    // Both released Arch kernels were built with CONFIG_NR_CPUS=4.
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

    static func load(for guest: LinuxGuest, from defaults: UserDefaults = .standard) -> Self {
        Self(memoryGB: defaults.integer(forKey: guest.memoryKey), cpus: defaults.integer(forKey: guest.cpuKey))
    }
}
