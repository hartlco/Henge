import SwiftUI

struct PhotoExportSection: View {
    let macName: String
    @ObservedObject private var work = BackgroundWork.shared
    @State private var folder = "Photo Export"
    @State private var quantity = ""

    var body: some View {
        Section("Background Export") {
            if let job = work.job {
                status(job)
            } else if work.supported {
                DisclosureGroup("Finish This Export") {
                    Text("Before starting a JPEG export on the Mac, enter the number of photos and a folder name. henge-ngx creates the folder in Shared if needed.")
                    TextField("Folder in Shared", text: $folder)
                        .autocorrectionDisabled()
                    TextField("Number of JPEGs", text: $quantity)
                        .keyboardType(.numberPad)
                    Button("Request Background Access") {
                        work.begin(macName: macName, folder: folder, count: Int(quantity) ?? 0)
                    }
                    .disabled(!(1...ExportJob.maxCount).contains(Int(quantity) ?? 0) || folder.isEmpty)
                    Text("Use a dedicated folder. Only new, readable JPEGs count. The Mac pauses and saves in the background when the batch finishes or access ends. Ten minutes with no new completed image also stops background work.")
                        .font(.footnote).foregroundStyle(.secondary)
                }
            } else {
                Text("Keep henge-ngx open for exports. Background GPU access is unavailable on this device or build.")
                    .font(.footnote).foregroundStyle(.secondary)
            }
            if let message = work.message {
                Text(message).font(.footnote)
            }
        }
    }

    @ViewBuilder private func status(_ job: ExportJob) -> some View {
        switch job.phase {
        case .preparing, .requesting:
            ProgressView("Keep henge-ngx open while it requests background access…")
        case .running:
            Text("Ready for background work").font(.headline)
            Text("On the Mac, export to My Shared Files → \(job.folder). You can switch apps during this batch.")
            ProgressView(value: Double(min(job.count.complete, job.total)), total: Double(job.total)) {
                Text("\(job.count.complete) of \(job.total) JPEGs ready")
            }
            if job.count.pending > 0 {
                Text("\(job.count.pending) pending. henge-ngx waits for files to close before checking them.")
                    .font(.footnote).foregroundStyle(.secondary)
            }
        case .stopping:
            ProgressView("Finishing background work…")
        }
        if job.phase != .stopping {
            Button("Stop Background Work", role: .destructive) { work.stop() }
        }
    }
}
