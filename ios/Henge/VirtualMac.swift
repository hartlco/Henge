import Foundation

// From JacobSalih/iDream (GPL-2.0), which aggregates the community forks of this repository.
// Trimmed to the identity alone: the portable/external-drive and memory parts of iDream's copy
// belong to later stages and are not here.

enum MacHardwareIdentity {
    struct Preset: Identifiable, Hashable {
        let id: String
        let title: String
        let productName: String
        let modelID: String
        let boardID: String
        let chipName: String
    }

    // The Mac Studio is the default: a desktop every macOS from Monterey on knows, and the profile the lab booted to
    // the desktop on Sequoia 24G90 (2026-12-12). Upstream's default, the 2026 MacBook Pro (Mac17,13), is newer than
    // Sequoia and stays a preset.
    static let defaultProductName = "Mac Studio"
    static let defaultModelID = "Mac13,1"
    static let defaultBoardID = "J375cAP"
    static let defaultChipName = "Apple M1 Max"

    static let presets: [Preset] = [
        Preset(id: "studio", title: "Mac Studio", productName: "Mac Studio", modelID: "Mac13,1", boardID: "J375cAP", chipName: "Apple M1 Max"),
        Preset(id: "pro14m5p", title: "Pro 14\" M5 Pro", productName: "MacBook Pro 14-inch", modelID: "Mac17,13", boardID: "J714AP", chipName: "Apple M5 Pro"),
        Preset(id: "mini", title: "Mac mini", productName: "Mac mini", modelID: "Macmini9,1", boardID: "J274AP", chipName: "Apple M1"),
        Preset(id: "imac24", title: "iMac 24\"", productName: "iMac", modelID: "iMac21,1", boardID: "J456AP", chipName: "Apple M1")
    ]

    private static let appleChars = Array("0123456789ABCDEFGHJKLMNPQRSTUVWXYZ")
    private static let serialPrefixes = ["C02", "FVF", "G8W", "H0Y", "W80", "Y02"]
    private static let appleOUIs: [[UInt8]] = [
        [0x3C, 0x22, 0xFB],
        [0xA4, 0x83, 0xE7],
        [0xF0, 0x18, 0x98],
        [0x88, 0x66, 0x5A],
        [0x14, 0x7D, 0xDA],
        [0xAC, 0xBC, 0x32]
    ]

    static func generateSerial() -> String {
        let prefix = serialPrefixes.randomElement() ?? "C02"
        var result = prefix
        for _ in 0..<7 {
            result.append(appleChars.randomElement() ?? "X")
        }
        return result
    }

    private static func appleValue(_ character: Character) -> Int? {
        appleChars.firstIndex(of: character)
    }

    static func isValidMLB(_ value: String, serial: String? = nil) -> Bool {
        let mlb = value.uppercased()
        guard mlb.count == 17,
              mlb.allSatisfy({ appleValue($0) != nil }) else { return false }
        if let serial {
            let cleanSerial = serial.uppercased().filter { appleValue($0) != nil }
            if cleanSerial.count >= 5 && !mlb.hasPrefix(String(cleanSerial.prefix(5))) {
                return false
            }
        }
        var sum = 0
        for (index, character) in mlb.enumerated() {
            guard let value = appleValue(character) else { return false }
            sum += ((index & 1) == (mlb.count & 1) ? 3 : 1) * value
        }
        return sum % 34 == 0
    }

    private static func mlbCheckCharacter(_ prefix16: String) -> Character {
        var sum = 0
        for (index, character) in prefix16.enumerated() {
            sum += ((index & 1) == 1 ? 3 : 1) * (appleValue(character) ?? 0)
        }
        return appleChars[(34 - sum % 34) % 34]
    }

    static func generateMLB(serial: String = "", boardID: String = defaultBoardID) -> String {
        let cleanSerial = serial.uppercased().filter { appleValue($0) != nil }
        let head5 = cleanSerial.count >= 5
            ? String(cleanSerial.prefix(5))
            : ((serialPrefixes.randomElement() ?? "C02") + "FE")
        let cleanBoard = boardID.uppercased().filter { appleValue($0) != nil }
        let boardTag = String((cleanBoard + "J714").prefix(4))
        var mid = ""
        for _ in 0..<7 {
            mid.append(appleChars.randomElement() ?? "M")
        }
        let base16 = head5 + String(mid.prefix(2)) + boardTag + String(mid.suffix(5))
        return base16 + String(mlbCheckCharacter(base16))
    }

    static func generateMacAddress() -> String {
        let oui = appleOUIs.randomElement() ?? [0x3C, 0x22, 0xFB]
        let b3 = UInt8.random(in: 0x01...0xFE)
        let b4 = UInt8.random(in: 0x01...0xFE)
        let b5 = UInt8.random(in: 0x01...0xF8)
        return String(format: "%02X:%02X:%02X:%02X:%02X:%02X", oui[0], oui[1], oui[2], b3, b4, b5)
    }

    static func generateECID() -> UInt64 {
        UInt64.random(in: 0x0001_0000_0000_0001...0x001F_FFFF_FFFF_FFFE)
    }

    static func normalizeMacAddress(_ raw: String?) -> String? {
        guard let raw else { return nil }
        let hex = raw.uppercased().filter { ("0"..."9").contains($0) || ("A"..."F").contains($0) }
        guard hex.count == 12 else { return nil }
        var pairs: [String] = []
        var idx = hex.startIndex
        for _ in 0..<6 {
            let next = hex.index(idx, offsetBy: 2)
            pairs.append(String(hex[idx..<next]))
            idx = next
        }
        return pairs.joined(separator: ":")
    }
}

/// A Mac made on the Mac (HengeVM or Henge) and brought over: its boot ROM,
/// disk and auxiliary storage, and the identity it was installed with.
///
/// The identity fields are the ones macOS, its Setup Assistant and Apple's servers read as
/// one machine: product name, model identifier, board id, chip, serial, board serial (MLB) and
/// the en0 MAC. Empty means "let the engine derive it from the ECID", which keeps a Mac's
/// identity even for one installed before this was a choice.
struct VirtualMac: Identifiable, Codable, Hashable {
    var id = UUID()
    var name: String
    var ecid: UInt64
    var seed: UInt64
    var ramMB: Int
    var diskBytes: Int64
    var added = Date()
    var osName: String?
    var lastUsed: Date?
    var soundEnabled: Bool?
    /// The size macOS is told its screen is. Macs made before this was a choice have none: 16:9.
    var screenWidth: Int?
    var screenHeight: Int?
    /// Old Retina configurations use the native panel unless More Space is selected.
    var retina: Bool?
    var retinaMoreSpace: Bool?
    /// About This Mac reports the device Henge runs on (its name and chip) instead of the
    /// virtual Mac. nil/false: the vmapple identity. Applied at the next boot.
    var reportHostIdentity: Bool?
    /// With reportHostIdentity: also report the device's model identifier (hw.model).
    /// Experimental — it may bring the device's icon, and may confuse macOS.
    var reportHostModelID: Bool?

    var hardwareProductName: String?
    var hardwareModelID: String?
    var hardwareBoardID: String?
    var hardwareChipName: String?
    var hardwareSerial: String?
    var hardwareMLB: String?
    var hardwareMacAddress: String?

    enum ScreenMode { case retina, moreSpace, performance, fit, wide }

    var screenMode: ScreenMode {
        get {
            if isRetina { return retinaMoreSpace == true ? .moreSpace : .retina }
            if Device.isPad, screen == Device.performanceScreen { return .performance }
            return screen == (1920, 1080) ? .wide : .fit
        }
        set {
            retina = newValue == .retina || newValue == .moreSpace
            retinaMoreSpace = newValue == .moreSpace ? true : nil
            // Keep the last non-Retina size as the fallback when moving a Mac to a phone.
            switch newValue {
            case .retina, .moreSpace: break
            case .performance: (screenWidth, screenHeight) = Device.performanceScreen
            case .fit: (screenWidth, screenHeight) = Device.fittingScreen
            case .wide: (screenWidth, screenHeight) = (1920, 1080)
            }
        }
    }

    /// Keep a saved Mac's mode independent of iPadOS Display Zoom and window size.
    /// Round in points before doubling so macOS can draw at exactly 2×.
    static var moreSpaceScreen: (width: Int, height: Int) {
        let panel = Device.retinaScreen
        let width = 1408
        let height = Int((Double(width * panel.height) / Double(panel.width)).rounded())
        return (width * 2, height * 2)
    }

    var isRetina: Bool { Device.isPad && retina == true }
    var screen: (width: Int, height: Int) {
        guard isRetina else { return (screenWidth ?? 1920, screenHeight ?? 1080) }
        return retinaMoreSpace == true ? Self.moreSpaceScreen : Device.retinaScreen
    }
    var aspect: CGFloat { CGFloat(screen.width) / CGFloat(screen.height) }

    var directory: URL { Machines.directory(for: id) }
    var rom: URL { directory.appendingPathComponent("AVPBooter.vmapple2.bin") }
    var disk: URL { directory.appendingPathComponent("disk.img") }
    var aux: URL { directory.appendingPathComponent("auxiliary.bin") }

    var resolvedProductName: String {
        let trimmed = hardwareProductName?.trimmingCharacters(in: .whitespacesAndNewlines) ?? ""
        if !trimmed.isEmpty { return String(trimmed.prefix(23)) }
        if reportHostIdentity == true { return String(Device.marketingName.prefix(23)) }
        return MacHardwareIdentity.defaultProductName
    }

    var resolvedModelID: String {
        let trimmed = hardwareModelID?.trimmingCharacters(in: .whitespacesAndNewlines) ?? ""
        if !trimmed.isEmpty { return String(trimmed.prefix(13)) }
        if reportHostIdentity == true, reportHostModelID == true {
            return String(Device.snappedModelIdentifier(forOS: osName).prefix(13))
        }
        return MacHardwareIdentity.defaultModelID
    }

    var resolvedBoardID: String {
        let trimmed = hardwareBoardID?.trimmingCharacters(in: .whitespacesAndNewlines) ?? ""
        return trimmed.isEmpty ? MacHardwareIdentity.defaultBoardID : String(trimmed.prefix(16))
    }

    var resolvedChipName: String {
        let trimmed = hardwareChipName?.trimmingCharacters(in: .whitespacesAndNewlines) ?? ""
        if !trimmed.isEmpty { return String(trimmed.prefix(31)) }
        if reportHostIdentity == true, let hostChip = Device.chipName, !hostChip.isEmpty {
            return String(hostChip.prefix(31))
        }
        return MacHardwareIdentity.defaultChipName
    }

    /// The serial the engine is given. Empty until `ensureHardwareIdentity` makes one: the engine then
    /// derives one from the ECID. Never a fresh random value, which would give the Mac a new serial
    /// every time it starts.
    var resolvedSerial: String {
        let trimmed = hardwareSerial?.trimmingCharacters(in: .whitespacesAndNewlines).uppercased() ?? ""
        return String(trimmed.prefix(20))
    }

    /// Empty (the engine derives it) unless a valid board serial that follows the serial was saved.
    var resolvedMLB: String {
        let trimmed = hardwareMLB?.trimmingCharacters(in: .whitespacesAndNewlines).uppercased() ?? ""
        return MacHardwareIdentity.isValidMLB(trimmed, serial: resolvedSerial) ? trimmed : ""
    }

    /// Empty (the engine derives it from the ECID) unless one was saved.
    var resolvedMacAddress: String {
        MacHardwareIdentity.normalizeMacAddress(hardwareMacAddress) ?? ""
    }

    var formattedECID: String { String(format: "0x%016llX", ecid) }

    /// Fills any identity part that is missing, once, and says whether it wrote anything.
    @discardableResult
    mutating func ensureHardwareIdentity() -> Bool {
        var changed = false
        if hardwareProductName?.trimmingCharacters(in: .whitespacesAndNewlines).isEmpty ?? true {
            hardwareProductName = (reportHostIdentity == true)
                ? String(Device.marketingName.prefix(23))
                : MacHardwareIdentity.defaultProductName
            changed = true
        }
        if hardwareModelID?.trimmingCharacters(in: .whitespacesAndNewlines).isEmpty ?? true {
            hardwareModelID = (reportHostIdentity == true && reportHostModelID == true)
                ? String(Device.snappedModelIdentifier(forOS: osName).prefix(13))
                : MacHardwareIdentity.defaultModelID
            changed = true
        }
        if hardwareBoardID?.trimmingCharacters(in: .whitespacesAndNewlines).isEmpty ?? true {
            hardwareBoardID = MacHardwareIdentity.defaultBoardID
            changed = true
        }
        if hardwareChipName?.trimmingCharacters(in: .whitespacesAndNewlines).isEmpty ?? true {
            hardwareChipName = (reportHostIdentity == true ? Device.chipName : nil) ?? MacHardwareIdentity.defaultChipName
            changed = true
        }
        if hardwareSerial?.trimmingCharacters(in: .whitespacesAndNewlines).isEmpty ?? true {
            hardwareSerial = MacHardwareIdentity.generateSerial()
            changed = true
        }
        if !MacHardwareIdentity.isValidMLB(hardwareMLB ?? "", serial: resolvedSerial) {
            hardwareMLB = MacHardwareIdentity.generateMLB(serial: resolvedSerial, boardID: resolvedBoardID)
            changed = true
        }
        if MacHardwareIdentity.normalizeMacAddress(hardwareMacAddress) == nil {
            hardwareMacAddress = MacHardwareIdentity.generateMacAddress()
            changed = true
        }
        return changed
    }

    /// A whole new identity for this Mac. The ECID stays unless asked: the disk was installed
    /// under it, and a new one would give the guest a Mac it has never booted.
    mutating func regenerateHardwareIdentity(resetECID: Bool = false) {
        if (hardwareProductName ?? "").isEmpty { hardwareProductName = MacHardwareIdentity.defaultProductName }
        if (hardwareModelID ?? "").isEmpty { hardwareModelID = MacHardwareIdentity.defaultModelID }
        if (hardwareBoardID ?? "").isEmpty { hardwareBoardID = MacHardwareIdentity.defaultBoardID }
        if (hardwareChipName ?? "").isEmpty { hardwareChipName = MacHardwareIdentity.defaultChipName }
        let newSerial = MacHardwareIdentity.generateSerial()
        hardwareSerial = newSerial
        hardwareMLB = MacHardwareIdentity.generateMLB(serial: newSerial, boardID: resolvedBoardID)
        hardwareMacAddress = MacHardwareIdentity.generateMacAddress()
        if resetECID { ecid = MacHardwareIdentity.generateECID() }
    }
}
