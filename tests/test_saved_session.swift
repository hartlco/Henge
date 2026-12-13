import Foundation

// Use a real folder and a small stand-in for the engine's header. test_vm_lifecycle
// exercises the actual binary format, disk checks and single-use handoff.
struct VirtualMac {
    let directory: URL
    let id = UUID()
    var ramMB = 8192
    var soundEnabled: Bool? = true
    var screen = (width: 1920, height: 1080)
    let isRetina = false
    let reportHostIdentity: Bool? = false
    let resolvedModelID = "Macmini9,1"
    var resolvedSerial = "original"
    let resolvedMacAddress = "00:00:00:00:00:01"
}

func henge_vm_saved_requirements(_ path: String, _ ram: inout UInt64, _ cpus: inout Int32) -> Int32 {
    guard let contents = try? String(contentsOfFile: path, encoding: .utf8), !contents.isEmpty else { return -1 }
    if contents == "incompatible" { return -3 }
    ram = 6144
    cpus = 3
    return 0
}

func henge_vm_saved_ok(_ path: String, _ id: String, _ bytes: UnsafeMutablePointer<UInt64>?, _ at: inout Int64) -> Int32 {
    guard let contents = try? String(contentsOfFile: path, encoding: .utf8) else { return -1 }
    guard contents == id else { return -2 }
    at = 123456
    return 0
}

@main
struct SavedSessionTests {
    static func main() throws {
        let files = FileManager.default
        let folder = files.temporaryDirectory.appendingPathComponent(UUID().uuidString)
        try files.createDirectory(at: folder, withIntermediateDirectories: false)
        defer { try? files.removeItem(at: folder) }
        var mac = VirtualMac(directory: folder)
        let file = SavedSession.file(for: mac)
        let part = file.appendingPathExtension("part")
        try Data([1]).write(to: part)
        guard case .fresh = SavedSession.check(mac) else { fatalError("Partial save offered as a session") }
        try Data().write(to: file)
        guard case .blocked = SavedSession.check(mac) else { fatalError("Incomplete save allowed a boot") }
        try Data("incompatible".utf8).write(to: file)
        guard case .blocked = SavedSession.check(mac) else { fatalError("Incompatible save allowed a boot") }

        let id = SavedSession.ident(for: mac, ramMB: 6144, cpus: 3, sound: false)
        try Data(id.utf8).write(to: file)
        guard case .blocked = SavedSession.check(mac, availableMB: 4096) else { fatalError("Insufficient RAM") }
        mac.ramMB = 4096
        guard case .settingsMismatch = SavedSession.check(mac) else { fatalError("Changed RAM") }
        mac.ramMB = 8192
        mac.screen.width = 1440
        guard case .settingsMismatch = SavedSession.check(mac) else { fatalError("Changed screen") }
        mac.screen.width = 1920
        mac.resolvedSerial = "other"
        guard case .settingsMismatch = SavedSession.check(mac) else { fatalError("Changed identity") }
        mac.resolvedSerial = "original"
        SavedSession.removePartialSave(for: mac)
        precondition(!files.fileExists(atPath: part.path))
        guard case .resume(let saved) = SavedSession.check(mac, availableMB: 8192) else { fatalError("Retry") }
        precondition(saved.ramMB == 6144 && saved.cpus == 3 && !saved.sound && saved.id == id)
        precondition(SavedSession.hasSave(for: mac) && SavedSession.discard(for: mac))
        guard case .fresh = SavedSession.check(mac) else { fatalError("Confirmed discard") }

        try files.createDirectory(at: file, withIntermediateDirectories: false)
        precondition(!SavedSession.discard(for: mac) && SavedSession.hasSave(for: mac))
        print("Saved session preflight and recovery choices passed")
    }
}
