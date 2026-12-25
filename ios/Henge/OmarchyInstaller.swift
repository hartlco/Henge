import CryptoKit
import Foundation

/// The signed app pins the Omarchy ZIP. Browsing Machines never creates a directory
/// or contacts the server. Installation and ordinary boots are separate.
struct OmarchyInstaller: Sendable {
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

    let directory: URL
    let assets: URL
    let manifest: Manifest
    /// Only extraction uses the original size. The VM expands the validated
    /// sparse image on first boot, including disks from previous releases.
    static let imageBytes: UInt64 = 8 << 30
    // Include extraction, the populated disk and the default RAM file.
    static let setupGiB: Int64 = 10

    static func available(in bundle: URL, support: URL) -> Self? {
        try? Self(support: support, index: bundle.appendingPathComponent("Omarchy/installer.json"))
    }

    init(support: URL, index: URL) throws {
        assets = index.deletingLastPathComponent()
        directory = support.appendingPathComponent("Omarchy", isDirectory: true)
        manifest = try JSONDecoder().decode(Manifest.self, from: Data(contentsOf: index))
        guard (1...(5 << 30)).contains(manifest.bytes), manifest.sha256.utf8.count == 64,
              manifest.sha256.utf8.allSatisfy({ (48...57).contains($0) || (97...102).contains($0) }) else {
            throw Failure("Invalid Omarchy installer information.")
        }
        if let url = manifest.url {
            guard url.scheme == "https", url.host != nil, url.user == nil, url.password == nil else {
                throw Failure("Invalid Omarchy download address.")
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
        directory.deletingLastPathComponent().appendingPathComponent("Omarchy-Installer", isDirectory: true)
    }
    private var part: URL { workspace.appendingPathComponent(manifest.sha256 + ".part") }

    var received: Int64 { RangedDownload.size(of: part) }

    func discardDownload() throws {
        if FileManager.default.fileExists(atPath: part.path) { try FileManager.default.removeItem(at: part) }
    }

    func validateDisk() throws {
        let info = try disk.resourceValues(forKeys: [.fileSizeKey, .isRegularFileKey, .isSymbolicLinkKey])
        guard info.isRegularFile == true, info.isSymbolicLink != true,
              let size = info.fileSize, size >= Int(Self.imageBytes) else {
            throw Failure("The existing Omarchy disk has an unexpected size or type. henge-ngx has kept it unchanged.")
        }
    }

    /// Keep a partial download across interruption. The imported file always
    /// stays where it is. Copy and hash it in one pass so a file provider
    /// cannot change what is extracted after verification.
    private func verify(_ input: URL, copyingTo copy: URL?,
                        progress: @escaping @Sendable (Progress) -> Void) throws {
        let info = try input.resourceValues(forKeys: [.fileSizeKey, .isRegularFileKey])
        guard info.isRegularFile == true, info.fileSize == Int(manifest.bytes) else {
            throw Failure("The ZIP has the wrong size. Select the complete Omarchy installer for this version of henge-ngx.")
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
            throw Failure("This ZIP doesn’t match the Omarchy installer for this build. Download it again or choose the matching ZIP in Files.")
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
        guard let read else { throw Failure("henge-ngx couldn’t read the file. Try downloading it in Files first.") }
        try read.get()
    }

    private func download(progress: @escaping @Sendable (Progress) -> Void) async throws {
        guard let url = manifest.url else { throw Failure("Choose the Omarchy installer ZIP in Files.") }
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
            throw Failure("The existing Omarchy folder contains no usable disk. henge-ngx kept the folder unchanged.")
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
        let neededGiB = repair ? (manifest.bytes >> 30) + 1 : Self.setupGiB
        let retained: Int64
        if case .download = source {
            let partial = received
            retained = partial <= manifest.bytes ? partial : 0
        } else {
            retained = 0
        }
        let required = (neededGiB << 30) - retained
        if let bytes = free.volumeAvailableCapacityForImportantUsage, bytes < required {
            let purpose = repair ? "to restore the Omarchy startup files" : "for Omarchy, including guest memory"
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
        guard extracted == 0 else { throw Failure("henge-ngx couldn’t extract the installer. Check free space and try again.") }
        if repair {
            for target in [kernel, tree] where !fm.fileExists(atPath: target.path) {
                try fm.moveItem(at: stage.appendingPathComponent(target.lastPathComponent), to: target)
            }
        } else {
            let seed = stage.appendingPathComponent("arch.hvsparse.xz")
            let prepared = stage.appendingPathComponent("disk.img")
            let result = hv_sparse_install_xz(seed.path, prepared.path, Self.imageBytes) { done, total in
                if Task.isCancelled { return 1 }
                progress(.disk(Double(done) / Double(max(total, 1))))
                return 0
            }
            try Task.checkCancellation()
            guard result == 0 else { throw Failure("henge-ngx couldn’t prepare the Omarchy disk. Check free space and try again.") }
            try fm.removeItem(at: seed)
            try fm.moveItem(at: stage, to: directory)
        }
        try? fm.removeItem(at: workspace)
    }
}
