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
        let installer = try ArchInstaller(directory: root.appendingPathComponent("ArchLinux"), index: index)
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
            } catch is ArchInstaller.Failure {}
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
            try f.truncate(atOffset: 16)
            do {
                try await installer.install(from: .file(archive)) { _ in }
                fatalError("replaced a malformed disk")
            } catch is ArchInstaller.Failure {}
            precondition(RangedDownload.size(of: installer.disk) == 16)
        }
        print("Arch \(mode) passed, \(installer.manifest.bytes) bytes")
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
