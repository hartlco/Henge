import SwiftUI

/// A restart failed before any CPU ran. The session can still be saved or resumed.
struct SessionRecoveryView: View {
    let name: String
    let retry: () -> Void
    let save: () -> Void

    var body: some View {
        ZStack {
            Color.black.opacity(0.55).contentShape(Rectangle())
            ViewThatFits(in: .vertical) {
                card
                ScrollView { card }
            }
            .padding()
        }
        .accessibilityAddTraits(.isModal)
        .accessibilityIdentifier("recover-paused-mac")
    }

    private var card: some View {
        VStack(spacing: 16) {
            Text("\(name) is paused in memory")
                .font(.headline)
            Text("henge-ngx couldn’t restart the Mac. Keep henge-ngx open until you resume or save the session. Closing the app now could lose your work.")
                .font(.subheadline)
                .foregroundStyle(.secondary)
            Button("Try Again", action: retry)
                .buttonStyle(.borderedProminent)
            Button("Save and Close", action: save)
                .buttonStyle(.bordered)
        }
        .controlSize(.large)
        .foregroundStyle(.white)
        .multilineTextAlignment(.center)
        .padding(24)
        .frame(maxWidth: 360)
        .background(Color(white: 0.1), in: RoundedRectangle(cornerRadius: 22))
    }
}

/// Keep a brief app switch visually quiet. Long restores show the portion
/// of the saved session read from disk, including on slow external storage.
struct SessionLoadingView: View {
    let name: String
    let start: SessionStart?
    @State private var visible = false
    @State private var progress: Double?
    @State private var cancelling = false

    var body: some View {
        ZStack {
            Color.black.opacity(visible ? 0.45 : 0.001).contentShape(Rectangle())
            if visible {
                VStack(spacing: 14) {
                    if cancelling {
                        ProgressView("Cancelling…")
                    } else {
                        Text(start?.restoring == false ? "Starting \(name)…" : "Resuming \(name)…")
                            .font(.headline)
                        if let progress, progress < 1 {
                            ProgressView(value: progress)
                            Text("\(progress.formatted(.percent.precision(.fractionLength(0)))) of the saved session loaded")
                                .font(.footnote).foregroundStyle(.secondary)
                        } else {
                            ProgressView()
                        }
                        if let start {
                            Button("Cancel", role: .cancel) {
                                cancelling = true
                                start.cancel()
                            }
                            .buttonStyle(.bordered)
                        }
                    }
                }
                .tint(.white)
                .foregroundStyle(.white)
                .multilineTextAlignment(.center)
                .padding(24)
                .frame(maxWidth: 340)
                .background(Color(white: 0.1), in: RoundedRectangle(cornerRadius: 22))
                .padding()
                .accessibilityIdentifier("resuming-mac")
            }
        }
        .task {
            do {
                try await Task.sleep(for: .milliseconds(180))
                visible = true
                guard let start, start.restoring else { return }
                while !Task.isCancelled {
                    progress = start.fraction
                    try await Task.sleep(for: .milliseconds(200))
                }
            } catch {}
        }
    }
}
