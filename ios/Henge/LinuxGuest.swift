import Foundation

/// A Linux machine's identity follows it from the picker through installation,
/// boot and guest-initiated restarts. Keep the original Arch paths and keys.
enum LinuxGuest: String, CaseIterable, Sendable {
    case arch
    case omarchy

    var name: String { self == .arch ? "Arch Linux" : "Omarchy" }
    var shortName: String { self == .arch ? "Arch" : name }
    var folder: String { self == .arch ? "ArchLinux" : "Omarchy" }

    // Leave room for extraction, the populated disk, and the default RAM file.
    var setupGiB: Int64 { self == .arch ? 6 : 10 }

    var defaultRetina: Bool { self == .omarchy }
    var memoryKey: String { "henge.\(rawValue).memoryGB" }
    var cpuKey: String { "henge.\(rawValue).cpus" }
    var soundKey: String { "henge.\(rawValue).audio" }
    var retinaKey: String { "henge.\(rawValue).retina" }
    var pointerKey: String { "henge.\(rawValue).capturePointer" }
    var hintsKey: String { "henge.\(rawValue).controlHints" }
}
