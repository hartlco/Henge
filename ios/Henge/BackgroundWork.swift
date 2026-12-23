import BackgroundTasks
import Foundation
import UIKit

/// Only a user-started batch may keep a Mac running off screen. A pending
/// request is never a grant, and unrelated CPU activity cannot start a job.
@MainActor final class BackgroundWork: ObservableObject {
    static let shared = BackgroundWork()

    @Published private(set) var job: ExportJob?
    @Published private(set) var message: String?
    private var continued: AnyObject? // BGContinuedProcessingTask, available on iPadOS 26
    private var monitor: Task<Void, Never>?
    private var saveWhenAway: (() -> Void)?

    var active: Bool { job != nil }
    var supported: Bool {
        #if compiler(>=6.2)
        if #available(iOS 26.0, *) { return BGTaskScheduler.supportedResources.contains(.gpu) }
        #endif
        return false
    }

    private var now: TimeInterval { ProcessInfo.processInfo.systemUptime }

    func begin(macName: String, folder: String, count: Int) {
        guard job == nil else { return }
        guard supported else {
            message = "Background GPU access is unavailable. Keep henge-ngx open for this export."
            return
        }
        guard UIApplication.shared.applicationState == .active, henge_vm_state() == 1, henge_vm_sleeping() == 0,
              let bundle = Bundle.main.bundleIdentifier else {
            message = "Wake the Mac and start the export with henge-ngx open."
            return
        }
        let name = folder.trimmingCharacters(in: .whitespacesAndNewlines)
        guard (1...ExportJob.maxCount).contains(count), PhotoExportBatch.validName(name),
              !SharedFolders.entries.contains(where: { $0.name.caseInsensitiveCompare(name) == .orderedSame }) else {
            message = "Enter a JPEG count and a folder name in Shared. Choose a name different from any linked drive or folder."
            return
        }
        let id = bundle + ".export." + UUID().uuidString
        job = ExportJob(id: id, generation: henge_vm_generation(), name: macName, folder: name, total: count, now: now)
        message = nil
        Sharing.cancelSleepCheck()
        UIApplication.shared.isIdleTimerDisabled = true
        monitor = Task {
            do {
                let shared = Sharing.folder
                let batch = try await Task.detached(priority: .utility) {
                    try PhotoExportBatch(shared: shared, name: name)
                }.value
                guard !Task.isCancelled, job?.id == id else { return }
                #if compiler(>=6.2)
                if #available(iOS 26.0, *) {
                    try submit()
                    let deadline = now + 10
                    while job?.phase == .requesting && job?.id == id {
                        guard now < deadline else { return end("The iPad didn’t grant background time. Keep henge-ngx open.") }
                        try await Task.sleep(for: .milliseconds(250))
                    }
                    while !Task.isCancelled, job?.id == id, job?.phase == .running {
                        try await Task.sleep(for: .seconds(3))
                        guard job?.mayContinue(generation: henge_vm_generation()) == true,
                              henge_vm_state() == 1, henge_vm_sleeping() == 0 else {
                            if job?.id == id { end("The Mac stopped or went to sleep. Check the exported files.") }
                            return
                        }
                        let files = try await batch.sample(now: now) { henge_vm_shared_file_open($0, $1) == 0 }
                        guard !Task.isCancelled, job?.id == id else { return }
                        report(files)
                    }
                }
                #endif
            } catch {
                if !Task.isCancelled && job?.id == id { end(error.localizedDescription) }
            }
        }
    }

    /// Called at both inactive and background. Only an attached GPU task
    /// owns the transition. Otherwise the ordinary pause path takes over.
    func leaving(save: @escaping () -> Void) -> Bool {
        guard let job else { return false }
        if job.phase == .stopping && saveWhenAway != nil { return true }
        guard continued != nil, job.mayContinue(generation: henge_vm_generation()),
              henge_vm_state() == 1, henge_vm_sleeping() == 0 else {
            end("Background work wasn’t ready. Return to henge-ngx and check your export.")
            return false
        }
        saveWhenAway = save
        return true
    }

    /// An early return is neither completion nor cancellation of an export.
    func cameBack() { saveWhenAway = nil }

    func stop() { end("Background work stopped. The export can continue with henge-ngx open.") }

    func sessionClosed() {
        saveWhenAway = nil
        end("The Mac session ended.")
        message = nil
    }

    #if compiler(>=6.2)
    @available(iOS 26.0, *)
    private func submit() throws {
        guard UIApplication.shared.applicationState == .active, supported, job?.generation == henge_vm_generation(),
              job?.request() == true, let job else {
            throw PhotoExportBatch.Problem("No background access. Keep henge-ngx open for this export.")
        }
        // Each job gets a unique permitted identifier. A delayed grant or
        // expiration from an earlier batch must never affect its successor.
        let ok = BGTaskScheduler.shared.register(forTaskWithIdentifier: job.id, using: .main) { task in
            guard let task = task as? BGContinuedProcessingTask else { task.setTaskCompleted(success: false); return }
            MainActor.assumeIsolated { BackgroundWork.shared.attach(task) }
        }
        guard ok else { throw PhotoExportBatch.Problem("Couldn’t register this export. Keep henge-ngx open.") }
        let request = BGContinuedProcessingTaskRequest(identifier: job.id, title: title(job),
                                                        subtitle: "Waiting for \(job.total) new JPEGs")
        request.requiredResources = .gpu
        request.strategy = .fail
        do {
            try BGTaskScheduler.shared.submit(request)
            log("requested background GPU access for \(job.total) JPEGs")
        } catch {
            log("request refused (\((error as NSError).code))")
            throw PhotoExportBatch.Problem("The iPad declined background work. Keep henge-ngx open for this export.")
        }
    }

    @available(iOS 26.0, *)
    private func attach(_ task: BGContinuedProcessingTask) {
        let id = task.identifier
        guard UIApplication.shared.applicationState == .active, henge_vm_state() == 1, henge_vm_sleeping() == 0,
              job?.attach(id: id, generation: henge_vm_generation(), now: now) == true, let job else {
            task.setTaskCompleted(success: false)
            if job?.id == id && job?.phase == .requesting { end("Background work couldn’t start. Keep henge-ngx open.") }
            return
        }
        continued = task
        task.expirationHandler = {
            DispatchQueue.main.async {
                let work = BackgroundWork.shared
                if work.job?.id == id { work.end("The iPad or the user stopped background work. Check the files in Shared.") }
            }
        }
        task.progress.totalUnitCount = Int64(job.total)
        task.progress.completedUnitCount = 0
        log("attached to a background GPU task")
    }

    private func title(_ job: ExportJob) -> String { "Exporting JPEGs from \(job.name)" }

    @available(iOS 26.0, *)
    private func report(_ files: PhotoExportBatch.Count) {
        guard let task = continued as? BGContinuedProcessingTask, var current = job else { return }
        let previous = current.count
        let result = current.update(files, now: now)
        if files != previous {
            job = current
            let count = files.complete
            let pending = files.pending > 0 ? " · \(files.pending) pending" : ""
            if count < current.total || result == .complete { task.progress.completedUnitCount = Int64(count) }
            task.updateTitle(title(current), subtitle: "\(count) of \(current.total) JPEGs in \(current.folder)\(pending)")
            log("\(count) of \(current.total) readable JPEGs\(pending)")
        }
        switch result {
        case .waiting: break
        case .complete: end("Found \(files.complete) new JPEGs in \(current.folder).", success: true)
        case .mismatch: end("More JPEGs appeared than expected. Check the batch in Files.")
        case .stalled: end("No new JPEG finished for ten minutes. Check the Mac and the files in Shared.")
        }
    }
    #endif

    /// Keep the grant through the GPU drain. A simultaneous scene transition
    /// can enqueue at most one save for this absence (AppSwitch).
    private func end(_ reason: String, success: Bool = false) {
        guard job?.stop() == true, let job else { return }
        monitor?.cancel()
        monitor = nil
        log("ending after \(Int(now - job.start)) s, \(job.count.complete) of \(job.total), success \(success)")
        let finish = { [self] in
            guard self.job?.id == job.id else { return }
            if job.generation == henge_vm_generation() { saveWhenAway?() }
            saveWhenAway = nil
            #if compiler(>=6.2)
            if #available(iOS 26.0, *) {
                if let task = continued as? BGContinuedProcessingTask {
                    task.expirationHandler = nil
                    task.setTaskCompleted(success: success)
                } else {
                    BGTaskScheduler.shared.cancel(taskRequestWithIdentifier: job.id)
                }
            }
            #endif
            continued = nil
            self.job = nil
            message = reason
        }
        if saveWhenAway != nil && continued != nil && job.generation == henge_vm_generation() {
            InstantResume.pauseForBackground(done: finish)
        } else {
            finish()
        }
    }

    private func log(_ text: String) { HengeLog.log("background", text) }
}
