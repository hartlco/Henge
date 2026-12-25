import CryptoKit
import Foundation

/// Runs without a network or JIT by default. The release lab can also
/// install the published ZIP in a fresh directory via either real path.
@main struct InstallerTests {
    static func main() async throws {
        let args = CommandLine.arguments
        precondition(args.count == 5)
        let mode = args[1]
        let index = URL(fileURLWithPath: args[2])
        let archive = URL(fileURLWithPath: args[3])
        let root = URL(fileURLWithPath: args[4], isDirectory: true)
        let fm = FileManager.default
        precondition(!fm.fileExists(atPath: root.path), "Use a fresh scratch directory")
        if mode == "isolation" {
            try await testIsolation(bundle: index, support: root)
            return
        }
        let installer = try OmarchyInstaller(support: root, index: index)
        precondition(!installer.installed && installer.received == 0)
        try fm.createDirectory(at: root, withIntermediateDirectories: false)
        let original = try Data(contentsOf: index)
        if mode == "test" {
            let bad = root.appendingPathComponent("bad.zip")
            var broken = try Data(contentsOf: archive)
            broken[0] ^= 1
            try broken.write(to: bad)
            do {
                try await installer.install(from: .file(bad)) { _ in }
                fatalError("accepted a ZIP with an incorrect checksum")
            } catch is OmarchyInstaller.Failure {}
            precondition(!installer.hasDisk && fm.fileExists(atPath: bad.path))
            let task = Task {
                try await installer.install(from: .file(archive)) { state in
                    if case .disk = state { withUnsafeCurrentTask { $0?.cancel() } }
                }
            }
            do {
                try await task.value
                fatalError("installed a cancelled disk")
            } catch is CancellationError {}
            precondition(!installer.hasDisk)
            try await testTransfers(root)
        }
        if mode == "download" {
            let partial = Task { try await installer.install(from: .download) { _ in } }
            for _ in 0..<1200 {
                if installer.received >= 2 << 20 { break }
                try await Task.sleep(nanoseconds: 50_000_000)
            }
            partial.cancel()
            do {
                try await partial.value
                fatalError("expected an interrupted download")
            } catch is CancellationError {
            } catch let error as URLError where error.code == .cancelled {}
            let offset = installer.received
            precondition(offset > 0 && offset < installer.manifest.bytes && !installer.installed)
            print("Interrupted download at \(offset) bytes")
            try await installer.install(from: .download) { state in
                if case .downloading(let n, _) = state { precondition(n >= offset, "server did not resume") }
            }
        } else {
            precondition(mode == "import" || mode == "test")
            try await installer.install(from: .file(archive)) { _ in }
        }
        try installer.validateDisk()
        precondition(RangedDownload.size(of: installer.disk) == 8 << 30)
        precondition(installer.installed && installer.received == 0)
        let after = try Data(contentsOf: index)
        precondition(original == after && fm.fileExists(atPath: archive.path))
        if mode == "test" {
            let display = root.appendingPathComponent("display", isDirectory: true)
            let base = try Data(contentsOf: installer.tree)
            let hash = SHA256.hash(data: base).map { String(format: "%02x", $0) }.joined()
            let tree = display.appendingPathComponent(hash + ".dtb")
            let initrd = display.appendingPathComponent("display.cpio.gz")
            try fm.createDirectory(at: display, withIntermediateDirectories: false)
            try Data(repeating: 1, count: 40).write(to: tree)
            precondition(installer.bootFiles(in: display) == (installer.tree, nil))
            try Data(repeating: 2, count: 64).write(to: initrd)
            precondition(installer.bootFiles(in: display) == (tree, initrd))
            try Data("custom".utf8).write(to: installer.tree)
            precondition(installer.bootFiles(in: display) == (installer.tree, nil))
            try base.write(to: installer.tree)
            let f = try FileHandle(forUpdating: installer.disk)
            defer { try? f.close() }
            try f.seek(toOffset: 1 << 20)
            let marker = try f.read(upToCount: 11)
            precondition(marker == Data("test marker".utf8))
            try f.seek(toOffset: 1 << 20)
            try f.write(contentsOf: Data("my new work".utf8))
            // A second attempt must leave the disk alone, including
            // when only the boot files need repair.
            try await installer.install(from: .download) { _ in fatalError("unexpected network activity") }
            try fm.removeItem(at: installer.kernel)
            try await installer.install(from: .file(archive)) { _ in }
            let check = try FileHandle(forReadingFrom: installer.disk)
            try check.seek(toOffset: 1 << 20)
            let result = try check.read(upToCount: 11)
            try check.close()
            let kernel = try Data(contentsOf: installer.kernel)
            precondition(result == Data("my new work".utf8) && kernel == Data("kernel".utf8))
            // After a boot, even a repair must preserve data above the original 8 GiB.
            try f.truncate(atOffset: 64 << 30)
            try f.seek(toOffset: 12 << 30)
            try f.write(contentsOf: Data("after growth".utf8))
            try installer.validateDisk()
            try await installer.install(from: .download) { _ in fatalError("unexpected network activity") }
            try fm.removeItem(at: installer.tree)
            try await installer.install(from: .file(archive)) { _ in }
            precondition(installer.installed && RangedDownload.size(of: installer.disk) == 64 << 30)
            let repaired = try FileHandle(forReadingFrom: installer.disk)
            try repaired.seek(toOffset: 12 << 30)
            let kept = try repaired.read(upToCount: 12)
            try repaired.close()
            precondition(kept == Data("after growth".utf8))
            try f.truncate(atOffset: 16)
            do {
                try await installer.install(from: .file(archive)) { _ in }
                fatalError("replaced a malformed disk")
            } catch is OmarchyInstaller.Failure {}
            precondition(RangedDownload.size(of: installer.disk) == 16)
        }
        print("Omarchy \(mode) passed, \(installer.manifest.bytes) bytes")
    }

    static func testIsolation(bundle: URL, support: URL) async throws {
        let fm = FileManager.default
        let oldIndex = bundle.appendingPathComponent("ArchLinux/installer.json")
        let index = bundle.appendingPathComponent("Omarchy/installer.json")
        let oldZIP = bundle.appendingPathComponent("ArchLinux/fixture.zip")
        let zip = bundle.appendingPathComponent("Omarchy/fixture.zip")
        let savedIndex = try Data(contentsOf: index)
        // Even a valid, stale Arch bundle cannot enable a second installer.
        try fm.removeItem(at: index)
        precondition(OmarchyInstaller.available(in: bundle, support: support) == nil)
        try Data("invalid".utf8).write(to: index)
        precondition(OmarchyInstaller.available(in: bundle, support: support) == nil)
        try savedIndex.write(to: index)
        guard let installer = OmarchyInstaller.available(in: bundle, support: support) else {
            fatalError("missing Omarchy installer")
        }
        precondition(installer.assets.lastPathComponent == "Omarchy")
        precondition(installer.directory == support.appendingPathComponent("Omarchy", isDirectory: true))
        precondition(!fm.fileExists(atPath: support.path))
        try fm.removeItem(at: oldIndex)
        precondition(OmarchyInstaller.available(in: bundle, support: support) != nil)

        let part = installer.manifest.sha256 + ".part"
        let preserved = ["Machines/test/saved.state", "ArchLinux/disk.img", "ArchLinux/Image",
                         "ArchLinux/henge.dtb", "ArchLinux-Installer/" + part]
        for path in preserved {
            let file = support.appendingPathComponent(path)
            try fm.createDirectory(at: file.deletingLastPathComponent(), withIntermediateDirectories: true)
            try Data(path.utf8).write(to: file)
        }
        let download = support.appendingPathComponent("Omarchy-Installer/" + part)
        try fm.createDirectory(at: download.deletingLastPathComponent(), withIntermediateDirectories: false)
        try Data("partial".utf8).write(to: download)
        precondition(!installer.hasDisk && !installer.installed && installer.received == 7)
        try installer.discardDownload()
        precondition(installer.received == 0)
        do {
            try await installer.install(from: .file(oldZIP)) { _ in }
            fatalError("accepted the old Arch ZIP")
        } catch let error as OmarchyInstaller.Failure {
            precondition(error.message.contains("Omarchy"))
        }
        precondition(!installer.hasDisk)
        try await installer.install(from: .file(zip)) { _ in }
        try installer.validateDisk()
        let kernel = try Data(contentsOf: installer.kernel)
        precondition(installer.installed && kernel == Data("omarchy".utf8))
        for path in preserved {
            let data = try Data(contentsOf: support.appendingPathComponent(path))
            precondition(data == Data(path.utf8))
        }
        print("Omarchy discovery, legacy ZIP rejection and preservation of old disks and downloads passed")
    }

    /// Drive the same delegate callbacks without a network. An incomplete
    /// part must append only the correct range and never exceed the manifest.
    static func testTransfers(_ root: URL) async throws {
        let part = root.appendingPathComponent("test.part")
        let url = URL(string: "https://example.invalid/fixture.zip")!
        let session = URLSession.shared
        let task = session.dataTask(with: url)
        defer { task.cancel() }
        func exercise(_ status: Int, _ headers: [String: String], _ allowed: Bool) throws -> RangedDownload {
            // Validate response handling from zero, including oversized replies.
            let d = RangedDownload(url: url, part: part, expectedBytes: 4) { _, _ in }
            let response = HTTPURLResponse(url: url, statusCode: status, httpVersion: nil, headerFields: headers)!
            d.urlSession(session, dataTask: task, didReceive: response) { result in
                precondition((result == .allow) == allowed)
            }
            return d
        }
        try Data().write(to: part)
        _ = try exercise(206, ["Content-Range": "bytes 2-3/4"], false)
        _ = try exercise(200, ["Content-Length": "5"], false)
        let data = Data("abcd".utf8)
        let d = try exercise(206, ["Content-Range": "bytes 0-3/4"], true)
        d.urlSession(session, dataTask: task, didReceive: data)
        d.urlSession(session, dataTask: task, didReceive: Data([1]))
        let written = try Data(contentsOf: part)
        precondition(written == data)
    }
}
