import Foundation

@main
struct TestMachineFiles {
    static func main() throws {
        let fm = FileManager.default
        let box = fm.temporaryDirectory.appendingPathComponent(UUID().uuidString, isDirectory: true)
        try fm.createDirectory(at: box, withIntermediateDirectories: false)
        defer { try? fm.removeItem(at: box) }
        let root = box.appendingPathComponent("Machines")
        let exports = box.appendingPathComponent("Exports")
        func write(_ value: String, _ path: URL) throws { try Data(value.utf8).write(to: path, options: .atomic) }
        func read(_ path: URL) -> String? { try? String(contentsOf: path, encoding: .utf8) }
        func exists(_ path: URL) -> Bool { fm.fileExists(atPath: path.path) }

        let catalog = root.appendingPathComponent("machines.json")
        let absent = try MachineFiles.catalog([Int].self, at: catalog)
        precondition(absent == nil)
        let first = try MachineFiles.staging(in: root, for: .exporting)
        precondition(MachineFiles.isStaging(first) && !MachineFiles.isStaging(root))
        try write("original", first.appendingPathComponent("file"))
        let saved = try MachineFiles.publishExport(first, name: "Mac", in: exports)
        let second = try MachineFiles.staging(in: root, for: .exporting)
        let next = try MachineFiles.publishExport(second, name: "Mac", in: exports)
        precondition(saved.lastPathComponent == "Mac" && next.lastPathComponent == "Mac 2")
        let oldPartial = exports.appendingPathComponent("Mac.partial")
        try write("user", oldPartial)
        for name in ["", " ", ".", " .. ", "../..", "/a:b/c", ".hidden", String(repeating: "🌕", count: 100)] {
            let stage = try MachineFiles.staging(in: root, for: .exporting)
            let result = try MachineFiles.publishExport(stage, name: name, in: exports)
            precondition(result.deletingLastPathComponent().standardizedFileURL.path == exports.standardizedFileURL.path)
            precondition(!result.lastPathComponent.hasPrefix("."))
        }
        precondition(read(saved.appendingPathComponent("file")) == "original" && read(oldPartial) == "user")
        try write("broken", catalog)
        do {
            _ = try MachineFiles.catalog([Int].self, at: catalog)
            preconditionFailure("An unreadable catalog must never look empty")
        } catch { precondition(read(catalog) == "broken") }
        let source = box.appendingPathComponent("From Finder")
        try fm.createDirectory(at: source, withIntermediateDirectories: false)
        for name in MachineFiles.required { try write(name, source.appendingPathComponent(name)) }
        let spare = source.appendingPathComponent("notes.txt")
        try write("keep", spare)
        let packed = source.appendingPathComponent(MachineFiles.packed)
        let raw = source.appendingPathComponent(MachineFiles.raw)
        try write("archive", packed)
        let original = try MachineFiles.Source(source)
        let failed = try MachineFiles.staging(in: root, for: .importing)
        do {
            _ = try original.prepare(in: failed) { _, _ in false }
            preconditionFailure("Failed unpack accepted")
        } catch { try fm.removeItem(at: failed) }
        precondition(read(packed) == "archive" && read(source.appendingPathComponent("machine.json")) == "machine.json")
        try write("raw", raw)
        precondition((try? MachineFiles.Source(source)) == nil)
        try fm.removeItem(at: packed)
        let sleep = source.appendingPathComponent("resume.hsnap")
        try write("sleep", sleep)
        precondition((try? MachineFiles.Source(source)) == nil && read(sleep) == "sleep")
        try fm.removeItem(at: sleep)
        let importing = try MachineFiles.Source(source)
        let stage = try MachineFiles.staging(in: root, for: .importing)
        let bytes = try importing.prepare(in: stage) { _, _ in preconditionFailure("Unexpected unpack") }
        precondition(bytes == 3 && read(raw) == "raw")
        try write("another file", raw)
        precondition(read(stage.appendingPathComponent(MachineFiles.raw)) == "raw")
        do {
            try importing.consume()
            preconditionFailure("Changed original removed")
        } catch { precondition(read(raw) == "another file") }
        let current = try MachineFiles.Source(source)
        let final = try MachineFiles.staging(in: root, for: .importing)
        _ = try current.prepare(in: final) { _, _ in false }
        try current.consume()
        precondition(!exists(raw) && read(spare) == "keep")
        precondition(read(final.appendingPathComponent(MachineFiles.raw)) == "another file")
        print("Export collisions, catalog errors, failed imports and source preservation passed")
    }
}
