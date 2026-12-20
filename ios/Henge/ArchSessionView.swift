import SwiftUI
import Metal
import QuartzCore
import UniformTypeIdentifiers

struct ArchCard: View {
    let installer: ArchInstaller
    let jitReady: Bool
    let jitNote: String
    let start: (ArchInstaller.Source?) -> Void
    let turnOnJIT: () -> Void
    private var guest: LinuxGuest { installer.guest }
    @AppStorage private var soundEnabled: Bool
    @AppStorage private var retina: Bool
    @State private var picking = false
    @State private var discarding = false
    @State private var problem: String?
    @State private var received: Int64 = 0
    @State private var desktop: UIImage?

    init(installer: ArchInstaller, jitReady: Bool, jitNote: String,
         start: @escaping (ArchInstaller.Source?) -> Void, turnOnJIT: @escaping () -> Void) {
        self.installer = installer
        self.jitReady = jitReady
        self.jitNote = jitNote
        self.start = start
        self.turnOnJIT = turnOnJIT
        _soundEnabled = AppStorage(wrappedValue: true, installer.guest.soundKey)
        _retina = AppStorage(wrappedValue: installer.guest.defaultRetina, installer.guest.retinaKey)
    }

    var body: some View {
        VStack(alignment: .leading, spacing: 14) {
            if let desktop {
                Image(uiImage: desktop)
                    .resizable().scaledToFit()
                    .clipShape(RoundedRectangle(cornerRadius: 18))
                    .frame(maxHeight: installer.installed ? 305 : 280)
                    .frame(maxWidth: .infinity)
                    .accessibilityHidden(true)
            }
            VStack(alignment: .leading, spacing: 4) {
                HStack(alignment: .firstTextBaseline) {
                    Text(guest == .arch ? "Arch Linux ARM" : "Omarchy").font(.title2.bold()).foregroundStyle(Desk.text)
                    Spacer()
                    Text("Experimental")
                        .font(.caption.weight(.semibold))
                        .foregroundStyle(Desk.accentLight)
                        .padding(.horizontal, 10).padding(.vertical, 5)
                        .background(Desk.accentLight.opacity(0.13), in: Capsule())
                }
                Text(guest == .arch ? "Wayland · Metal" : "Hyprland · Wayland · Metal")
                    .font(.subheadline).foregroundStyle(Desk.dim)
            }
            ArchResourceSettings(guest: guest)
            if Device.isPad {
                ArchDisplaySettings(guest: guest, retina: $retina)
                    .foregroundStyle(Desk.text)
            }
            Toggle(isOn: $soundEnabled) {
                Label("Audio output", systemImage: soundEnabled ? "speaker.wave.2" : "speaker.slash")
                    .font(.subheadline)
            }
            .foregroundStyle(Desk.text)
            .tint(Desk.accentLight)
            if !installer.installed {
                setup
            } else if !jitReady {
                Text(jitNote).font(.footnote).foregroundStyle(Desk.dim)
                Button("Turn On JIT", action: turnOnJIT).buttonStyle(DeskButtonStyle())
            } else {
                Button { start(nil) } label: { Label("Start \(guest.name)", systemImage: "play.fill") }
                    .buttonStyle(DeskButtonStyle())
            }
        }
        .padding(14)
        .deskCard(radius: 30)
        .onAppear {
            received = installer.received
            desktop = UIImage(contentsOfFile: installer.preview.path)
        }
        .fileImporter(isPresented: $picking, allowedContentTypes: [.zip]) { result in
            do { start(.file(try result.get())) }
            catch CocoaError.userCancelled { }
            catch { problem = error.localizedDescription }
        }
        .alert(guest.name, isPresented: Binding(get: { problem != nil }, set: { if !$0 { problem = nil } })) {
            Button("OK") { problem = nil }
        } message: { Text(problem ?? "") }
        .confirmationDialog("Remove the downloaded installer data?", isPresented: $discarding, titleVisibility: .visible) {
            Button("Remove Download", role: .destructive) {
                do {
                    try installer.discardDownload()
                    received = 0
                } catch { problem = error.localizedDescription }
            }
        }
        VStack(alignment: .leading, spacing: 12) {
            Label("\(guest.shortName) has its own 8 GiB disk. It grows as you use it.", systemImage: "internaldrive")
            Label("Open Shared from the Henge menu or in Files under Henge → Shared.", systemImage: "folder")
            Label("Shut down \(guest.shortName) to switch machines. A paused Mac stays saved.", systemImage: "power")
            if guest == .omarchy {
                Label("Super + Space opens the Omarchy menu. Super + Enter opens Terminal. To use left Option for Super, choose Henge → Swap Left Alt and Super.", systemImage: "keyboard")
            }
        }
        .font(.subheadline)
        .foregroundStyle(Desk.dim)
        .frame(maxWidth: .infinity, alignment: .leading)
        .padding(.horizontal, 8)
    }

    @ViewBuilder private var setup: some View {
        let size = ByteText.string(installer.manifest.bytes)
        Text(installer.hasDisk
             ? "Restore the missing \(guest.shortName) startup files. Your existing disk will be kept."
             : "Allow \(guest.setupGiB) GiB of free space. You can install \(guest.shortName) before turning on JIT.")
            .font(.footnote).foregroundStyle(Desk.dim)
        if installer.manifest.url != nil {
            Button { start(.download) } label: {
                if received >= installer.manifest.bytes {
                    Label("Finish Installing \(guest.name)", systemImage: "internaldrive")
                } else if received > 0 {
                    Label("Resume Download", systemImage: "arrow.down.circle")
                } else {
                    Label("Download & Install (\(size))", systemImage: "arrow.down.circle")
                }
            }
            .buttonStyle(DeskButtonStyle())
            if received > 0 {
                HStack {
                    Text("\(ByteText.string(received)) of \(size)").foregroundStyle(Desk.dim)
                    Spacer()
                    Button("Remove Download") { discarding = true }
                }
                .font(.footnote)
            }
        }
        Button { picking = true } label: {
            Label("Import Installer ZIP…", systemImage: "folder").frame(maxWidth: .infinity)
        }
        .buttonStyle(.bordered)
        .controlSize(.large)
    }
}

struct ArchSessionView: View {
    let source: ArchInstaller.Source?
    let close: () -> Void
    @Environment(\.scenePhase) private var scenePhase
    @State private var session: ArchSession

    init(installer: ArchInstaller, source: ArchInstaller.Source?, close: @escaping () -> Void) {
        self.source = source
        self.close = close
        _session = State(initialValue: ArchSession(installer: installer))
    }

    var body: some View {
        VStack(spacing: 0) {
            switch session.phase {
            case .preparing, .installing, .starting:
                ArchFirstStart(session: session)
            case .failed(let reason):
                ContentUnavailableView {
                    Label(source == nil ? "\(session.guest.name) couldn’t start" : "\(session.guest.name) couldn’t be installed",
                          systemImage: "exclamationmark.triangle")
                } description: {
                    Text(reason)
                } actions: {
                    Button("Back to Machines", action: close).buttonStyle(.borderedProminent)
                }
            case .running, .paused, .stopping:
                ArchConsole(session: session, active: scenePhase == .active)
            }
        }
        .frame(maxWidth: .infinity, maxHeight: .infinity)
        .foregroundStyle(.white)
        .background(Color.black.ignoresSafeArea())
        .statusBarHidden(Device.isPad)
        .persistentSystemOverlays(.hidden)
        .task {
            session.sceneChanged(active: scenePhase == .active)
            await session.run(source: source, close: close)
        }
        .onChange(of: scenePhase) { _, phase in
            session.sceneChanged(active: phase == .active)
        }
    }
}

private struct ArchResourceSettings: View {
    let guest: LinuxGuest
    @AppStorage private var memoryGB: Int
    @AppStorage private var cpus: Int

    init(guest: LinuxGuest) {
        self.guest = guest
        _memoryGB = AppStorage(wrappedValue: ArchResources.defaultMemoryGB, guest.memoryKey)
        _cpus = AppStorage(wrappedValue: ArchResources.defaultCPUs, guest.cpuKey)
    }

    var body: some View {
        VStack(alignment: .leading, spacing: 8) {
            ViewThatFits(in: .horizontal) {
                HStack(spacing: 18) {
                    memory
                    Divider().frame(height: 26)
                    processors
                }
                VStack(spacing: 12) {
                    memory
                    processors
                }
            }
            .font(.subheadline)
            .foregroundStyle(Desk.text)
            if memoryGB > Device.suggestedRAMGB {
                Text("Above \(Device.suggestedRAMGB) GB, this \(Device.name) may close Henge when \(guest.shortName) gets busy.")
                    .font(.footnote)
                    .foregroundStyle(Desk.warn)
                    .fixedSize(horizontal: false, vertical: true)
            }
        }
        .onAppear {
            let settings = ArchResources(memoryGB: memoryGB, cpus: cpus)
            if settings.memoryGB != memoryGB { memoryGB = settings.memoryGB }
            if settings.cpus != cpus { cpus = settings.cpus }
        }
    }

    private var memory: some View {
        ArchResourceStepper(title: "Memory", value: $memoryGB, range: ArchResources.memoryChoices,
                            display: "\(memoryGB) GB", identifier: guest.rawValue + ".memory")
    }

    private var processors: some View {
        ArchResourceStepper(title: "CPUs", value: $cpus, range: ArchResources.cpuChoices,
                            display: "\(cpus)", identifier: guest.rawValue + ".cpus")
    }
}

private struct ArchResourceStepper: View {
    let title: LocalizedStringKey
    @Binding var value: Int
    let range: ClosedRange<Int>
    let display: String
    let identifier: String

    var body: some View {
        HStack {
            Text(title).accessibilityHidden(true)
            Spacer()
            Text(display).fontWeight(.semibold).monospacedDigit().accessibilityHidden(true)
            Stepper(title, value: $value, in: range)
                .labelsHidden()
                .accessibilityValue(display)
                .accessibilityIdentifier(identifier)
        }
    }
}

private struct ArchDisplaySettings: View {
    let guest: LinuxGuest
    @Binding var retina: Bool

    var body: some View {
        VStack(alignment: .leading, spacing: 5) {
            Toggle(isOn: $retina) {
                Label("Retina (HiDPI)", systemImage: "display")
                    .font(.subheadline)
            }
            .tint(Desk.accentLight)
            Text("Render \(guest.shortName) at your iPad’s native resolution. Sharper text uses more memory and power.")
                .font(.footnote)
                .foregroundStyle(.secondary)
                .fixedSize(horizontal: false, vertical: true)
        }
    }
}

private struct ArchConsole: View {
    let session: ArchSession
    let active: Bool
    @State private var typing = false
    @State private var confirmingPower = false
    @State private var confirmingForce = false
    @State private var explainingInput = false
    @State private var clipboard = false
    @State private var displaySettings = false
    @State private var hidden = false
    @State private var anchor: UnitPoint?
    @State private var manual = false
    @State private var showHint = false
    private var guest: LinuxGuest { session.guest }
    @AppStorage private var hintsShown: Int
    @AppStorage private var capturePointer: Bool
    @AppStorage private var retina: Bool

    init(session: ArchSession, active: Bool) {
        self.session = session
        self.active = active
        _hintsShown = AppStorage(wrappedValue: 0, session.guest.hintsKey)
        _capturePointer = AppStorage(wrappedValue: true, session.guest.pointerKey)
        _retina = AppStorage(wrappedValue: session.guest.defaultRetina, session.guest.retinaKey)
    }

    private var canHide: Bool { !session.resumeFailed && session.phase != .stopping }
    private var pointerEnabled: Bool {
        active && session.phase == .running && !session.resumeFailed &&
            !confirmingPower && !confirmingForce && !explainingInput && !clipboard && !displaySettings
    }

    var body: some View {
        ZStack {
            if session.resumeFailed {
                ContentUnavailableView {
                    Label("\(guest.name) is paused", systemImage: "pause.circle")
                } description: {
                    Text("Henge couldn’t resume the guest. Its memory is still available.")
                } actions: {
                    Button("Try Again") { session.retryResume() }
                }
            } else {
                ArchScreen(guest: guest, retina: retina, active: active && session.phase != .paused,
                           checkControls: checkControls,
                           pointerEnabled: pointerEnabled, capture: capturePointer && hidden && !typing,
                           reveal: { setHidden(false) })
                    .overlay { KeyboardCatcher(active: $typing, forLinux: true).frame(width: 0, height: 0) }
                    .accessibilityAction(named: "Show Henge controls") { setHidden(false) }
                    .ignoresSafeArea(.container)
            }
        }
        .frame(maxWidth: .infinity, maxHeight: .infinity)
        .overlay(alignment: .top) {
            if !hidden || !canHide {
                ArchFloatingControls(anchor: $anchor) { buttons }
                    .transition(.opacity)
            } else if showHint {
                Text("Open Henge in \(guest.shortName) or tap with four fingers to show controls")
                    .font(.subheadline.weight(.medium))
                    .multilineTextAlignment(.center)
                    .padding(.horizontal, 18).padding(.vertical, 10)
                    .deskGlass(in: Capsule())
                    .padding(.horizontal).padding(.top, 52)
                    .allowsHitTesting(false)
                    .task {
                        do { try await Task.sleep(for: .seconds(3)) } catch { return }
                        withAnimation { showHint = false }
                    }
            }
        }
        .onChange(of: active) { _, value in
            if !value { clipboard = false; displaySettings = false }
        }
        .alert("Force stop \(guest.name)?", isPresented: $confirmingForce) {
            Button("Force Stop", role: .destructive) { session.forceStop() }
            Button("Cancel", role: .cancel) {}
        } message: {
            Text("Unsaved work will be lost and files being written may be damaged.")
        }
        .alert("Using \(guest.name)", isPresented: $explainingInput) {
            if Device.isPad {
                Button(capturePointer ? "Follow iPad Pointer" : "Capture in Full Screen") {
                    capturePointer.toggle()
                }
            }
            Button("OK", role: .cancel) {}
        } message: {
            Text(inputHelp)
        }
    }

    private var inputHelp: String {
        var help = "Use the Henge menu in \(guest.shortName) to show or hide these controls. A four-finger tap brings them back. Drag the handle to move them."
        if Device.isPad {
            help += capturePointer
                ? "\n\nIn full screen, hiding the controls captures your mouse or trackpad. If the pointer gets stuck, choose Follow iPad Pointer."
                : "\n\n\(guest.shortName) follows your iPad pointer, even with the controls hidden. Capture keeps the pointer inside \(guest.shortName) in full screen."
        }
        help += "\n\nSlide one finger to move the pointer. Tap to click, hold to drag, and use two fingers to scroll or tap for a right-click."
        return help + (guest == .omarchy
            ? "\n\nClick Omarchy next to Henge or press Super + Space for the menu. Super + Enter opens Terminal. Choose Henge → Swap Left Alt and Super to use left Option for Super and left Command for Alt."
            : "\n\nPress Control, Alt and T to open a terminal.")
    }

    // Reuse the screen's existing checks. An explicit choice while Linux
    // starts takes precedence over auto-hiding when its panel appears.
    private func checkControls() {
        guard session.phase == .running else { return }
        switch henge_vm_arch_controls(hidden ? 1 : 0) {
        case 1: setHidden(false)
        case 2: setHidden(true)
        case 3 where !manual && !typing && !clipboard && !displaySettings && !explainingInput && !confirmingPower && !confirmingForce:
            setHidden(true, automatic: true)
        default: break
        }
    }

    private func setHidden(_ value: Bool, automatic: Bool = false) {
        guard !value || canHide else { return }
        if !automatic { manual = true }
        guard value != hidden else { return }
        if value {
            typing = false
            clipboard = false
            displaySettings = false
            showHint = hintsShown < 3
            if showHint { hintsShown += 1 }
        } else {
            showHint = false
        }
        withAnimation(.easeInOut(duration: 0.2)) { hidden = value }
    }

    @ViewBuilder private var buttons: some View {
        if session.phase == .stopping {
            ProgressView().controlSize(.small)
            Text("Shutting down…").font(.caption).lineLimit(1)
        } else if !session.resumeFailed {
            control("Hide controls", icon: "eye.slash") { setHidden(true) }
            control("Keyboard", icon: "keyboard") { typing.toggle() }
                .foregroundStyle(typing ? Desk.accentLight : .white)
            control("Text clipboard", icon: "doc.on.clipboard") { clipboard = true }
                .disabled(session.phase != .running)
                .popover(isPresented: $clipboard) {
                    ArchClipboard(guest: guest)
                        .presentationCompactAdaptation(.popover)
                }
            if Device.isPad {
                control("Display settings", icon: "display") { displaySettings = true }
                    .popover(isPresented: $displaySettings) {
                        ArchDisplaySettings(guest: guest, retina: $retina)
                            .labelStyle(.titleAndIcon)
                            .foregroundStyle(.primary)
                            .frame(idealWidth: 280)
                            .padding()
                            .presentationCompactAdaptation(.popover)
                    }
            }
            control("Controls", icon: "questionmark.circle") { explainingInput = true }
            Divider().frame(height: 22).padding(.horizontal, 4)
        }
        control("Power", icon: "power") { confirmingPower = true }
            .foregroundStyle(Desk.bad)
            .confirmationDialog(guest.name, isPresented: $confirmingPower, titleVisibility: .visible) {
                if !session.resumeFailed {
                    Button("Shut Down \(guest.name)") { session.shutDown() }
                }
                Button("Force Stop…", role: .destructive) { confirmingForce = true }
                Button("Cancel", role: .cancel) {}
            } message: {
                Text("Save your work before shutting down. Henge returns to Machines when \(guest.shortName) finishes.")
            }
    }

    private func control(_ title: LocalizedStringKey, icon: String, action: @escaping () -> Void) -> some View {
        Button(action: action) {
            Label(title, systemImage: icon)
                .frame(width: 44, height: 44)
                .contentShape(Rectangle())
        }
    }
}

private struct ArchFloatingControls<Content: View>: View {
    @Binding var anchor: UnitPoint?
    @ViewBuilder let content: () -> Content
    @State private var width: CGFloat = 0
    @GestureState private var drag: CGSize = .zero

    var body: some View {
        GeometryReader { proxy in
            let dx = max(0, proxy.size.width - width - 16)
            let dy = max(0, proxy.size.height - 66)
            let x = dx * (anchor?.x ?? 0.5)
            let y = anchor.map { dy * $0.y } ?? min(42, dy)
            HStack(spacing: 0) {
                Image(systemName: "line.3.horizontal")
                    .font(.body.weight(.medium))
                    .foregroundStyle(.secondary)
                    .frame(width: 38, height: 44)
                    .contentShape(Rectangle())
                    .accessibilityLabel("Move controls")
                    .gesture(DragGesture(coordinateSpace: .global)
                        .updating($drag) { value, state, _ in state = value.translation }
                        .onEnded { value in
                            anchor = UnitPoint(x: min(1, max(0, (x + value.translation.width) / max(1, dx))),
                                               y: min(1, max(0, (y + value.translation.height) / max(1, dy))))
                        })
                content()
            }
            .labelStyle(.iconOnly)
            .font(.system(size: 19, weight: .medium))
            .buttonStyle(.plain)
            .fixedSize()
            .padding(.horizontal, 8)
            .frame(height: 50)
            .deskGlass(in: Capsule())
            .onGeometryChange(for: CGFloat.self) { $0.size.width } action: { width = $0 }
            .position(x: (proxy.size.width - dx) / 2 + min(dx, max(0, x + drag.width)),
                      y: 33 + min(dy, max(0, y + drag.height)))
        }
    }
}

/// No background reads. A transfer runs only while this control is visible.
/// Sending text changes the Wayland selection without typing or pressing Return.
private struct ArchClipboard: View {
    let guest: LinuxGuest
    @State private var transfer: Task<Void, Never>?
    @State private var message: String?
    @Environment(\.scenePhase) private var scenePhase

    var body: some View {
        VStack(alignment: .leading, spacing: 14) {
            Text("Text clipboard").font(.headline)
            HStack(spacing: 12) {
                PasteButton(payloadType: String.self) { values in
                    if let text = values.first { begin(text) }
                }
                Button("Copy from \(guest.shortName)") { begin(nil) }
                    .buttonStyle(.bordered)
            }
            .disabled(transfer != nil)
            .labelStyle(.titleAndIcon)
            if transfer != nil {
                ProgressView().frame(maxWidth: .infinity)
            } else {
                Text(message ?? "Use Paste to put text on the \(guest.shortName) clipboard.").font(.footnote).foregroundStyle(.primary)
                    .fixedSize(horizontal: false, vertical: true)
            }
        }
        .font(.body)
        .foregroundStyle(.primary)
        .tint(.accentColor)
        .frame(idealWidth: 270)
        .padding(18)
        .onDisappear { transfer?.cancel() }
    }

    private func begin(_ text: String?) {
        guard scenePhase == .active, transfer == nil else { return }
        if let text, text.isEmpty || text.utf8.count > 1 << 20 || text.utf8.contains(0) {
            message = "Choose plain text up to 1 MiB."
            return
        }
        let ticket = henge_vm_arch_clipboard_begin(text)
        guard ticket != 0 else {
            message = "Wait for the Henge menu in \(guest.shortName), then try again."
            return
        }
        transfer = Task { @MainActor in
            defer {
                henge_vm_arch_clipboard_cancel(ticket)
                transfer = nil
            }
            for _ in 0..<125 {
                guard !Task.isCancelled, scenePhase == .active else { return }
                var response: UnsafeMutablePointer<CChar>?
                let result = henge_vm_arch_clipboard_result(ticket, &response)
                if result == 0 {
                    try? await Task.sleep(for: .milliseconds(40))
                    continue
                }
                defer { free(response) }
                if result == 1, text != nil {
                    message = "Ready in \(guest.shortName). Press Ctrl‑V, or Ctrl‑Shift‑V in Terminal."
                } else if result == 1, let response, let value = String(validatingUTF8: response) {
                    UIPasteboard.general.string = value
                    message = "Copied from \(guest.shortName). You can paste in another app."
                } else if result == -2 {
                    message = "Copy some text in \(guest.shortName) first."
                } else if result == -3 {
                    message = "Choose plain text up to 1 MiB."
                } else {
                    message = "Couldn’t transfer text. Try again with the \(guest.shortName) desktop open."
                }
                return
            }
            message = "\(guest.shortName) didn’t respond. Check the Henge menu and try again."
        }
    }
}

private struct ArchFirstStart: View {
    let session: ArchSession

    var body: some View {
        VStack(spacing: 18) {
            Image(systemName: "terminal").font(.system(size: 44, weight: .light)).foregroundStyle(Desk.accentLight)
            if case .installing(let update) = session.phase {
                progress(update)
                Text("Keep Henge open until installation finishes.")
                    .multilineTextAlignment(.center).foregroundStyle(.secondary)
            } else {
                Text("Starting \(session.guest.name)").font(.title2.bold())
                ProgressView()
            }
            Button("Cancel") { session.cancel() }
                .disabled(session.cancelling)
        }
        .padding(24)
        .frame(maxWidth: 420)
    }

    @ViewBuilder private func progress(_ update: ArchInstaller.Progress) -> some View {
        switch update {
        case .preparing:
            Text("Preparing to install \(session.guest.name)").font(.title2.bold())
            ProgressView()
        case let .downloading(received, total):
            Text("Downloading \(session.guest.name)").font(.title2.bold())
            ProgressView(value: Double(received), total: Double(total))
            Text("\(ByteText.string(received)) of \(ByteText.string(total))").monospacedDigit()
            Text("You can cancel now and resume the download later.").foregroundStyle(.secondary)
        case let .importing(fraction):
            step("Checking the installer from Files", fraction)
        case let .verifying(fraction):
            step("Checking the download", fraction)
        case let .extracting(fraction):
            step("Unpacking \(session.guest.name)", fraction)
        case let .disk(fraction):
            step("Preparing the \(session.guest.shortName) disk", fraction)
        }
    }

    private func step(_ title: String, _ fraction: Double) -> some View {
        VStack(spacing: 18) {
            Text(title).font(.title2.bold())
            ProgressView(value: fraction)
            Text(fraction, format: .percent.precision(.fractionLength(0))).monospacedDigit()
        }
    }
}

/// wlroots sends the changed regions of each window straight to the host
/// compositor. No display link, pixel readback or per-frame SwiftUI updates.
private struct ArchMetalScreen: UIViewRepresentable {
    let retina: Bool

    final class Screen: UIView {
        override class var layerClass: AnyClass { CAMetalLayer.self }
        private var attached = false
        private var requested: ArchDisplayLayout?
        private var resize: Task<Void, Never>?
        var retina = false {
            didSet { if oldValue != retina { setNeedsLayout() } }
        }

        override func didMoveToWindow() {
            super.didMoveToWindow()
            if window == nil { detach() } else { setNeedsLayout() }
        }

        override func layoutSubviews() {
            super.layoutSubviews()
            guard let screen = window?.windowScene?.screen, bounds.width > 0, bounds.height > 0,
                  let target = layer as? CAMetalLayer else { return }
            if contentScaleFactor != screen.nativeScale { contentScaleFactor = screen.nativeScale }
            if let layout = ArchDisplayLayout(view: bounds.size, screen: screen.bounds.size,
                                              native: screen.nativeBounds.size, retina: retina,
                                              isPad: Device.isPad), requested != layout {
                requested = layout
                resize?.cancel()
                let generation = henge_vm_generation()
                resize = Task {
                    // Coalesce intermediate rotation, keyboard and window sizes.
                    do { try await Task.sleep(for: .milliseconds(120)) } catch { return }
                    guard generation == henge_vm_generation() else { return }
                    henge_vm_arch_resize(layout.width, layout.height, layout.scale)
                }
            }
            // The Metal presenter owns drawableSize across mode changes.
            guard !attached else { return }
            guard let device = MTLCreateSystemDefaultDevice() else { return }
            target.device = device
            target.pixelFormat = .bgra8Unorm
            target.framebufferOnly = false
            target.colorspace = CGColorSpace(name: CGColorSpace.sRGB)
            target.isOpaque = true
            attached = true
            henge_vm_set_arch_layer(Unmanaged.passUnretained(target).toOpaque())
        }

        func detach() {
            resize?.cancel()
            resize = nil
            requested = nil
            guard attached else { return }
            henge_vm_set_arch_layer(nil)
            attached = false
        }
    }

    func makeUIView(context: Context) -> Screen { Screen() }
    func updateUIView(_ uiView: Screen, context: Context) { uiView.retina = retina }
    static func dismantleUIView(_ uiView: Screen, coordinator: ()) { uiView.detach() }
}

/// Boot console and fallback for software Wayland. Keep the prior immutable
/// XRGB8888 copy alive for comparison and only publish changed frames.
private actor ArchFrameSource {
    private var storage: CGDataProvider?
    private var previous: UnsafePointer<UInt8>?
    private var count = 0

    func next() -> CGImage? {
        var pixels: UnsafePointer<UInt8>?
        var width: Int32 = 0, height: Int32 = 0, stride: Int32 = 0
        let result = withExtendedLifetime(storage) {
            henge_vm_arch_frame(previous, count, &pixels, &width, &height, &stride)
        }
        guard result == 0, let pixels else { return nil }
        let bytes = Int(stride) * Int(height)
        guard let provider = CGDataProvider(dataInfo: nil, data: pixels, size: bytes, releaseData: { _, data, _ in
            henge_vm_free_display(data.assumingMemoryBound(to: UInt8.self))
        }) else {
            henge_vm_free_display(pixels)
            return nil
        }
        let format = CGBitmapInfo(rawValue: CGImageAlphaInfo.noneSkipFirst.rawValue).union(.byteOrder32Little)
        guard let frame = CGImage(width: Int(width), height: Int(height), bitsPerComponent: 8, bitsPerPixel: 32,
                                  bytesPerRow: Int(stride), space: CGColorSpaceCreateDeviceRGB(), bitmapInfo: format,
                                  provider: provider, decode: nil, shouldInterpolate: true, intent: .defaultIntent) else { return nil }
        storage = provider
        previous = pixels
        count = bytes
        return frame
    }
}

private struct ArchScreen: View {
    let guest: LinuxGuest
    let retina: Bool
    let active: Bool
    let checkControls: () -> Void
    let pointerEnabled: Bool
    let capture: Bool
    let reveal: () -> Void
    @State private var size: CGSize = .zero
    @State private var image: CGImage?
    @State private var metal = false

    private struct Focus: Equatable {
        let enabled: Bool
        let capture: Bool
        let size: CGSize
    }

    var body: some View {
        let focus = Focus(enabled: pointerEnabled, capture: capture, size: size)
        ZStack {
            Color.black
            // Set the viewport during boot so the first Wayland frame and
            // newly launched applications already have the right density.
            if active {
                ArchMetalScreen(retina: retina)
                    .frame(maxWidth: .infinity, maxHeight: .infinity)
                    .opacity(metal ? 1 : 0)
                    .allowsHitTesting(false)
            }
            if !metal || !active {
                if let image {
                    Image(decorative: image, scale: 1).resizable().interpolation(.medium).scaledToFit()
                } else {
                    ProgressView("Starting \(guest.name)…")
                }
            }
        }
        .accessibilityLabel("\(guest.name) desktop")
        .overlay { ArchTrackpad(metal: metal, retina: retina, reveal: reveal) }
        .onGeometryChange(for: CGSize.self) { $0.size } action: { size = $0 }
        .task(id: focus) {
            // Return the system pointer for Henge's own controls. Ask again
            // once the window settles after multitasking or a foreground return.
            HardwareMouse.shared.focusArch(active: focus.enabled, capture: focus.capture)
            guard focus.enabled && focus.capture else { return }
            do { try await Task.sleep(for: .seconds(1)) } catch { return }
            HardwareMouse.shared.focusArch(active: true, capture: true)
        }
        .task(id: active) {
            guard active else { return }
            var frames = ArchFrameSource()
            var idle = 0
            while !Task.isCancelled {
                checkControls()
                if henge_vm_arch_metal() != 0 {
                    if !metal {
                        metal = true
                        image = nil
                        frames = ArchFrameSource()
                    }
                    // Only watch for returning to the Linux text console.
                    do { try await Task.sleep(for: .milliseconds(500)) } catch { return }
                    continue
                }
                if metal { metal = false }
                let serial = henge_vm_input_serial()
                if let frame = await frames.next() {
                    guard !Task.isCancelled else { return }
                    image = frame
                    idle = 0
                } else {
                    idle += 1
                }
                // During idle periods check for input cheaply between frames.
                for _ in 0..<(idle > 12 ? 4 : 1) {
                    do { try await Task.sleep(for: .milliseconds(32)) } catch { return }
                    if henge_vm_input_serial() != serial { break }
                }
            }
        }
    }
}
