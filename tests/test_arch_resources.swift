import Foundation

@main struct TestOmarchyResources {
    static func main() {
        let suite = "Henge.OmarchyResources.Tests.\(UUID().uuidString)"
        let defaults = UserDefaults(suiteName: suite)!
        defer { defaults.removePersistentDomain(forName: suite) }

        defaults.set(6, forKey: "henge.cpus")
        precondition(OmarchyResources.memoryChoices == 2...16 && OmarchyResources.cpuChoices == 1...4)
        defaults.set(5, forKey: "henge.arch.memoryGB")
        defaults.set(3, forKey: "henge.arch.cpus")
        precondition(OmarchyResources.memoryKey == "henge.omarchy.memoryGB")
        precondition(OmarchyResources.cpuKey == "henge.omarchy.cpus")
        precondition(OmarchyResources.retinaKey == "henge.omarchy.retina")
        precondition(OmarchyResources.soundKey == "henge.omarchy.audio")
        precondition(OmarchyResources.pointerKey == "henge.omarchy.capturePointer")
        precondition(OmarchyResources.hintsKey == "henge.omarchy.controlHints")
        let original = OmarchyResources.load(from: defaults)
        precondition(original.ramMB == 2048 && original.cpus == 2)
        for memoryGB in OmarchyResources.memoryChoices {
            for cpus in OmarchyResources.cpuChoices {
                defaults.set(memoryGB, forKey: OmarchyResources.memoryKey)
                defaults.set(cpus, forKey: OmarchyResources.cpuKey)
                let resources = OmarchyResources.load(from: defaults)
                precondition(resources.ramMB == UInt64(memoryGB) * 1024 && resources.cpus == cpus)
            }
        }
        let running = OmarchyResources.load(from: defaults)
        for bad in [-1, 0, 1, 17, Int.max] {
            defaults.set(bad, forKey: OmarchyResources.memoryKey)
            precondition(OmarchyResources.load(from: defaults) == OmarchyResources(memoryGB: 2, cpus: 4))
        }
        defaults.set(6, forKey: OmarchyResources.memoryKey)
        for bad in [-1, 0, 5, Int.max] {
            defaults.set(bad, forKey: OmarchyResources.cpuKey)
            precondition(OmarchyResources.load(from: defaults) == OmarchyResources(memoryGB: 6, cpus: 2))
        }
        precondition(running.ramMB == 16384 && running.cpus == 4)
        precondition(defaults.integer(forKey: "henge.arch.memoryGB") == 5)
        precondition(defaults.integer(forKey: "henge.arch.cpus") == 3)
        precondition(defaults.integer(forKey: "henge.cpus") == 6)
        print("Omarchy defaults, 60 combinations, invalid settings and guest isolation passed")
    }
}
