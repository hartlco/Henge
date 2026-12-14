import Darwin
import Foundation
import ImageIO

/// A batch is scoped to one named folder on the Mac's My Shared Files disk.
/// Nothing in the folder is modified or removed. Each sample describes files
/// that still exist, so renames and replacements can't advance a counter twice.
actor PhotoExportBatch {
    struct Problem: LocalizedError {
        let text: String
        var errorDescription: String? { text }
        init(_ text: String) { self.text = text }
    }

    private struct Identity: Hashable {
        let device: UInt64
        let inode: UInt64
        init(_ info: stat) {
            device = UInt64(truncatingIfNeeded: info.st_dev)
            inode = info.st_ino
        }
    }

    private struct File: Equatable {
        let name: String
        let id: Identity
        let size: off_t
        let seconds: Int
        let nanos: Int
        init(name: String, info: stat) {
            self.name = name
            id = Identity(info)
            size = info.st_size
            seconds = info.st_mtimespec.tv_sec
            nanos = info.st_mtimespec.tv_nsec
        }
    }

    private struct Candidate {
        let file: File
        let since: TimeInterval
        var valid: Bool?
    }

    struct Count: Equatable {
        var complete = 0
        var pending = 0
    }

    private let folder: URL
    private let identity: Identity
    private let oldNames: Set<String>
    private let oldFiles: Set<Identity>
    private var previous: [Identity: Candidate] = [:]

    nonisolated static func validName(_ name: String) -> Bool {
        !name.isEmpty && !name.hasPrefix(".") && name.utf8.count <= 200 &&
        name.rangeOfCharacter(from: .controlCharacters.union(CharacterSet(charactersIn: "/:"))) == nil
    }

    /// Take the baseline before asking for background execution. Leave files
    /// that already existed out even if one is later renamed or overwritten.
    init(shared: URL, name: String) throws {
        guard Self.validName(name) else { throw Problem("Enter a folder name without a slash, colon or leading dot.") }
        let base = shared.resolvingSymlinksInPath()
        let folder = base.appendingPathComponent(name, isDirectory: true)
        do {
            try FileManager.default.createDirectory(at: folder, withIntermediateDirectories: false)
        } catch CocoaError.fileWriteFileExists {}
        self.folder = folder
        identity = try Self.directoryIdentity(folder)
        let files = try Self.list(folder)
        oldNames = Set(files.map { $0.name.lowercased() })
        oldFiles = Set(files.map(\.id))
    }

    private static func directoryIdentity(_ folder: URL) throws -> Identity {
        var info = stat()
        guard lstat(folder.path, &info) == 0, info.st_mode & S_IFMT == S_IFDIR else {
            throw Problem("The export folder is unavailable. Check it in Files.")
        }
        return Identity(info)
    }

    private static func list(_ folder: URL) throws -> [File] {
        let names = try FileManager.default.contentsOfDirectory(atPath: folder.path)
        var files: [File] = []
        for name in names {
            try Task.checkCancellation()
            var info = stat()
            guard lstat(folder.appendingPathComponent(name).path, &info) == 0 else {
                if errno == ENOENT { continue } // A writer just renamed it.
                throw Problem("A file in the export folder couldn’t be read.")
            }
            if info.st_mode & S_IFMT == S_IFREG { files.append(File(name: name, info: info)) }
        }
        return files
    }

    private static func isJPEGName(_ name: String) -> Bool {
        let components = name.lowercased().split(separator: ".")
        guard !name.hasPrefix("."), !name.hasPrefix("~"), let ext = components.last,
              ext == "jpg" || ext == "jpeg" else { return false }
        return components.dropLast().allSatisfy { !["tmp", "temp", "part", "partial", "download"].contains($0) }
    }

    /// A valid header alone is insufficient. Check the end marker and
    /// decode a small thumbnail so a truncated upload cannot finish a batch.
    private static func readableJPEG(_ url: URL, file: File) -> Bool {
        guard file.size > 4 else { return false }
        // The app container itself may be reached through /var. Reject a
        // link at the destination and recheck the file's identity on open.
        let fd = open(url.path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK)
        guard fd >= 0 else { return false }
        defer { close(fd) }
        var info = stat()
        guard fstat(fd, &info) == 0, info.st_mode & S_IFMT == S_IFREG,
              File(name: file.name, info: info) == file else { return false }
        var end: UInt16 = 0
        guard pread(fd, &end, 2, file.size - 2) == 2, end.bigEndian == 0xffd9 else { return false }
        let options: [CFString: Any] = [kCGImageSourceShouldCache: false, kCGImageSourceCreateThumbnailFromImageAlways: true,
                                       kCGImageSourceThumbnailMaxPixelSize: 32, kCGImageSourceShouldCacheImmediately: true]
        guard let source = CGImageSourceCreateWithURL(url as CFURL, nil),
              CGImageSourceGetType(source) as String? == "public.jpeg",
              CGImageSourceCreateThumbnailAtIndex(source, 0, options as CFDictionary) != nil,
              CGImageSourceGetStatusAtIndex(source, 0) == .statusComplete else { return false }
        return lstat(url.path, &info) == 0 && File(name: file.name, info: info) == file
    }

    func sample(now: TimeInterval, closed: @Sendable (UInt64, UInt64) -> Bool) throws -> Count {
        guard try Self.directoryIdentity(folder) == identity else { throw Problem("The export folder was replaced.") }
        var current: [Identity: Candidate] = [:]
        var result = Count()
        for file in try Self.list(folder) where Self.isJPEGName(file.name) {
            try Task.checkCancellation()
            let id = file.id
            guard !oldNames.contains(file.name.lowercased()), !oldFiles.contains(id), current[id] == nil else { continue }
            guard closed(id.device, id.inode) else { result.pending += 1; continue }
            var item = previous[id].flatMap { $0.file == file ? $0 : nil } ?? Candidate(file: file, since: now)
            if item.valid == nil && now - item.since >= 3 {
                item.valid = autoreleasepool { Self.readableJPEG(folder.appendingPathComponent(file.name), file: file) }
            }
            if item.valid == true { result.complete += 1 } else { result.pending += 1 }
            current[id] = item
        }
        previous = current
        return result
    }
}
