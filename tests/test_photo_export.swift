import Foundation
import CoreGraphics
import ImageIO

@main
struct PhotoExportTests {
    static func jpeg() -> Data {
        let data = NSMutableData()
        let context = CGContext(data: nil, width: 48, height: 24, bitsPerComponent: 8, bytesPerRow: 0,
                                space: CGColorSpaceCreateDeviceRGB(), bitmapInfo: CGImageAlphaInfo.noneSkipLast.rawValue)!
        context.setFillColor(red: 0.1, green: 0.3, blue: 0.7, alpha: 1)
        context.fill(CGRect(x: 0, y: 0, width: 48, height: 24))
        let destination = CGImageDestinationCreateWithData(data, "public.jpeg" as CFString, 1, nil)!
        CGImageDestinationAddImage(destination, context.makeImage()!, nil)
        precondition(CGImageDestinationFinalize(destination))
        return data as Data
    }

    static func main() async throws {
        for name in ["", ".", "..", ".hidden", "../Pictures", "one/two", "one:two", "x\n"] {
            precondition(!PhotoExportBatch.validName(name))
        }
        let fm = FileManager.default
        let root = fm.temporaryDirectory.appendingPathComponent("henge-photos-" + UUID().uuidString)
        let dir = root.appendingPathComponent("Album")
        try fm.createDirectory(at: dir, withIntermediateDirectories: true)
        defer { try? fm.removeItem(at: root) }
        let jpeg = jpeg()
        func path(_ file: String) -> URL { dir.appendingPathComponent(file) }
        try jpeg.write(to: path("existing.jpg"))
        try jpeg.write(to: path("old.part"))
        let batch = try PhotoExportBatch(shared: root, name: "Album")
        try jpeg.write(to: path("existing.jpg"), options: .atomic)
        try fm.moveItem(at: path("old.part"), to: path("renamed.jpg"))
        try fm.createSymbolicLink(at: path("link.jpg"), withDestinationURL: path("existing.jpg"))
        try jpeg.write(to: path(".tmp.jpg"))
        try jpeg.write(to: path("render.part.jpg"))
        try jpeg.write(to: path("new.JPEG"))
        try jpeg.dropLast(5).write(to: path("incomplete.jpg"))
        try Data([0xff, 0xd8, 0, 0, 0xff, 0xd9]).write(to: path("corrupt.jpg"))
        func check(_ now: Double, _ complete: Int, _ pending: Int, closed: Bool = true) async throws {
            let count = try await batch.sample(now: now) { _, _ in closed }
            precondition(count == .init(complete: complete, pending: pending), "at \(now) found \(count)")
        }
        try await check(0, 0, 3, closed: false)
        try await check(10, 0, 3, closed: false)
        try await check(11, 0, 3)
        try await check(13, 0, 3)
        try await check(15, 1, 2)
        try jpeg.write(to: path("incomplete.jpg"))
        try fm.removeItem(at: path("corrupt.jpg"))
        try await check(16, 1, 1)
        try await check(20, 2, 0)
        try await check(30, 2, 0)
        try fm.moveItem(at: path("new.JPEG"), to: path("another.jpg"))
        try await check(31, 1, 1)
        try await check(35, 2, 0)
        try fm.removeItem(at: path("another.jpg"))
        try await check(36, 1, 0)
        try fm.moveItem(at: dir, to: root.appendingPathComponent("Backup"))
        try fm.createDirectory(at: dir, withIntermediateDirectories: false)
        do {
            _ = try await batch.sample(now: 42) { _, _ in true }
            fatalError("accepted replaced folder")
        } catch is PhotoExportBatch.Problem {}
        let link = root.appendingPathComponent("linked")
        try fm.createSymbolicLink(at: link, withDestinationURL: dir)
        do {
            _ = try PhotoExportBatch(shared: root, name: "linked")
            fatalError("accepted symlink")
        } catch {}
        testJob()
        print("Photo export checks passed for closed JPEGs, replacements, stale tasks and stalled progress")
    }

    static func testJob() {
        var job = ExportJob(id: "first", generation: 1, name: "Mac", folder: "Album", total: 3, now: 0)
        precondition(!job.mayContinue(generation: 1))
        precondition(job.request() && !job.request() && !job.mayContinue(generation: 1))
        precondition(!job.attach(id: "old", generation: 1, now: 1))
        precondition(!job.attach(id: "first", generation: 2, now: 1))
        precondition(job.attach(id: "first", generation: 1, now: 1))
        precondition(job.mayContinue(generation: 1) && !job.mayContinue(generation: 2))
        precondition(!job.attach(id: "first", generation: 1, now: 1))
        precondition(job.update(.init(complete: 2), now: 15) == .waiting)
        precondition(job.update(.init(complete: 2), now: 615) == .stalled)
        precondition(job.update(.init(complete: 3, pending: 1), now: 620) == .waiting)
        precondition(job.update(.init(complete: 4), now: 625) == .mismatch)
        precondition(job.update(.init(complete: 3), now: 630) == .complete)
        precondition(job.stop() && !job.stop() && !job.mayContinue(generation: 1))
        precondition(!job.attach(id: "first", generation: 1, now: 640))
    }
}
