import Foundation
import UIKit

/// How much RAM a Mac gets. The engine first asks the kernel to leave it out of Henge's footprint,
/// which is allowed once a debugger has attached (how JIT is turned on). If that is refused it uses
/// a file beside the disk: iOS's memory limit does not count a mapped file's pages either.
enum GuestMemory {
    /// Points the engine at the file (it is unlinked as soon as it is open) and returns the size that fits.
    static func prepare(_ mac: VirtualMac) -> UInt64 {
        prepare(directory: mac.directory, requestedMB: UInt64(mac.ramMB))
    }

    static func prepare(directory: URL, requestedMB: UInt64) -> UInt64 {
        let file = directory.appendingPathComponent("ram.tmp")
        setenv("HV_RAM_FILE", file.path, 1)
        let free = (try? directory.resourceValues(forKeys: [.volumeAvailableCapacityForImportantUsageKey]))?
            .volumeAvailableCapacityForImportantUsage ?? 0
        let room = free > 0 ? UInt64(max(free - (2 << 30), 0)) >> 20 : UInt64.max
        // The address space held for Mac apps since JIT came on would otherwise leave only ~2.5 GB in one piece.
        henge_ios_release_high_hold()
        let reach = henge_largest_mapping_mb()
        let ram = min(requestedMB, room, reach > 512 ? reach - 512 : 0) / 512 * 512
        HengeLog.log("session", "guest RAM \(ram) MB (asked \(requestedMB), disk room \(room), largest mapping \(reach))")
        return ram
    }
}

/// machine.json in an exported folder (tools/export_ios.sh writes it).
private struct MachineFile: Codable {
    var name: String?
    var ecid: UInt64
    var seed: UInt64?
    var ramMB: Int?
    var diskBytes: Int64?
    var soundEnabled: Bool?
    // These mark the full VirtualMac format. A malformed record in that
    // format must not silently fall back to a newly configured Mac.
    var id: UUID?
    var added: Date?
}

@MainActor
final class Machines: ObservableObject {
    static let shared = Machines()

    @Published private(set) var all: [VirtualMac] = []
    @Published private(set) var importing: String?
    @Published var lastError: String?

    nonisolated static let required = MachineFiles.required

    nonisolated static func hasDisk(_ folder: URL) -> Bool {
        let fm = FileManager.default
        return fm.fileExists(atPath: folder.appendingPathComponent(MachineFiles.raw).path)
            || fm.fileExists(atPath: folder.appendingPathComponent(MachineFiles.packed).path)
    }

    @Published private(set) var unpacked: Double = 0
    /// While a Mac is being exported: its name and how far along.
    @Published private(set) var exporting: String?
    @Published private(set) var exportingID: UUID?
    @Published private(set) var exported: Double = 0
    /// The last finished export, ready to be moved out of Henge.
    @Published var lastExport: URL?
    private(set) var lastExportID: UUID?

    private init() {
        load()
        removeLeftovers()
    }

    /// The file the installer puts in a machine's folder once macOS is on its disk (it holds the release's name).
    nonisolated static let installedMarker = "installed"

    nonisolated static let installingMarker = "installing"

    /// Downloads by builds before 0.3 kept a stopped download in the system's temporary files, where nothing could resume
    /// or delete it (#58): those go. Downloads now stay in Restore images as .part files and go on from there.
    private func removeOldTemporaryDownloads() {
        let tmp = URL(fileURLWithPath: NSTemporaryDirectory())
        guard let names = try? FileManager.default.contentsOfDirectory(atPath: tmp.path) else { return }
        for name in names where name.hasPrefix("CFNetworkDownload_") && name.hasSuffix(".tmp") {
            try? FileManager.default.removeItem(at: tmp.appendingPathComponent(name))
        }
    }

    /// Interrupted staging has never consumed the source. A missing catalog entry
    /// alone says nothing about whether an actual Mac's disk can be deleted.
    private func removeLeftovers() {
        removeOldTemporaryDownloads()
        guard !listUnreadable else { return }
        let known = Set(all.map(\.id))
        let fm = FileManager.default
        let items = (try? fm.contentsOfDirectory(at: Self.root, includingPropertiesForKeys: nil)) ?? []
        var recovered: [VirtualMac] = []
        for item in items {
            if MachineFiles.isStaging(item) {
                try? fm.removeItem(at: item)
                continue
            }
            guard let id = UUID(uuidString: item.lastPathComponent), !known.contains(id) else { continue }
            let marker = item.appendingPathComponent(Self.installedMarker)
            let installed = fm.fileExists(atPath: marker.path)
            let restore = item.appendingPathComponent("restore")
            let paused = item.appendingPathComponent("resume.hsnap")
            let interrupted = item.appendingPathComponent(Self.installingMarker)
            // Only a new installer creates this marker. Older imports and
            // interrupted catalog updates can have a disk without an 'installed' file.
            if MachineFiles.absent(marker), fm.fileExists(atPath: interrupted.path), MachineFiles.absent(paused) {
                try? fm.removeItem(at: item)
                continue
            }
            do {
                guard installed || MachineFiles.absent(restore),
                      (Self.required + [MachineFiles.raw]).allSatisfy({ fm.fileExists(atPath: item.appendingPathComponent($0).path) }) else {
                    throw message("henge-ngx kept an unlisted Mac with incomplete files.")
                }
                let data = try Data(contentsOf: item.appendingPathComponent("machine.json"))
                var mac = try Self.machine(from: data, id: id, fallback: "Mac", recovering: true)
                let bytes = try Self.diskSize(mac.disk)
                guard mac.diskBytes == 0 || mac.diskBytes == bytes else {
                    throw message("henge-ngx kept an unlisted Mac whose disk size differs from machine.json.")
                }
                mac.diskBytes = bytes
                let os = (try? String(contentsOf: marker, encoding: .utf8))?.trimmingCharacters(in: .whitespacesAndNewlines) ?? ""
                if !os.isEmpty { mac.osName = os }
                recovered.append(mac)
                HengeLog.log("machines", "recovered an unlisted Mac \(id)")
            } catch {
                HengeLog.log("machines", "kept unlisted machine \(id) after a read error: \(error.localizedDescription)")
                lastError = "henge-ngx couldn’t read one of your Macs. Its files are still on this device."
            }
        }
        if !recovered.isEmpty { save(all + recovered) }
    }

    private static func diskSize(_ file: URL) throws -> Int64 {
        guard let size = try FileManager.default.attributesOfItem(atPath: file.path)[.size] as? Int64, size > 0 else {
            throw MachineFiles.Problem("henge-ngx couldn’t read the Mac’s disk.")
        }
        return size
    }

    /// The original portable format remains readable. New Henge exports also
    /// preserve the configured Mac model, display, serial and network identity.
    private static func machine(from data: Data, id: UUID, fallback: String, recovering: Bool) throws -> VirtualMac {
        let decoder = JSONDecoder()
        let info = try decoder.decode(MachineFile.self, from: data)
        var mac: VirtualMac
        if info.id != nil || info.added != nil {
            mac = try decoder.decode(VirtualMac.self, from: data)
            mac.id = id
            if !recovering {
                mac.added = Date()
                mac.lastUsed = nil
            }
        } else {
            mac = VirtualMac(id: id, name: info.name ?? fallback, ecid: info.ecid, seed: info.seed ?? 0,
                             ramMB: info.ramMB ?? 2048, diskBytes: info.diskBytes ?? 0, soundEnabled: info.soundEnabled)
            if recovering { (mac.screenWidth, mac.screenHeight) = Device.fittingScreen }
        }
        try validate(mac)
        if mac.name.trimmingCharacters(in: .whitespacesAndNewlines).isEmpty { mac.name = fallback }
        return mac
    }

    private static func validate(_ mac: VirtualMac) throws {
        guard mac.diskBytes >= 0, mac.ramMB > 0, mac.ramMB <= Int(UInt32.max),
              (mac.screenWidth ?? 1) > 0, (mac.screenHeight ?? 1) > 0,
              (mac.screenWidth ?? 1) <= Int(UInt16.max), (mac.screenHeight ?? 1) <= Int(UInt16.max) else {
            throw MachineFiles.Problem("Check the disk, memory and screen size in the Mac’s machine.json.")
        }
    }

    nonisolated static var root: URL {
        let base = FileManager.default.urls(for: .applicationSupportDirectory, in: .userDomainMask)[0]
        return base.appendingPathComponent("Machines", isDirectory: true)
    }
    nonisolated static func directory(for id: UUID) -> URL { root.appendingPathComponent(id.uuidString, isDirectory: true) }
    /// Where Finder file sharing puts what the user drops on Henge.
    nonisolated static var inbox: URL { FileManager.default.urls(for: .documentDirectory, in: .userDomainMask)[0] }

    /// Finder drops are consumed only after a complete import and catalog update.
    func collectImports() {
        Task { await collect() }
    }

    private func collect() async {
        guard importing == nil, exporting == nil, !listUnreadable,
              let items = try? FileManager.default.contentsOfDirectory(at: Self.inbox, includingPropertiesForKeys: nil, options: .skipsHiddenFiles) else { return }
        for folder in items where !MachineFiles.reserved.contains(folder.lastPathComponent) && Self.hasDisk(folder) && Self.required.allSatisfy({ FileManager.default.fileExists(atPath: folder.appendingPathComponent($0).path) }) {
            await adopt(folder, move: true)
        }
    }

    /// A folder chosen in the Files picker: copied (it may be on another volume).
    func importFolder(_ folder: URL) {
        Task {
            let scoped = folder.startAccessingSecurityScopedResource()
            defer { if scoped { folder.stopAccessingSecurityScopedResource() } }
            await adopt(folder, move: false)
        }
    }

    private func adopt(_ folder: URL, move: Bool) async {
        guard importing == nil, exporting == nil else { return }
        guard !listUnreadable else { lastError = Self.unreadableMessage; return }
        importing = folder.lastPathComponent
        unpacked = 0
        lastError = nil
        defer { importing = nil }
        do {
            let source = try await Task.detached(priority: .userInitiated) { try MachineFiles.Source(folder) }.value
            var mac = try Self.machine(from: source.metadata, id: UUID(), fallback: folder.lastPathComponent, recovering: false)
            // An interruption between publishing a catalog entry and clearing a
            // Finder drop must never import it again on every launch.
            if move && all.contains(where: { $0.ecid == mac.ecid }) {
                throw message("A Mac with the same identifier is already in henge-ngx. The original folder is still in Files.")
            }
            importing = mac.name
            let stage = try MachineFiles.staging(in: Self.root, for: .importing)
            excludeFromBackup()
            let fm = FileManager.default
            defer { try? fm.removeItem(at: stage) }
            let size = try await Task.detached(priority: .userInitiated) {
                try source.prepare(in: stage) { archive, target in
                    hv_sparse_unpack(archive, target, { done, total, _ in
                        let fraction = Double(done) / Double(max(total, 1))
                        Task { @MainActor in Machines.shared.unpacked = fraction }
                    }, nil) == 0
                }
            }.value
            guard mac.diskBytes <= 0 || mac.diskBytes == size else {
                throw message("The disk size does not match machine.json. Wait for the transfer to finish and try again.")
            }
            mac.diskBytes = size
            try JSONEncoder().encode(mac).write(to: stage.appendingPathComponent("machine.json"), options: .atomic)
            try (mac.osName ?? "").write(to: stage.appendingPathComponent(Self.installedMarker), atomically: true, encoding: .utf8)
            try fm.moveItem(at: stage, to: mac.directory)
            do {
                try publish(all + [mac])
            } catch {
                // Only this operation's new clone can be discarded. The
                // originals have not been touched, even for Finder drops.
                try? fm.removeItem(at: mac.directory)
                throw error
            }
            if move {
                do { try source.consume() }
                catch { lastError = error.localizedDescription }
            }
            HengeLog.log("machines", "imported \(mac.name) (\(mac.diskBytes >> 30) GB disk)")
        } catch {
            lastError = error.localizedDescription
            HengeLog.log("machines", "import of \(folder.lastPathComponent) failed: \(error.localizedDescription)")
        }
    }

    /// Makes a folder "Bring in a Mac" can read back (the same files tools/export_ios.sh writes),
    /// in Documents/Exports, which the Files app can reach. Deleting Henge deletes that folder too,
    /// so it has to be moved out of Henge before a reinstall that replaces the app's data.
    func export(_ mac: VirtualMac) {
        guard exporting == nil, importing == nil, !Installer.shared.busy else { return }
        guard !SavedSession.hasSave(for: mac) else {
            lastError = "Resume and shut down macOS before exporting. A disk export can’t include a paused session."
            return
        }
        exportingID = mac.id
        exporting = mac.name
        exported = 0
        lastExportID = nil
        lastExport = nil
        lastError = nil
        UIApplication.shared.isIdleTimerDisabled = true // a locked screen would suspend the app mid-way
        Task {
            defer {
                exportingID = nil
                exporting = nil
                UIApplication.shared.isIdleTimerDisabled = false
            }
            do {
                let url = try await writeExport(mac)
                lastExportID = mac.id
                lastExport = url
            } catch {
                lastError = error.localizedDescription
                HengeLog.log("machines", "export of \(mac.name) failed: \(error.localizedDescription)")
            }
        }
    }

    private func writeExport(_ mac: VirtualMac) async throws -> URL {
        let fm = FileManager.default
        let exports = Self.inbox.appendingPathComponent("Exports", isDirectory: true)
        let used = (try? mac.disk.resourceValues(forKeys: [.totalFileAllocatedSizeKey]))?.totalFileAllocatedSize ?? 0
        let free = (try? Self.root.resourceValues(forKeys: [.volumeAvailableCapacityForImportantUsageKey]))?.volumeAvailableCapacityForImportantUsage ?? 0
        let needed = Int64(used) + (256 << 20)
        if free > 0 && free < needed {
            throw message("Exporting \(mac.name) needs about \(ByteText.string(UInt64(needed))) free. This \(Device.name) has \(ByteText.string(UInt64(free))).")
        }
        let stage = try MachineFiles.staging(in: Self.root, for: .exporting)
        defer { try? fm.removeItem(at: stage) }
        try fm.copyItem(at: mac.rom, to: stage.appendingPathComponent("AVPBooter.vmapple2.bin"))
        try fm.copyItem(at: mac.aux, to: stage.appendingPathComponent("auxiliary.bin"))
        var portable = mac
        portable.lastUsed = nil
        portable.diskBytes = try Self.diskSize(mac.disk)
        try JSONEncoder().encode(portable).write(to: stage.appendingPathComponent("machine.json"))
        let source = mac.disk.path, target = stage.appendingPathComponent(MachineFiles.packed).path
        let ok = await Task.detached(priority: .userInitiated) {
            hv_sparse_pack_progress(source, target, { done, total, _ in
                let fraction = Double(done) / Double(max(total, 1))
                Task { @MainActor in Machines.shared.exported = fraction }
            }, nil) == 0
        }.value
        guard ok else { throw message("henge-ngx couldn’t copy the disk. Check free space and keep the Mac shut down while exporting.") }
        let final = try MachineFiles.publishExport(stage, name: mac.name, in: exports)
        HengeLog.log("machines", "exported \(mac.name) to \(final.path)")
        return final
    }

    /// A machine made here (the installer), already in its directory.
    func add(_ mac: VirtualMac) throws {
        try publish(all.filter { $0.id != mac.id } + [mac])
    }

    func update(_ mac: VirtualMac) {
        guard let i = all.firstIndex(where: { $0.id == mac.id }), all[i] != mac else { return }
        var updated = all
        updated[i] = mac
        do {
            try publish(updated)
            // Keep the per-Mac copy current for recovery after a lost catalog.
            try JSONEncoder().encode(mac).write(to: mac.directory.appendingPathComponent("machine.json"), options: .atomic)
        } catch { lastError = error.localizedDescription }
    }

    func delete(_ id: UUID) {
        guard all.contains(where: { $0.id == id }), exportingID != id else { return }
        let before = all
        do {
            try publish(all.filter { $0.id != id })
            let path = Self.directory(for: id)
            if FileManager.default.fileExists(atPath: path.path) {
                do { try FileManager.default.removeItem(at: path) }
                catch {
                    try publish(before)
                    throw error
                }
            }
        } catch { lastError = error.localizedDescription }
    }

    private var listURL: URL { Self.root.appendingPathComponent("machines.json") }

    /// Disk images are tens of gigabytes: keep them out of iCloud and computer backups.
    private func excludeFromBackup() { Self.excludeFromBackup(Self.root) }

    nonisolated static func excludeFromBackup(_ dir: URL) {
        var url = dir
        var values = URLResourceValues()
        values.isExcludedFromBackup = true
        try? url.setResourceValues(values)
    }

    private static let unreadableMessage = "henge-ngx couldn’t read the list of Macs. Unlock the device and reopen henge-ngx. Your files have been kept."
    private(set) var listUnreadable = false

    private func load() {
        do {
            let list = try MachineFiles.catalog([VirtualMac].self, at: listURL) ?? []
            guard Set(list.map(\.id)).count == list.count else { throw message(Self.unreadableMessage) }
            try list.forEach(Self.validate)
            all = list
        } catch {
            listUnreadable = true
            lastError = Self.unreadableMessage
            HengeLog.log("machines", "cannot read the list of Macs: \(error.localizedDescription)")
        }
    }

    private func publish(_ list: [VirtualMac]) throws {
        guard !listUnreadable else { throw message(Self.unreadableMessage) }
        try FileManager.default.createDirectory(at: Self.root, withIntermediateDirectories: true)
        excludeFromBackup()
        try JSONEncoder().encode(list).write(to: listURL, options: .atomic)
        all = list
    }

    private func save(_ list: [VirtualMac]) {
        do { try publish(list) }
        catch {
            lastError = "Couldn’t save the list of Macs. \(error.localizedDescription)"
            HengeLog.log("machines", lastError ?? error.localizedDescription)
        }
    }

    private func message(_ text: String) -> NSError {
        NSError(domain: "Henge", code: 1, userInfo: [NSLocalizedDescriptionKey: text])
    }
}
