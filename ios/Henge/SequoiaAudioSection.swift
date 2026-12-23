import SwiftUI

struct SequoiaAudioSection: View {
    let typeCommand: (String) -> Void

    var body: some View {
        Section("Sequoia audio") {
            Button("Type the Restore Audio Routing Command") { typeCommand(Sharing.restoreAudioCommand) }
            Text("Audio Power Saving from earlier henge-ngx builds makes Safari’s video crash and saves no power henge-ngx can measure. If you turned it on, open Terminal in the Mac with its keyboard layout set to U.S., tap the command and press Return when it finishes typing. Enter your Mac password when prompted, then restart macOS.")
                .font(.footnote).foregroundStyle(.secondary)
        }
    }
}
