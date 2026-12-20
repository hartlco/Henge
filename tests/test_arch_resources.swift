import Foundation

@main struct TestArchResources {
    static func main() {
        let suite = "Henge.ArchResources.Tests.\(UUID().uuidString)"
        let defaults = UserDefaults(suiteName: suite)!
        defer { defaults.removePersistentDomain(forName: suite) }

        defaults.set(6, forKey: "henge.cpus")
        precondition(ArchResources.memoryChoices == 2...16 && ArchResources.cpuChoices == 1...4)
        var keys = Set<String>()
        for guest in LinuxGuest.allCases {
            let original = ArchResources.load(for: guest, from: defaults)
            precondition(original.ramMB == 2048 && original.cpus == 2)
            for key in [guest.memoryKey, guest.cpuKey, guest.soundKey, guest.retinaKey, guest.pointerKey, guest.hintsKey] {
                precondition(keys.insert(key).inserted)
            }
            for memoryGB in ArchResources.memoryChoices {
                for cpus in ArchResources.cpuChoices {
                    defaults.set(memoryGB, forKey: guest.memoryKey)
                    defaults.set(cpus, forKey: guest.cpuKey)
                    let resources = ArchResources.load(for: guest, from: defaults)
                    precondition(resources.ramMB == UInt64(memoryGB) * 1024 && resources.cpus == cpus)
                }
            }
            let running = ArchResources.load(for: guest, from: defaults)
            for bad in [-1, 0, 1, 17, Int.max] {
                defaults.set(bad, forKey: guest.memoryKey)
                precondition(ArchResources.load(for: guest, from: defaults) == ArchResources(memoryGB: 2, cpus: 4))
            }
            defaults.set(6, forKey: guest.memoryKey)
            for bad in [-1, 0, 5, Int.max] {
                defaults.set(bad, forKey: guest.cpuKey)
                precondition(ArchResources.load(for: guest, from: defaults) == ArchResources(memoryGB: 6, cpus: 2))
            }
            precondition(running.ramMB == 16384 && running.cpus == 4)
        }
        let arch = LinuxGuest.arch
        precondition(arch.setupGiB == 6 && LinuxGuest.omarchy.setupGiB == 10)
        precondition(!arch.defaultRetina && LinuxGuest.omarchy.defaultRetina)
        precondition(arch.retinaKey == "henge.arch.retina" && arch.soundKey == "henge.arch.audio")
        precondition(arch.pointerKey == "henge.arch.capturePointer" && arch.hintsKey == "henge.arch.controlHints")
        defaults.set(5, forKey: "henge.arch.memoryGB")
        defaults.set(3, forKey: "henge.arch.cpus")
        precondition(ArchResources.load(for: .arch, from: defaults) == ArchResources(memoryGB: 5, cpus: 3))
        precondition(ArchResources.load(for: .omarchy, from: defaults) == ArchResources(memoryGB: 6, cpus: 2))
        precondition(defaults.integer(forKey: "henge.cpus") == 6)
        print("Linux resources: defaults, 120 combinations, invalid settings and guest isolation passed")
    }
}
