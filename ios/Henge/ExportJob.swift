import Foundation

/// A task request is never permission to run in the background. Match the
/// actual grant to both this export and the current VM before relying on it.
struct ExportJob {
    enum Phase { case preparing, requesting, running, stopping }
    enum Result { case waiting, complete, mismatch, stalled }
    static let maxCount = 1000
    static let timeout: TimeInterval = 10 * 60

    let id: String
    let generation: UInt64
    let name: String
    let folder: String
    let total: Int
    let start: TimeInterval
    private(set) var phase = Phase.preparing
    private(set) var count = PhotoExportBatch.Count()
    private var high = 0
    private var lastProgress: TimeInterval = 0

    init(id: String, generation: UInt64, name: String, folder: String, total: Int, now: TimeInterval) {
        self.id = id
        self.generation = generation
        self.name = name
        self.folder = folder
        self.total = total
        start = now
    }

    mutating func request() -> Bool {
        guard phase == .preparing else { return false }
        phase = .requesting
        return true
    }

    mutating func attach(id: String, generation: UInt64, now: TimeInterval) -> Bool {
        guard phase == .requesting, self.id == id, self.generation == generation else { return false }
        phase = .running
        lastProgress = now
        return true
    }

    func mayContinue(generation: UInt64) -> Bool {
        phase == .running && self.generation == generation
    }

    mutating func update(_ files: PhotoExportBatch.Count, now: TimeInterval) -> Result {
        guard phase == .running else { return .waiting }
        count = files
        if count.complete > total { return .mismatch }
        if count.complete == total && count.pending == 0 { return .complete }
        if count.complete > high {
            high = count.complete
            lastProgress = now
        }
        return now - lastProgress >= Self.timeout ? .stalled : .waiting
    }

    mutating func stop() -> Bool {
        guard phase != .stopping else { return false }
        phase = .stopping
        return true
    }
}
