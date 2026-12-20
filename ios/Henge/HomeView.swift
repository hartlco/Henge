import SwiftUI
import UniformTypeIdentifiers

/// Choosing a guest leaves the disks and any saved Mac session alone.
struct HomeView: View {
    @ObservedObject private var machines = Machines.shared
    @ObservedObject private var jit = JITCoordinator.shared
    @ObservedObject private var installer = Installer.shared
    @Binding var running: RunningGuest?
    @Binding var tab: RootView.Tab
    @State private var picking = false
    @State private var jitReady = JITBootstrap.ready
    @State private var chosen: UUID?
    @State private var linux: LinuxGuest?

    /// The Mac on show: the one picked, or the one used last.
    private var mac: VirtualMac? {
        if let chosen, let mac = machines.all.first(where: { $0.id == chosen }) { return mac }
        return machines.all.max { ($0.lastUsed ?? $0.added) < ($1.lastUsed ?? $1.added) }
    }

    var body: some View {
        NavigationStack {
            ScrollView {
                VStack(spacing: 14) {
                    if !ArchInstaller.bundled.isEmpty {
                        Picker("Operating system", selection: $linux) {
                            Text("macOS").tag(LinuxGuest?.none)
                            ForEach(ArchInstaller.bundled, id: \.guest) { item in
                                Text(item.guest.name).tag(Optional(item.guest))
                            }
                        }
                        .pickerStyle(.segmented)
                    }
                    notices
                    if let selected = ArchInstaller.bundled.first(where: { $0.guest == linux }) {
                        ArchCard(installer: selected, jitReady: jitReady,
                                 jitNote: JITBootstrap.lastFailure ?? jit.automaticDescription,
                                 start: { running = .linux(selected, $0) }, turnOnJIT: { jit.enable() })
                            .id(selected.guest)
                            .id(running == nil)
                            .disabled(machines.exporting != nil || installer.busy)
                    } else if let mac {
                        MacHero(mac: mac, jitReady: jitReady, start: { running = .mac(mac) }, turnOnJIT: { jit.enable() },
                                jitNote: jitReady ? nil : (JITBootstrap.lastFailure ?? jit.automaticDescription))
                            .disabled(machines.exporting != nil || installer.busy)
                        HStack(spacing: 10) {
                            FactTile(title: "Disk", value: ByteText.string(UInt64(max(mac.bytesUsed, 0))))
                            FactTile(title: "Last used", value: mac.lastUsedText)
                        }
                        others(besides: mac)
                    } else {
                        firstMac
                    }
                }
                .padding(.horizontal, 16)
                .padding(.bottom, 24)
                .deskColumn()
            }
            .background(Desk.page)
            .navigationTitle("Henge")
            .navigationDestination(for: VirtualMac.self) { MacSettingsView(mac: $0) }
            .toolbar {
                ToolbarItem(placement: .primaryAction) {
                    Menu {
                        Button("Install macOS…") { tab = .install }
                        Button("Bring in a Mac from a computer…") { picking = true }
                    } label: {
                        Image(systemName: "plus")
                    }
                    .accessibilityLabel("Add a Mac")
                }
            }
            .fileImporter(isPresented: $picking, allowedContentTypes: [.folder]) { result in
                if case let .success(url) = result { machines.importFolder(url) }
            }
            .task(id: running == nil) {
                guard running == nil else { return }
                while !Task.isCancelled { // the region may be claimed after a hand-off to StikDebug
                    jitReady = JITBootstrap.ready
                    try? await Task.sleep(nanoseconds: 1_000_000_000)
                }
            }
        }
    }

    @ViewBuilder private var notices: some View {
        if Device.chipTooOld {
            NoticeRow(symbol: "exclamationmark.triangle.fill", text: Device.chipTooOldText, tint: Desk.bad)
        }
        if installer.busy {
            Button { tab = .install } label: {
                NoticeRow(symbol: "arrow.down.circle.fill", text: "Installing \(installer.machineName)…", trailing: "See")
            }
        }
        if let name = machines.importing {
            NoticeRow(symbol: "square.and.arrow.down.fill",
                      text: machines.unpacked > 0 ? String(format: "Unpacking %@'s disk… %.0f%%", name, machines.unpacked * 100) : "Bringing in \(name)…")
        }
        if let name = machines.exporting {
            NoticeRow(symbol: "square.and.arrow.up.fill",
                      text: "Exporting \(name)… \(Int(machines.exported * 100))%. Keep Henge open.")
        }
        if let error = machines.lastError {
            NoticeRow(symbol: "exclamationmark.triangle.fill", text: error, tint: Desk.bad)
        }
    }

    private var firstMac: some View {
        VStack(spacing: 14) {
            Image(systemName: "macwindow.on.rectangle")
                .font(.system(size: 54, weight: .light))
                .foregroundStyle(Desk.accentLight)
                .frame(maxWidth: .infinity)
                .frame(height: 190)
                .background(Desk.raised.opacity(0.5), in: RoundedRectangle(cornerRadius: 18, style: .continuous))
            Text("No Mac yet").font(.system(size: 24, weight: .bold))
            Text("Install macOS on this \(Device.name), or bring in a Mac made on a computer.")
                .font(.system(size: 15)).foregroundStyle(Desk.dim).multilineTextAlignment(.center)
            Button("Install macOS") { tab = .install }.buttonStyle(DeskButtonStyle())
            Button("Bring in a Mac") { picking = true }
                .font(.system(size: 15, weight: .semibold)).foregroundStyle(Desk.accentLight)
        }
        .padding(14)
        .deskCard(radius: 30)
    }

    @ViewBuilder private func others(besides shown: VirtualMac) -> some View {
        let rest = machines.all.filter { $0.id != shown.id }
        if !rest.isEmpty {
            DeskHeading("Other Macs")
            VStack(spacing: 0) {
                ForEach(rest) { other in
                    Button { chosen = other.id } label: {
                        HStack {
                            VStack(alignment: .leading, spacing: 2) {
                                Text(other.name).font(.system(size: 16, weight: .medium)).foregroundStyle(Desk.text)
                                Text(SavedSession.hasSave(for: other) ? "\(other.summary) · Paused" : other.summary)
                                    .font(.system(size: 13)).foregroundStyle(Desk.dim)
                            }
                            Spacer()
                            Image(systemName: "chevron.right").font(.system(size: 13, weight: .semibold)).foregroundStyle(Desk.faint)
                        }
                        .padding(.horizontal, 17)
                        .padding(.vertical, 12)
                        .contentShape(Rectangle())
                    }
                    if other.id != rest.last?.id { Rectangle().fill(Desk.hairline).frame(height: 0.5) }
                }
            }
            .deskCard()
        }
    }
}

extension VirtualMac {
    var bytesUsed: Int64 {
        Int64((try? disk.resourceValues(forKeys: [.totalFileAllocatedSizeKey]))?.totalFileAllocatedSize ?? 0)
    }

    var lastUsedText: String {
        guard let lastUsed else { return "Never" }
        if Calendar.current.isDateInToday(lastUsed) { return "Today" }
        if Calendar.current.isDateInYesterday(lastUsed) { return "Yesterday" }
        return lastUsed.formatted(.dateTime.month(.abbreviated).day())
    }

    var summary: String {
        var parts: [String] = []
        if let osName { parts.append(osName) }
        parts.append("\(ramMB / 1024) GB")
        return parts.joined(separator: " · ")
    }
}

/// Both recovery screens require the same confirmation before abandoning a session.
struct StartFreshButton: View {
    let mac: VirtualMac
    let start: () -> Void
    @State private var confirmFresh = false
    @State private var discardFailed = false

    var body: some View {
        Button("Start Up Fresh Instead") { confirmFresh = true }
            .font(.system(size: 15, weight: .semibold))
            .foregroundStyle(Desk.accentLight)
            .confirmationDialog("Start \(mac.name) up fresh?", isPresented: $confirmFresh, titleVisibility: .visible) {
                Button("Start Up Fresh", role: .destructive) {
                    if SavedSession.discard(for: mac) { start() }
                    else { discardFailed = true }
                }
            } message: {
                Text("This deletes the saved session and starts the Mac as after a power cut. Any unsaved work will be lost.")
            }
            .alert("Couldn’t remove the save", isPresented: $discardFailed) {
                Button("OK", role: .cancel) {}
            } message: {
                Text("Check access to the Mac’s folder and try again.")
            }
    }
}

/// The picture of the Mac, its name, and Start.
private struct MacHero: View {
    let mac: VirtualMac
    let jitReady: Bool
    let start: () -> Void
    let turnOnJIT: () -> Void
    let jitNote: String?
    @AppStorage("henge.cpus") private var cpus = 4

    var body: some View {
        let hasSave = SavedSession.hasSave(for: mac)
        VStack(spacing: 0) {
            NavigationLink(value: mac) {
                VStack(spacing: 0) {
                    preview
                    HStack {
                        Text(mac.name).font(.system(size: 24, weight: .bold)).foregroundStyle(Desk.text).lineLimit(1)
                        Spacer()
                        Text(jitReady ? "JIT on" : "JIT off")
                            .font(.system(size: 13, weight: .semibold))
                            .foregroundStyle(jitReady ? Desk.good : Desk.warn)
                            .padding(.horizontal, 11)
                            .padding(.vertical, 5)
                            .background((jitReady ? Desk.good : Desk.warn).opacity(0.13), in: Capsule())
                        Image(systemName: "chevron.right").font(.system(size: 13, weight: .semibold)).foregroundStyle(Desk.faint)
                    }
                    .padding(.top, 15)
                    .padding(.horizontal, 5)
                    Text("\(mac.summary) · \(cpus) CPUs")
                        .font(.system(size: 15))
                        .foregroundStyle(Desk.dim)
                        .frame(maxWidth: .infinity, alignment: .leading)
                        .padding(.horizontal, 5)
                        .padding(.top, 3)
                }
            }
            .buttonStyle(.plain)
            if hasSave, let pausedAt = SavedSession.savedAt(for: mac) {
                TimelineView(.periodic(from: .now, by: 30)) { _ in
                    Label("Paused \(pausedAt.formatted(.relative(presentation: .named)))", systemImage: "pause.circle.fill")
                        .font(.system(size: 15, weight: .medium))
                        .foregroundStyle(Desk.accentLight)
                        .frame(maxWidth: .infinity, alignment: .leading)
                        .padding(.horizontal, 5)
                        .padding(.top, 8)
                }
            }
            if jitReady {
                Button(action: start) {
                    if hasSave {
                        Label("Resume", systemImage: "play.fill")
                    } else {
                        Label("Start", systemImage: "play.fill")
                    }
                }
                .buttonStyle(DeskButtonStyle())
                .padding(.top, 15)
                if hasSave {
                    StartFreshButton(mac: mac, start: start).padding(.top, 12)
                }
            } else {
                if let jitNote {
                    Text(jitNote).font(.system(size: 13)).foregroundStyle(Desk.dim)
                        .frame(maxWidth: .infinity, alignment: .leading)
                        .padding(.horizontal, 5)
                        .padding(.top, 10)
                }
                Button("Turn On JIT", action: turnOnJIT)
                    .buttonStyle(DeskButtonStyle())
                    .padding(.top, 15)
            }
        }
        .padding(14)
        .deskCard(radius: 30)
    }

    @ViewBuilder private var preview: some View {
        ZStack {
            Desk.raised.opacity(0.5)
            if let image = UIImage(contentsOfFile: MacPreview.file(for: mac).path) {
                Image(uiImage: image).resizable().aspectRatio(contentMode: .fill)
            } else {
                Image(systemName: "macwindow.on.rectangle")
                    .font(.system(size: 46, weight: .light))
                    .foregroundStyle(Desk.faint)
            }
        }
        .aspectRatio(mac.aspect, contentMode: .fit)
        .clipShape(RoundedRectangle(cornerRadius: 18, style: .continuous))
        .overlay(RoundedRectangle(cornerRadius: 18, style: .continuous).stroke(Desk.hairline, lineWidth: 0.5))
        .accessibilityHidden(true)
    }
}

private struct FactTile: View {
    let title: String
    let value: String
    var body: some View {
        VStack(alignment: .leading, spacing: 3) {
            Text(title).font(.system(size: 13)).foregroundStyle(Desk.dim)
            Text(value).font(.system(size: 21, weight: .bold)).foregroundStyle(Desk.text).lineLimit(1).minimumScaleFactor(0.7)
        }
        .frame(maxWidth: .infinity, alignment: .leading)
        .padding(15)
        .deskCard()
    }
}

struct NoticeRow: View {
    let symbol: String
    let text: String
    var trailing: String?
    var tint: Color = Desk.accentLight

    var body: some View {
        HStack(spacing: 11) {
            Image(systemName: symbol).foregroundStyle(tint)
            Text(text).font(.system(size: 15)).foregroundStyle(Desk.text).multilineTextAlignment(.leading)
            Spacer(minLength: 4)
            if let trailing { Text(trailing).font(.system(size: 15, weight: .semibold)).foregroundStyle(Desk.accentLight) }
        }
        .padding(14)
        .deskCard()
    }
}
