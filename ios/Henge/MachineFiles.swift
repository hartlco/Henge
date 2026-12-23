import Darwin
import Foundation

/// Files crossing between Henge's private Machines folder and Files or Finder.
/// A transfer gets its own private directory. Publication never replaces a
/// user folder, including an earlier export with the same display name.
enum MachineFiles {
    static let required = ["AVPBooter.vmapple2.bin", "auxiliary.bin", "machine.json"]
    static let raw = "disk.img"
    static let packed = "disk.img.hvsparse"
    static let reserved = ["Exports", "Shared", "Mac Apps"]

    struct Problem: LocalizedError {
        let message: String
        var errorDescription: String? { message }
        init(_ text: String) { message = text }
    }

    /// The catalog being absent is normal on first launch. A locked file,
    /// unreadable directory or incompatible catalog must propagate an error.
    static func absent(_ url: URL) -> Bool {
        var info = stat()
        return lstat(url.path, &info) != 0 && errno == ENOENT
    }

    static func catalog<T: Decodable>(_ type: T.Type, at url: URL) throws -> T? {
        if absent(url) { return nil }
        return try JSONDecoder().decode(type, from: Data(contentsOf: url))
    }

    enum Operation: String, CaseIterable { case importing, exporting }

    static func staging(in root: URL, for operation: Operation) throws -> URL {
        let fm = FileManager.default
        try fm.createDirectory(at: root, withIntermediateDirectories: true)
        let path = root.appendingPathComponent(UUID().uuidString + "." + operation.rawValue, isDirectory: true)
        try fm.createDirectory(at: path, withIntermediateDirectories: false)
        return path
    }

    static func isStaging(_ path: URL) -> Bool {
        Operation(rawValue: path.pathExtension) != nil && UUID(uuidString: path.deletingPathExtension().lastPathComponent) != nil
    }

    private static func checkDirectory(_ folder: URL) throws {
        let values = try folder.resourceValues(forKeys: [.isDirectoryKey, .isSymbolicLinkKey])
        guard values.isDirectory == true, values.isSymbolicLink != true else {
            throw Problem("Choose the Mac’s original folder.")
        }
    }

    static func publishExport(_ stage: URL, name: String, in exports: URL) throws -> URL {
        let fm = FileManager.default
        try fm.createDirectory(at: exports, withIntermediateDirectories: true)
        try checkDirectory(exports)
        let invalid = CharacterSet.controlCharacters.union(CharacterSet(charactersIn: "/:"))
        let edges = CharacterSet.whitespacesAndNewlines.union(CharacterSet(charactersIn: "."))
        var base = String(name.prefix(160)).components(separatedBy: invalid).joined(separator: "-")
        while base.utf8.count > 180 { base.removeLast() }
        base = base.trimmingCharacters(in: edges)
        if base.isEmpty { base = "Mac" }
        var copy = 1
        while true {
            let folder = copy == 1 ? base : "\(base) \(copy)"
            let target = exports.appendingPathComponent(folder, isDirectory: true)
            if renamex_np(stage.path, target.path, UInt32(RENAME_EXCL)) == 0 { return target }
            guard errno == EEXIST else { throw POSIXError(POSIXErrorCode(rawValue: errno) ?? .EIO) }
            copy += 1
        }
    }

    /// Recheck before consuming Finder's originals. A file can be replaced
    /// or still be arriving while a large transfer runs.
    private struct Stamp: Equatable {
        let volume: dev_t
        let inode: ino_t
        let size: off_t
        let modified: Int
        let nanos: Int

        init(_ url: URL) throws {
            var info = stat()
            guard lstat(url.path, &info) == 0, info.st_mode & S_IFMT == S_IFREG, info.st_size > 0 else {
                throw Problem("The Mac’s \(url.lastPathComponent) is missing, empty or unreadable.")
            }
            volume = info.st_dev
            inode = info.st_ino
            size = info.st_size
            modified = info.st_mtimespec.tv_sec
            nanos = info.st_mtimespec.tv_nsec
        }
    }

    struct Source {
        let folder: URL
        let metadata: Data
        private let disk: String
        private let files: [String: Stamp]

        init(_ directory: URL) throws {
            try checkDirectory(directory)
            let names = try FileManager.default.contentsOfDirectory(atPath: directory.path)
            guard !names.contains("resume.hsnap"), !names.contains("resume.hsnap.part") else {
                throw Problem("This folder includes a paused Mac. Resume and shut down macOS before exporting it.")
            }
            guard names.contains(raw) != names.contains(packed) else {
                throw Problem("The folder must contain exactly one disk, either disk.img or disk.img.hvsparse.")
            }
            folder = directory
            disk = names.contains(raw) ? raw : packed
            files = try Dictionary(uniqueKeysWithValues: (required + [disk]).map { name in
                (name, try Stamp(directory.appendingPathComponent(name)))
            })
            guard let manifest = files["machine.json"], manifest.size <= 1 << 20 else {
                throw Problem("This Mac’s machine.json is too large to read.")
            }
            metadata = try Data(contentsOf: directory.appendingPathComponent("machine.json"))
        }

        func prepare(in stage: URL, unpack: (String, String) -> Bool) throws -> Int64 {
            for name in required + (disk == raw ? [raw] : []) {
                let from = folder.appendingPathComponent(name), to = stage.appendingPathComponent(name)
                // APFS can share the original's blocks until one copy changes.
                // Files providers and other volumes may require a real copy.
                if clonefile(from.path, to.path, 0) != 0 {
                    try FileManager.default.copyItem(at: from, to: to)
                }
                let copy = try Stamp(to)
                guard copy.size == files[name]?.size else { throw Problem("The copy of \(name) is incomplete.") }
            }
            let target = stage.appendingPathComponent(raw)
            if disk == packed && !unpack(folder.appendingPathComponent(packed).path, target.path) {
                throw Problem("The packed disk could not be unpacked. Check free space and the original export.")
            }
            guard unchanged else { throw Problem("The Mac’s files changed during import. Wait for the transfer to finish and try again.") }
            return try Stamp(target).size
        }

        private var unchanged: Bool {
            files.allSatisfy { name, stamp in
                (try? Stamp(folder.appendingPathComponent(name))) == stamp
            }
        }

        /// Only after the new disk and catalog have been published. A Finder
        /// folder can also hold unrelated files. rmdir only removes an empty one.
        func consume() throws {
            guard unchanged else { throw Problem("The original folder changed. henge-ngx kept it in Files.") }
            for name in [disk] + required {
                let path = folder.appendingPathComponent(name)
                guard (try? Stamp(path)) == files[name], unlink(path.path) == 0 else {
                    throw Problem("henge-ngx imported the Mac but could not remove \(name) from the original folder.")
                }
            }
            _ = rmdir(folder.path)
        }
    }
}
