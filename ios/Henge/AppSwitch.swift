import Foundation

/// Scene changes arrive on the main actor. The serial VM queue can still be
/// saving an earlier transition. Only the small withdrawal flag crosses queues.
struct AppSwitch {
    final class Request: @unchecked Sendable {
        let generation: UInt64
        private let lock = NSLock()
        private var withdrawn = false
        private var expired = false

        fileprivate init(_ generation: UInt64) { self.generation = generation }

        func isCurrent(_ liveGeneration: UInt64) -> Bool {
            generation == liveGeneration && lock.withLock { !withdrawn }
        }

        fileprivate func withdraw() { lock.withLock { withdrawn = true } }
        func expire() { lock.withLock { expired = true } }

        /// Called between disk batches, without ever waiting on the VM or the main actor.
        var cancelSave: Bool { lock.withLock { withdrawn || expired } }
    }

    private var request: Request?
    private var away = false
    private var saving = false

    mutating func leave(_ generation: UInt64) -> Request {
        if away, let request, request.generation == generation { return request }
        return replace(generation, away: true)
    }

    /// Inactive and background belong to one absence. A continued-processing
    /// task finishing at the same time must not start a second write.
    mutating func save(_ generation: UInt64) -> Request? {
        let request = leave(generation)
        guard !saving else { return nil }
        saving = true
        return request
    }

    mutating func returnToApp(_ generation: UInt64) -> Request {
        replace(generation, away: false)
    }

    /// An explicit Pause owns its save through completion. Suppress a queued
    /// foreground continue that has not yet started.
    mutating func pauseAndRelease() {
        request?.withdraw()
        request = nil
        away = false
        saving = false
    }

    private mutating func replace(_ generation: UInt64, away: Bool) -> Request {
        request?.withdraw()
        let next = Request(generation)
        request = next
        self.away = away
        saving = false
        return next
    }
}
