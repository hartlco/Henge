import CryptoKit
import Foundation

/// The signed app pins one ZIP per guest. Browsing Machines never creates a directory
/// or contacts the server. Installation and ordinary boots are separate.
struct ArchInstaller: Sendable {
    enum Source: Sendable {
        case download
        case file(URL)
    }

    enum Progress: Equatable, Sendable {
        case preparing, downloading(Int64, Int64), importing(Double), verifying(Double)
        case extracting(Double), disk(Double)
    }

    struct Failure: LocalizedError {
        let message: String
        var errorDescription: String? { message }
        init(_ message: String) { self.message = message }
    }

    struct Manifest: Decodable, Sendable {
        let bytes: Int64
        let sha256: String
        let url: URL?
    }

    let guest: LinuxGuest
    let directory: URL
    let manifest: Manifest
    static let diskBytes: UInt64 = 8 << 30

    static func available(in bundle: URL, support: URL) -> [Self] {
        LinuxGuest.allCases.compactMap { guest in
            let index = bundle.appendingPathComponent(guest.folder).appendingPathComponent("installer.json")
            return try? Self(guest: guest, support: support, index: index)
        }
    }

    init(guest: LinuxGuest, support: URL, index: URL) throws {
        self.guest = guest
        directory = support.appendingPathComponent(guest.folder, isDirectory: true)
        manifest = try JSONDecoder().decode(Manifest.self, from: Data(contentsOf: index))
        guard (1...(5 << 30)).contains(manifest.bytes), manifest.sha256.utf8.count == 64,
              manifest.sha256.utf8.allSatisfy({ (48...57).contains($0) || (97...102).contains($0) }) else {
            throw Failure("Invalid \(guest.name) installer information.")
        }
        if let url = manifest.url {
            guard url.scheme == "https", url.host != nil, url.user == nil, url.password == nil else {
                throw Failure("Invalid \(guest.name) download address.")
            }
        }
    }

    var disk: URL { directory.appendingPathComponent("disk.img") }
    var kernel: URL { directory.appendingPathComponent("Image") }
    var tree: URL { directory.appendingPathComponent("henge.dtb") }
    var hasDisk: Bool { FileManager.default.fileExists(atPath: disk.path) }
    var installed: Bool { [disk, kernel, tree].allSatisfy { FileManager.default.fileExists(atPath: $0.path) } }

    /// The display bundle can extend a known board without rewriting the
    /// installed boot files. A custom device tree always boots as supplied.
    func bootFiles(in bundle: URL) -> (tree: URL, initrd: URL?) {
        let initrd = bundle.appendingPathComponent("display.cpio.gz")
        let size = RangedDownload.size(of: initrd)
        guard (1...(8 << 20)).contains(size),
              (1...(2 << 20)).contains(RangedDownload.size(of: tree)),
              let data = try? Data(contentsOf: tree) else { return (tree, nil) }
        let digest = SHA256.hash(data: data).map { String(format: "%02x", $0) }.joined()
        let extended = bundle.appendingPathComponent(digest + ".dtb")
        guard (40...(2 << 20)).contains(RangedDownload.size(of: extended)) else { return (tree, nil) }
        return (extended, initrd)
    }

    private var workspace: URL {
        directory.deletingLastPathComponent().appendingPathComponent(guest.folder + "-Installer", isDirectory: true)
    }
    private var part: URL { workspace.appendingPathComponent(manifest.sha256 + ".part") }

    var received: Int64 { RangedDownload.size(of: part) }

    func discardDownload() throws {
        if FileManager.default.fileExists(atPath: part.path) { try FileManager.default.removeItem(at: part) }
    }

    func validateDisk() throws {
        let info = try disk.resourceValues(forKeys: [.fileSizeKey, .isRegularFileKey, .isSymbolicLinkKey])
        guard info.isRegularFile == true, info.isSymbolicLink != true, info.fileSize == Int(Self.diskBytes) else {
            throw Failure("The existing \(guest.name) disk has an unexpected size or type. Henge has kept it unchanged.")
        }
    }

    /// Keep a partial download across interruption. The imported file always
    /// stays where it is. Copy and hash it in one pass so a file provider
    /// cannot change what is extracted after verification.
    private func verify(_ input: URL, copyingTo copy: URL?,
                        progress: @escaping @Sendable (Progress) -> Void) throws {
        let info = try input.resourceValues(forKeys: [.fileSizeKey, .isRegularFileKey])
        guard info.isRegularFile == true, info.fileSize == Int(manifest.bytes) else {
            throw Failure("The ZIP has the wrong size. Select the complete \(guest.name) installer for this version of Henge.")
        }
        let source = try FileHandle(forReadingFrom: input)
        defer { try? source.close() }
        var target: FileHandle?
        if let copy {
            try Data().write(to: copy, options: .withoutOverwriting)
            target = try FileHandle(forWritingTo: copy)
        }
        defer { try? target?.close() }
        var sha = SHA256()
        var bytes: Int64 = 0
        while true {
            try Task.checkCancellation()
            let data = try autoreleasepool { try source.read(upToCount: 1 << 20) }
            guard let data, !data.isEmpty else { break }
            bytes += Int64(data.count)
            guard bytes <= manifest.bytes else { throw Failure("The installer changed during import.") }
            sha.update(data: data)
            try target?.write(contentsOf: data)
            let fraction = Double(bytes) / Double(manifest.bytes)
            progress(copy == nil ? .verifying(fraction) : .importing(fraction))
        }
        try target?.synchronize()
        let digest = sha.finalize().map { String(format: "%02x", $0) }.joined()
        guard bytes == manifest.bytes, digest == manifest.sha256 else {
            throw Failure("This ZIP doesn’t match the \(guest.name) installer for this build. Download it again or choose the matching ZIP in Files.")
        }
    }

    private func importFile(_ url: URL, into copy: URL, progress: @escaping @Sendable (Progress) -> Void) throws {
        let scoped = url.startAccessingSecurityScopedResource()
        defer { if scoped { url.stopAccessingSecurityScopedResource() } }
        var error: NSError?
        var read: Result<Void, Error>?
        NSFileCoordinator().coordinate(readingItemAt: url, options: .withoutChanges, error: &error) { local in
            read = Result { try verify(local, copyingTo: copy, progress: progress) }
        }
        if let error { throw error }
        guard let read else { throw Failure("Henge couldn’t read the file. Try downloading it in Files first.") }
        try read.get()
    }

    private func download(progress: @escaping @Sendable (Progress) -> Void) async throws {
        guard let url = manifest.url else { throw Failure("Choose the \(guest.name) installer ZIP in Files.") }
        if received > manifest.bytes { try discardDownload() }
        if received < manifest.bytes {
            progress(.downloading(received, manifest.bytes))
            var last: Int64 = -1
            let transfer = RangedDownload(url: url, part: part, expectedBytes: manifest.bytes) { have, total in
                // The download delegate serializes its callbacks.
                if have == total || have >> 20 != last {
                    last = have >> 20
                    progress(.downloading(have, total))
                }
            }
            try await transfer.run()
        }
        try Task.checkCancellation()
        do {
            try verify(part, copyingTo: nil, progress: progress)
        } catch let error as Failure {
            try? discardDownload() // A complete, incorrect file cannot be resumed.
            throw error
        }
    }

    /// One setup owns the Machines overlay until all file operations finish.
    /// The new disk and boot files become visible together. A Mac, its saved
    /// memory and a previously installed Linux disk are never replaced.
    func install(from source: Source, progress: @escaping @Sendable (Progress) -> Void) async throws {
        let fm = FileManager.default
        try Task.checkCancellation()
        let repair = hasDisk
        if repair {
            try validateDisk()
            if installed { return }
        } else if fm.fileExists(atPath: directory.path) {
            throw Failure("The existing \(guest.name) folder contains no usable disk. Henge kept the folder unchanged.")
        }
        try fm.createDirectory(at: workspace, withIntermediateDirectories: true)
        var folder = workspace
        var attributes = URLResourceValues()
        attributes.isExcludedFromBackup = true
        try folder.setResourceValues(attributes)
        // The only long-lived setup file is the matching resumable download.
        for url in try fm.contentsOfDirectory(at: workspace, includingPropertiesForKeys: nil)
            where url.lastPathComponent != part.lastPathComponent {
            try fm.removeItem(at: url)
        }
        let free = try workspace.resourceValues(forKeys: [.volumeAvailableCapacityForImportantUsageKey])
        // Repair still needs the ZIP, but only extracts the small boot files.
        let neededGiB = repair ? (manifest.bytes >> 30) + 1 : guest.setupGiB
        let retained: Int64
        if case .download = source {
            let partial = received
            retained = partial <= manifest.bytes ? partial : 0
        } else {
            retained = 0
        }
        let required = (neededGiB << 30) - retained
        if let bytes = free.volumeAvailableCapacityForImportantUsage, bytes < required {
            let purpose = repair ? "to restore the \(guest.name) startup files" : "for \(guest.name), including guest memory"
            let amount = ByteCountFormatter.string(fromByteCount: required, countStyle: .file)
            throw Failure("Allow \(amount) of free storage \(purpose).")
        }
        var stage = workspace.appendingPathComponent("Machine", isDirectory: true)
        try fm.createDirectory(at: stage, withIntermediateDirectories: false)
        try stage.setResourceValues(attributes)
        let copy = workspace.appendingPathComponent("Import.zip")
        defer {
            try? fm.removeItem(at: copy)
            try? fm.removeItem(at: stage)
        }

        let archive: URL
        switch source {
        case .download:
            try await download(progress: progress)
            archive = part
        case let .file(url):
            progress(.importing(0))
            try importFile(url, into: copy, progress: progress)
            archive = copy
        }
        try Task.checkCancellation()
        let extracted = hv_arch_extract(archive.path, stage.path, repair ? 1 : 0) { done, total in
            if Task.isCancelled { return 1 }
            progress(.extracting(Double(done) / Double(max(total, 1))))
            return 0
        }
        try Task.checkCancellation()
        guard extracted == 0 else { throw Failure("Henge couldn’t extract the installer. Check free space and try again.") }
        if repair {
            for target in [kernel, tree] where !fm.fileExists(atPath: target.path) {
                try fm.moveItem(at: stage.appendingPathComponent(target.lastPathComponent), to: target)
            }
        } else {
            let seed = stage.appendingPathComponent("arch.hvsparse.xz")
            let prepared = stage.appendingPathComponent("disk.img")
            let result = hv_sparse_install_xz(seed.path, prepared.path, Self.diskBytes) { done, total in
                if Task.isCancelled { return 1 }
                progress(.disk(Double(done) / Double(max(total, 1))))
                return 0
            }
            try Task.checkCancellation()
            guard result == 0 else { throw Failure("Henge couldn’t prepare the \(guest.name) disk. Check free space and try again.") }
            try fm.removeItem(at: seed)
            try fm.moveItem(at: stage, to: directory)
        }
        try? fm.removeItem(at: workspace)
    }
}
