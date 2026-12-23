import Foundation

/// A Mac owns one single-use recovery file. The engine rechecks the disk and virtual
/// hardware during restore. This preflight decides what the app may try to start.
struct SavedSession {
    let at: Date
    let ramMB: UInt64
    let cpus: Int
    let sound: Bool
    let id: String

    static func file(for mac: VirtualMac) -> URL { mac.directory.appendingPathComponent("resume.hsnap") }

    static func ident(for mac: VirtualMac, ramMB: UInt64, cpus: Int, sound: Bool) -> String {
        "Henge mac \(mac.id.uuidString) ram \(ramMB) cpus \(cpus) "
            + "screen \(mac.screen.width)x\(mac.screen.height) retina \(mac.isRetina)" + (sound ? "" : " sound off")
            + identity(of: mac)
    }

    private static func identity(of mac: VirtualMac) -> String {
        guard mac.reportHostIdentity != true else { return "" }
        return " identity \(mac.resolvedModelID) \(mac.resolvedSerial) \(mac.resolvedMacAddress)"
    }

    enum Start {
        case fresh
        case resume(SavedSession)
        case blocked(String)
        case settingsMismatch(String)
    }

    /// The saved Mac may have been given less RAM than configured. Recreate that exact
    /// size even if more fits now. Only absence of the file authorizes a fresh start.
    static func check(_ mac: VirtualMac, availableMB: UInt64 = .max) -> Start {
        guard hasSave(for: mac) else { return .fresh }
        let path = file(for: mac).path
        var ram: UInt64 = 0
        var cpus: Int32 = 0
        let unreadable = Start.blocked("The save could not be read or is incomplete.")
        switch henge_vm_saved_requirements(path, &ram, &cpus) {
        case -3: return .blocked("This version of henge-ngx gives the Mac different hardware.")
        case 0 where ram >= 1024: break
        default: return unreadable
        }
        guard ram <= mac.ramMB else {
            return .settingsMismatch("The save needs \(ram) MB of memory. Increase this Mac’s memory in Settings.")
        }
        guard ram <= availableMB else {
            return .blocked("This save needs \(ram) MB of memory. Only \(availableMB) MB fits right now. Free up storage or memory and try again.")
        }
        let preferred = mac.soundEnabled ?? true
        for sound in [preferred, !preferred] {
            let id = ident(for: mac, ramMB: ram, cpus: Int(cpus), sound: sound)
            var at: Int64 = 0
            switch henge_vm_saved_ok(path, id, nil, &at) {
            case 0:
                if sound && getenv("HV_NO_SOUND") != nil { return .blocked("The saved Mac needs its sound device.") }
                let date = Date(timeIntervalSince1970: TimeInterval(at))
                return .resume(SavedSession(at: date, ramMB: ram, cpus: Int(cpus), sound: sound, id: id))
            case -2: continue
            default: return unreadable
            }
        }
        return .settingsMismatch("The screen or Mac identity has changed. Restore the original settings and try again.")
    }

    /// Whether a file is there at all (the Home screen's hint; the start checks it properly).
    static func hasSave(for mac: VirtualMac) -> Bool {
        // A locked or temporarily inaccessible file must never authorize a cold boot.
        var info = stat()
        return lstat(file(for: mac).path, &info) == 0 || errno != ENOENT
    }

    /// When the file there was written, for the Home screen.
    static func savedAt(for mac: VirtualMac) -> Date? {
        (try? FileManager.default.attributesOfItem(atPath: file(for: mac).path))?[.modificationDate] as? Date
    }

    /// The file, and a half-written one from a save iOS cut short (the engine writes beside it, then renames).
    static func discard(for mac: VirtualMac) -> Bool {
        guard unlink(file(for: mac).path) == 0 || errno == ENOENT else { return false }
        removePartialSave(for: mac)
        return true
    }

    static func removePartialSave(for mac: VirtualMac) {
        unlink(file(for: mac).path + ".part")
    }
}
