import SwiftUI
import UniformTypeIdentifiers

/// A running Mac. Upright, its screen sits above a trackpad; on its side the screen fills the device
/// and is its own trackpad. Zoomed in, the screen fills the device either way and follows the pointer.
/// A keyboard, trackpad or mouse attached to an iPad works throughout.
struct SessionView: View {
    let mac: VirtualMac
    let close: () -> Void

    @StateObject private var display = DisplayRouter()
    @State private var error: String?
    @State private var state: Int32 = 0
    @State private var bootAttempt = 0
    @State private var launch: SessionStart?
    @State private var returning = false
    @State private var resumeBlocked = false
    @State private var activeScene = false
    @State private var cpusOn: Int32 = 0
    @State private var refreshHz: UInt32 = 0
    @State private var wakeReason: String?
    @State private var userCode = false
    @State private var blocksPerSecond: Double = 0
    @State private var framesOut: UInt64 = 0
    @State private var framesIn: UInt64 = 0
    @State private var memory = SessionMemory()
    @State private var memoryNoteDismissed = false
    @State private var log: [String] = []
    @State private var started = Date()
    @State private var thermalState = ProcessInfo.processInfo.thermalState
    @State private var bootSound = true
    @State private var bootRAM: UInt64 = 0 /* what the Mac was started with, which a save is for */
    @State private var bootCPUs = 0
    @State private var pausing = false
    @State private var pauseWanted = false /* the Home Screen's Pause Mac, until Henge is in the foreground */
    @State private var pauseError: String?
    @AppStorage("henge.cpus") private var cpus = 4
    @AppStorage("henge.matchScreenColors") private var matchScreenColors = true
    @AppStorage("henge.display.brightness") private var screenBrightness = 1.0
    @AppStorage("henge.cursor.scale") private var cursorScale = Device.isPad ? 1 : 3
    @AppStorage("henge.cursor.sharp") private var sharpCursor = true
    @AppStorage(HardwareMouse.scrollSpeedKey) private var scrollSpeed = 0.3

    @State private var typing = false
    @State private var pasteRevision = 0
    @State private var textTask: Task<Void, Never>?
    @State private var pasteIssue: String?
    @State private var zoomed = false
    @State private var showDetails = false
    @State private var controlsHidden = false
    @State private var showRevealHint = false
    @AppStorage("henge.controls.hintsShown") private var revealHintsShown = 0
    @AppStorage(VolumeClicks.inputModeKey) private var inputMode = VolumeClicks.InputMode.touchscreen
    @AppStorage(VolumeClicks.modeKey) private var volumeMode = VolumeClicks.Mode.delayHold
    /// Once per install: macOS's moving wallpapers and aerial screen saver are video, decoded by the emulated
    /// CPUs (a phone ran about 30% faster with a still one).
    @AppStorage("henge.tips.stillWallpaperShown") private var stillWallpaperTipShown = false
    @State private var showWallpaperTip = false
    @State private var confirmStop = false
    @State private var shutDownAsked: Date? /* Shut Down: macOS was asked to shut down, and the session waits for it */
    @State private var shutDownByHelper = false /* asked through Henge Helper, else with the power button */
    @State private var shutDownSlow = false /* still running a while later */
    @State private var zoomCentre = CGPoint(x: 0.5, y: 0.5) // where the zoomed view is, 0...1 of the Mac's screen
    @State private var map: UIImage?
    @State private var helperRunning = false
    @State private var helperVersion: String?
    @State private var sharedFolders: [SharedFolders.Entry] = []
    @State private var pickingFolder = false
    @State private var folderMessage: String?
    @AppStorage(Sharing.sendCopiesKey) private var sendCopies = true
    @AppStorage(Sharing.autoHideKey) private var autoHideControls = false
    @State private var shown = CGSize(width: 0.5, height: 0.5) // how much of the Mac's screen the zoomed view shows
    @State private var macDisplayOff = false // the Mac turned its display off: black here, as a sleeping display is
    @State private var guestAsleep = false /* the guest suspended itself: black, and let the screen lock */
    @State private var recovery = GuestSleep.Recovery.none
    @AppStorage("henge.guestSleep") private var guestSleep = true
    @AppStorage(GuestSleep.batteryKey) private var batteryMinutes = GuestSleep.defaultMinutes
    @AppStorage(GuestSleep.pluggedKey) private var pluggedMinutes = 0
    @AppStorage(EngineTuning.boostKey) private var shorterBoosts = false
    @AppStorage(GuestSleep.lockKey) private var displayLock = Device.isPad ? GuestSleep.DisplayLock.battery : .never
    @AppStorage("henge.guestSleep.lockHintShown") private var lockHintShown = false
    @State private var showLockHint = false
    @State private var autoSleep = GuestSleep()
    @Environment(\.scenePhase) private var scenePhase


    var body: some View {
        GeometryReader { geo in
            let insets = geo.safeAreaInsets
            let full = CGSize(width: geo.size.width + insets.leading + insets.trailing,
                              height: geo.size.height + insets.top + insets.bottom)
            let landscape = full.width > full.height
            let layout = Layout(full: full, insets: insets, landscape: landscape, zoomed: zoomed, typing: typing, centre: zoomCentre, aspect: mac.aspect)
            ZStack(alignment: .topLeading) {
                (landscape || zoomed ? Color.black : Desk.page)
                // One view in every layout: it holds the layer the engine draws into.
                BootDisplay(display: display, role: .device)
                    .opacity(display.isExternal ? 0 : 1)
                    .overlay {
                        // Its last picture would stay, looking stuck; a touch, the pointer or a key wakes it.
                        if (macDisplayOff || guestAsleep) && !display.isExternal && state == 1 {
                            Color.black.allowsHitTesting(false).transition(.opacity)
                        }
                    }
                    .animation(.easeInOut(duration: 0.4), value: macDisplayOff)
                    .animation(.easeInOut(duration: 0.3), value: guestAsleep)
                    .overlay {
                        if display.isExternal && state != 2 {
                            VStack(spacing: 8) {
                                Image(systemName: "display").font(.largeTitle)
                                Text("Mac on external display").font(.headline)
                                Text("Use the trackpad, keyboard or a connected mouse.")
                                    .font(.subheadline)
                            }
                            .foregroundStyle(.white)
                            .multilineTextAlignment(.center)
                            .padding()
                            .accessibilityElement(children: .combine)
                        }
                    }
                    .frame(width: layout.screen.width, height: layout.screen.height)
                    .clipShape(RoundedRectangle(cornerRadius: layout.fillsPhone ? 0 : 15, style: .continuous))
                    .overlay {
                        if !layout.fillsPhone {
                            RoundedRectangle(cornerRadius: 15, style: .continuous).stroke(Color.white.opacity(0.16), lineWidth: 0.5)
                        }
                    }
                    .position(x: layout.screen.midX, y: layout.screen.midY)
                if (state == 1 || state == 4) && !resumeBlocked {
                    Trackpad()
                        .frame(width: layout.touch.width, height: layout.touch.height)
                        .position(x: layout.touch.midX, y: layout.touch.midY)
                    if inputMode == .volumeButtons && volumeMode == .intercept {
                        // The capture interaction must live in the SwiftUI hierarchy to receive
                        // the volume-button events; it passes touches through to the trackpad.
                        CaptureInteractionView()
                            .frame(maxWidth: .infinity, maxHeight: .infinity)
                            .allowsHitTesting(false)
                    }
                    if !layout.fillsPhone {
                        uprightControls(layout)
                    } else {
                        floatingControls(layout)
                    }
                    if showRevealHint {
                        Label("Tap with four fingers to show the controls", systemImage: "hand.tap")
                            .font(.system(size: 15, weight: .medium))
                            .foregroundStyle(.white)
                            .padding(.horizontal, 18).padding(.vertical, 12)
                            .deskGlass(in: Capsule())
                            .position(x: full.width / 2, y: insets.top + 40)
                            .transition(.opacity)
                            .allowsHitTesting(false)
                    }
                    if showWallpaperTip && !showRevealHint {
                        Label("For more speed, give this Mac a still wallpaper and set its screen saver to Never in System Settings.", systemImage: "speedometer")
                            .font(.system(size: 15, weight: .medium))
                            .foregroundStyle(.white)
                            .multilineTextAlignment(.leading)
                            .frame(maxWidth: min(full.width - 40, 520))
                            .padding(.horizontal, 18).padding(.vertical, 12)
                            .deskGlass(in: RoundedRectangle(cornerRadius: 22, style: .continuous))
                            .position(x: full.width / 2, y: insets.top + 56)
                            .transition(.opacity)
                            .allowsHitTesting(false)
                    }
                }
                if shutDownAsked != nil && state == 1 && !pausing { shutDownBanner(full, insets) }
                if let sleepMessage, state == 1 && !pausing && shutDownAsked == nil && !showRevealHint {
                    Label(sleepMessage, systemImage: "moon.zzz")
                        .font(.subheadline.weight(.medium))
                        .foregroundStyle(.white)
                        .padding(.horizontal, 18).padding(.vertical, 12)
                        .deskGlass(in: RoundedRectangle(cornerRadius: 22, style: .continuous))
                        .frame(maxWidth: min(full.width - 40, 480))
                        .position(x: full.width / 2, y: insets.top + 52)
                        .allowsHitTesting(false)
                }
                if state == 2 && !pausing && error == nil {
                    StoppedMacView(outcome: henge_vm_exit_outcome(), reason: String(cString: henge_vm_exit_reason()),
                                   start: { bootAttempt += 1 }, close: close)
                        .frame(width: min(layout.touch.width - 32, 360))
                        .position(x: layout.touch.midX, y: layout.fillsPhone ? layout.touch.midY : layout.pad.midY)
                }
                if let error { errorCard(error, layout) }
                if pausing { pausingCard(full) }
                if resumeBlocked && !pausing && !returning && state == 4 {
                    SessionRecoveryView(name: mac.name, retry: returnToSession, save: pauseTapped)
                        .frame(width: full.width, height: full.height)
                }
                if launch != nil || (returning && !pausing && error == nil) {
                    SessionLoadingView(name: mac.name, start: launch)
                        .frame(width: full.width, height: full.height)
                }
                KeyboardCatcher(active: $typing).frame(width: 0, height: 0)
            }
            .frame(width: full.width, height: full.height)
            .ignoresSafeArea()
            .animation(.easeInOut(duration: 0.25), value: zoomed)
            .animation(.easeInOut(duration: 0.25), value: typing)
            .animation(.easeInOut(duration: 0.25), value: controlsHidden)
            .animation(.easeInOut(duration: 0.25), value: showRevealHint)
            .animation(.easeInOut(duration: 0.25), value: showWallpaperTip)
            .animation(.easeInOut(duration: 0.2), value: pausing)
            .animation(.easeInOut(duration: 0.25), value: shutDownAsked)
            .onReceive(NotificationCenter.default.publisher(for: Trackpad.revealTap)) { _ in
                controlsHidden = false
                showRevealHint = false
            }
            .onReceive(NotificationCenter.default.publisher(for: Sharing.controlsRequest)) { note in
                if note.userInfo?["hidden"] as? Bool ?? false {
                    if !controlsHidden { hideControls() }
                } else {
                    controlsHidden = false
                    showRevealHint = false
                }
            }
            .onReceive(NotificationCenter.default.publisher(for: Sharing.macDisplayChanged)) { note in
                macDisplayOff = note.userInfo?["off"] as? Bool ?? false
                if !macDisplayOff && activeScene { showLockHint = false }
            }
            .onChange(of: controlsHidden) { Sharing.controlsHidden = controlsHidden }
            .onChange(of: autoHideControls) { _, on in
                if on && Sharing.helperVersion != nil && !controlsHidden { hideControls() }
            }
            .onContinuousHover(coordinateSpace: .local) { phase in
                if case .active(let p) = phase { AbsolutePointer.move(to: p) }
            }
            .onAppear {
                shown = layout.shown
                AbsolutePointer.screen = display.isExternal ? nil : layout.screen
            }
            .onChange(of: layout.shown) { shown = layout.shown }
            .onChange(of: layout.screen) { AbsolutePointer.screen = display.isExternal ? nil : layout.screen }
            .onChange(of: full) { PointerLock.set(!pointerNeeded) }
            .onChange(of: display.isExternal) { _, external in
                AbsolutePointer.screen = external ? nil : layout.screen
                if activeScene { resetAutoSleep() }
            }
            .onDisappear { AbsolutePointer.screen = nil }
        }
        .statusBarHidden(zoomed || Device.isPad)
        .persistentSystemOverlays(.hidden)
        .sheet(isPresented: $showDetails) {
            details.onAppear {
                SharedFolders.shareAll()
                refreshDetails()
            }
        }
        .confirmationDialog("Shut down \(mac.name)?", isPresented: $confirmStop, titleVisibility: .visible) {
            Button("Pause Instead") { pauseTapped() }
            Button("Shut Down", role: .destructive) { shutDown() }
        } message: {
            Text("macOS shuts down as from its Apple menu: apps with unsaved changes ask first. Pausing saves the Mac as it is, to pick up where you left off.")
        }
        .alert("\(mac.name) could not be paused", isPresented: Binding(get: { pauseError != nil }, set: { if !$0 { pauseError = nil } })) {
            Button("OK", role: .cancel) {}
        } message: {
            Text(pauseError ?? "")
        }
        .alert("Couldn’t Paste", isPresented: Binding(get: { pasteIssue != nil }, set: { if !$0 { pasteIssue = nil } })) {
            Button("OK", role: .cancel) {}
        } message: {
            Text(pasteIssue ?? "")
        }
        .onReceive(NotificationCenter.default.publisher(for: UIPasteboard.changedNotification)) { _ in
            if activeScene { pasteRevision &+= 1 }
        }
        .onReceive(NotificationCenter.default.publisher(for: QuickActions.pauseRequested)) { _ in
            cancelText()
            pauseWanted = true
            Task { await pauseOnceInForeground() }
        }
        .task(id: followsPointer) {
            if followsPointer { await followPointer() }
        }
        .onChange(of: pointerNeeded) { PointerLock.set(!pointerNeeded) }
        .onChange(of: shorterBoosts) { updateBoosts() }
        .onReceive(NotificationCenter.default.publisher(for: UIDevice.batteryStateDidChangeNotification)) { _ in
            updateBoosts()
            if state == 1 && UIApplication.shared.applicationState == .active { resetAutoSleep() }
        }
        .onChange(of: scenePhase) { _, phase in
            activeScene = phase == .active
            if bootRAM > 0 { henge_vm_allow_wake(activeScene ? 1 : 0) }
            returning = false
            guard phase != .active else {
                pasteRevision &+= 1
                if state == 1 || state == 4 { resetAutoSleep() }
                display.refresh()
                BackgroundWork.shared.cameBack() /* it worked on in the background: it runs on here */
                returnToSession()
                /* iPadOS asks again for the lock only when told to: back from the background, the Mac's pointer followed
                   the iPad's for the rest of a session (25 minutes on 2026-11-29). Ask now and once the window has
                   settled, since it can still be on its way back to full screen. */
                HardwareMouse.shared.refresh()
                PointerLock.set(!pointerNeeded)
                DispatchQueue.main.asyncAfter(deadline: .now() + 1) {
                    guard UIApplication.shared.applicationState == .active else { return }
                    PointerLock.set(!pointerNeeded)
                }
                return
            }
            // Preserve the decision through inactive → background, including an early Auto-Lock.
            cancelText()
            Sharing.cancelSleepCheck()
            StickyKeys.shared.releaseAll()
            HardwareKeys.releaseAll()
            HardwareMouse.shared.releaseButtons()
            VolumeClicks.shared.releaseButtons()
            guard bootRAM > 0 else { return } // A load waits for the foreground before starting.
            if henge_vm_sleeping() != 0 {
                BackgroundWork.shared.stop()
                InstantResume.finishSleepSaveInBackground()
                return
            }
            guard !pausing, !pauseWanted else { return }
            let (mac, ram, cpus, sound) = (mac, bootRAM, bootCPUs, bootSound)
            let working = BackgroundWork.shared.leaving {
                InstantResume.suspend(mac, ramMB: ram, cpus: cpus, sound: sound, autoSleep: true)
            }
            guard !working else { return }
            if phase == .inactive { InstantResume.pause() }
            if phase == .background {
                InstantResume.suspend(mac, ramMB: ram, cpus: cpus, sound: sound, autoSleep: autoSleep.saveOnExit)
            }
        }
        .onChange(of: showDetails) { _, showing in
            if showing { cancelText(); HardwareKeys.releaseAll(); StickyKeys.shared.releaseAll() }
        }
        .onChange(of: confirmStop) { _, showing in
            if showing { cancelText(); HardwareKeys.releaseAll(); StickyKeys.shared.releaseAll() }
        }
        .onAppear {
            activeScene = scenePhase == .active
            UIDevice.current.isBatteryMonitoringEnabled = true
            resetAutoSleep()
            HardwareMouse.shared.start()
            VolumeClicks.shared.start()
        }
        .onDisappear {
            activeScene = false
            cancelText()
            launch?.cancel()
            Sharing.cancelSleepCheck()
            UIApplication.shared.isIdleTimerDisabled = false
            BackgroundWork.shared.sessionClosed()
            Sharing.shutDownRequest = nil
            QuickActions.clear()
            StickyKeys.shared.releaseAll()
            HardwareKeys.releaseAll()
            HardwareMouse.shared.stop()
            VolumeClicks.shared.stop()
        }
        .modifier(ExternalMacDisplayModifier(presentation: MacPresentation(display: display, aspect: mac.aspect)))
        .task(id: bootAttempt) { await run() }
        .task { await Sharing.bridge() }
    }

    /// When there is something of the app's to point at, iPadOS gets its own pointer back.
    private var pointerNeeded: Bool { state != 1 || showDetails || confirmStop || error != nil || pausing || resumeBlocked || pauseError != nil || pasteIssue != nil }

    private var sleepMessage: String? {
        if guestAsleep {
            switch recovery {
            case .saving: return "Saving the sleeping Mac…"
            case .failed: return "Couldn't save this Mac. It’s only in memory. Wake it and save your work before leaving Henge."
            default: return nil
            }
        }
        if showLockHint && macDisplayOff && autoSleep.displayCleared {
            return "Your \(Device.name) can now lock. Tap or press a key to wake the Mac."
        }
        switch autoSleep.blocker {
        case .system: return "The Mac is busy. An app is keeping it awake."
        case .display: return "The Mac is busy. An app is keeping the display on."
        case .unknown: return "Auto-sleep is waiting for Henge Helper. Check its status in Details."
        default: return nil
        }
    }

    private func resetAutoSleep() {
        Sharing.cancelSleepCheck()
        autoSleep = GuestSleep()
        showLockHint = false
        updateIdleTimer()
    }

    private var powerSource: GuestSleep.Power {
        switch UIDevice.current.batteryState {
        case .unplugged: .battery
        case .charging, .full: .plugged
        default: .unknown
        }
    }

    private func updateBoosts() {
        guard Device.isPad, bootRAM > 0 else { return }
        henge_vm_shorter_boosts(shorterBoosts && powerSource == .battery ? 1 : 0)
    }

    private func updateIdleTimer() {
        let power = powerSource
        let lockAsleep = displayLock.enabled(on: power) || (power == .battery && guestSleep)
            || (power == .plugged && pluggedMinutes > 0)
        let keepAwake = display.isExternal || BackgroundWork.shared.active ||
            autoSleep.keepScreenAwake(asleep: guestAsleep, recovery: recovery, lockDuringSleep: lockAsleep)
        if UIApplication.shared.isIdleTimerDisabled != keepAwake { UIApplication.shared.isIdleTimerDisabled = keepAwake }
    }

    private func displaySleep(_ power: GuestSleep.Power) -> GuestSleep.Display {
        guard macDisplayOff, displayLock.enabled(on: power), !display.isExternal else { return .on }
        if Sharing.helperVersion != nil { return .checkHelper }
        guard Sharing.quiet, henge_vm_sound_running() == 0 else { return .on }
        return .quietWithoutHelper
    }

    /// Runs on the session's existing one-second tick. A sleeping guest owns its own wake path.
    private func updateAutoSleep() {
        guard activeScene, UIApplication.shared.applicationState == .active else { return }
        guard !pointerNeeded, !pauseWanted, shutDownAsked == nil, !BackgroundWork.shared.active, !display.isExternal else {
            resetAutoSleep()
            return
        }
        let power = powerSource
        let panel = displaySleep(power)
        let before = autoSleep.blocker, allowed = autoSleep.allowLock
        let answer = autoSleep.checking ? GuestSleep.Answer(rawValue: henge_share_sleep_answer()) ?? .unknown : .waiting
        let action = autoSleep.update(now: ProcessInfo.processInfo.systemUptime, input: henge_vm_input_serial(), power: power,
                                      batteryMinutes: guestSleep ? batteryMinutes : 0, pluggedMinutes: pluggedMinutes,
                                      answer: answer, display: panel)
        if !autoSleep.checking { Sharing.cancelSleepCheck() }
        if before != autoSleep.blocker, let sleepMessage { HengeLog.log("sleep", sleepMessage) }
        if !allowed && autoSleep.allowLock {
            HengeLog.log("sleep", "allowing Auto-Lock on \(power), display \(panel)")
            if autoSleep.displayCleared && !lockHintShown {
                showLockHint = true
                lockHintShown = true
            }
        }
        updateIdleTimer()
        switch action {
        case .checkDisplay:
            Sharing.checkSleep(allowSleep: false)
        case .askToSleep, .checkBeforeSave:
            HengeLog.log("sleep", action == .askToSleep ? "idle on \(power), checking before sleep" : "still awake, checking before Pause")
            Sharing.checkSleep(allowSleep: action == .askToSleep)
        case .save:
            HengeLog.log("sleep", "still awake without an assertion, pausing and saving")
            pauseTapped()
        case .none: break
        }
    }

    // MARK: Layout

    /// Where everything goes, in points from the device's top left corner.
    private struct Layout {
        let screen: CGRect
        let touch: CGRect     // what is a trackpad besides the pad itself
        let fillsPhone: Bool
        let toolsY: CGFloat
        let pad: CGRect
        let insets: EdgeInsets
        var barY: CGFloat?    // where the controls go in the space beside the screen, if it has room for them

        var shown: CGSize {
            CGSize(width: min(touch.width / max(screen.width, 1), 1), height: min(touch.height / max(screen.height, 1), 1))
        }

        init(full: CGSize, insets: EdgeInsets, landscape: Bool, zoomed: Bool, typing: Bool, centre: CGPoint, aspect: CGFloat) {
            self.insets = insets
            let big = full.height >= 600 // an iPad on its side, or a window on one
            if zoomed {
                // Upright, as tall as the device. On its side, bigger than it fits: a big screen needs less.
                let height = landscape ? full.height * (big ? 1.5 : 2) : max(full.height - insets.bottom, full.width / aspect)
                let width = height * aspect
                let x = min(0, max(full.width - width, full.width / 2 - centre.x * width))
                let y = min(0, max(full.height - height, full.height / 2 - centre.y * height))
                screen = CGRect(x: x, y: y, width: width, height: height)
                touch = CGRect(origin: .zero, size: full)
                fillsPhone = true
                toolsY = 0
                pad = .zero
            } else if landscape, big {
                // Room to keep the controls off the Mac's menu bar, and the Mac above the on-screen keyboard.
                let bar: CGFloat = 62
                let room = typing ? full.height - insets.bottom - insets.top - bar - 8 : full.height
                // An iPad keeps clear of its side insets; a big iPhone (iPhone Duo) fills edge to edge.
                let side = Device.isPad ? 2 * max(insets.leading, insets.trailing) : 0
                let height = max(min(room, (full.width - side) / aspect), 200)
                let width = height * aspect
                let y = typing ? insets.top + bar : (full.height - height) / 2
                screen = CGRect(x: (full.width - width) / 2, y: y, width: width, height: height)
                touch = CGRect(origin: .zero, size: full)
                fillsPhone = true
                toolsY = 0
                pad = .zero
                if y - insets.top >= 54 { barY = insets.top + (y - insets.top) / 2 }
            } else if landscape {
                // Edge to edge. Phones wider than the Mac fill the height with room to spare beside the
                // Dynamic Island; a squarer phone (iPhone Duo) fills all of it, island and corners included.
                let height = min(full.height, full.width / aspect)
                let width = height * aspect
                screen = CGRect(x: (full.width - width) / 2, y: (full.height - height) / 2, width: width, height: height)
                touch = CGRect(origin: .zero, size: full)
                fillsPhone = true
                toolsY = 0
                pad = .zero
            } else {
                let width = full.width - 16
                let height = width / aspect
                screen = CGRect(x: 8, y: insets.top + 6, width: width, height: height)
                touch = screen
                fillsPhone = false
                toolsY = screen.maxY + 10
                let top = typing ? screen.maxY + 8 : toolsY + 54 + 10
                let bottom = full.height - insets.bottom - (typing ? 8 : 0)
                pad = CGRect(x: 8, y: top, width: width, height: max(bottom - top, 60))
            }
        }
    }

    // MARK: Upright

    @ViewBuilder private func uprightControls(_ layout: Layout) -> some View {
        if !typing && !controlsHidden {
            HStack {
                tool("eye.slash", "Hide controls") { hideControls() }
                Spacer()
                tool("keyboard", "Keyboard") { typing = true }
                Spacer()
                pasteTool
                Spacer()
                tool("plus.magnifyingglass", "Zoom in") { zoomed = true }
                Spacer()
                tool("info.circle", "Details") { showDetails = true }
                Spacer()
                tool("pause.fill", "Pause") { pauseTapped() }
                Spacer()
                tool("power", "Shut down", tint: Desk.bad) { stopTapped() }
            }
            .padding(.horizontal, 22)
            .frame(width: layout.pad.width, height: 54)
            .background(Desk.card, in: Capsule())
            .overlay(Capsule().stroke(Desk.hairline, lineWidth: 0.5))
            .position(x: layout.pad.midX, y: layout.toolsY + 27)
            .transition(.opacity)
        }
        trackpadPanel(layout)
    }

    private func trackpadPanel(_ layout: Layout) -> some View {
        let compact = layout.pad.height < 260
        return VStack(spacing: 0) {
            ZStack {
                Trackpad()
                if compact {
                    Text("Trackpad").font(.system(size: 14)).foregroundStyle(Desk.faint).allowsHitTesting(false)
                } else {
                    VStack(spacing: 6) {
                        hint("Drag", "to move")
                        hint("Tap", "to click")
                        hint("Hold, then drag", "to grab")
                        hint("Two fingers", "to scroll")
                    }
                    .allowsHitTesting(false)
                }
            }
            Rectangle().fill(Desk.hairline).frame(height: 0.5)
            HStack(spacing: 0) {
                MouseButton(title: "Click", button: 0)
                Rectangle().fill(Desk.hairline).frame(width: 0.5)
                MouseButton(title: "Right-click", button: 1)
            }
            .frame(height: compact ? 50 : 70)
        }
        .background(Desk.card)
        .clipShape(RoundedRectangle(cornerRadius: 30, style: .continuous))
        .overlay(RoundedRectangle(cornerRadius: 30, style: .continuous).stroke(Desk.hairline, lineWidth: 0.5))
        .frame(width: layout.pad.width, height: layout.pad.height)
        .position(x: layout.pad.midX, y: layout.pad.midY)
    }

    private func hint(_ strong: String, _ rest: String) -> some View {
        (Text(strong).foregroundColor(Desk.dim).fontWeight(.semibold) + Text(" \(rest)").foregroundColor(Desk.faint))
            .font(.system(size: 15))
    }

    /// The system's paste button: iOS asks no permission for it, as it would if the app read the clipboard itself.
    @ViewBuilder private var pasteTool: some View {
        if textTask != nil {
            tool("stop.circle.fill", "Stop sending text", tint: .orange, action: cancelText)
        } else {
            PasteButton(payloadType: String.self) { texts in
                guard activeScene, !pointerNeeded, let text = texts.first else { return }
                resetAutoSleep()
                cancelText()
                let target = Keys.TextTarget()
                textTask = Task {
                    let issue = await Sharing.paste(text, into: target)
                    guard !Task.isCancelled else { return }
                    pasteIssue = issue
                    textTask = nil
                }
            }
            // UIKit can keep the old availability across a round trip through another app.
            // Recreate only the system control, without reading clipboard contents.
            .id(pasteRevision)
            .labelStyle(.iconOnly)
            .buttonBorderShape(.circle)
            .tint(Desk.raised)
            .frame(width: 44, height: 44)
        }
    }

    /// Hides the session's controls; four fingers on the screen bring them back. The first few times say so.
    private func hideControls() {
        controlsHidden = true
        typing = false
        guard revealHintsShown < 3 else { return }
        revealHintsShown += 1
        showRevealHint = true
        DispatchQueue.main.asyncAfter(deadline: .now() + 3) { showRevealHint = false }
    }

    private func tool(_ symbol: String, _ label: String, tint: Color = Desk.text, action: @escaping () -> Void) -> some View {
        Button(action: { resetAutoSleep(); action() }) {
            Image(systemName: symbol)
                .font(.system(size: 19, weight: .medium))
                .foregroundStyle(tint)
                .frame(width: 44, height: 44)
                .contentShape(Rectangle())
        }
        .accessibilityLabel(label)
    }

    // MARK: Filling the phone

    @ViewBuilder private func floatingControls(_ layout: Layout) -> some View {
        let landscape = layout.touch.width > layout.touch.height
        let top = layout.insets.top + (landscape ? 8 : 6)
        let pill = HStack(spacing: layout.touch.width < 440 ? 0 : 4) {
            tool("eye.slash", "Hide controls", tint: .white) { hideControls() }
            tool("keyboard", "Keyboard", tint: .white) { typing.toggle() }
            pasteTool
            tool(zoomed ? "minus.magnifyingglass" : "plus.magnifyingglass", zoomed ? "Zoom out" : "Zoom in", tint: zoomed ? Desk.accentLight : .white) { zoomed.toggle() }
            tool("info.circle", "Details", tint: .white) { showDetails = true }
            Rectangle().fill(Color.white.opacity(0.3)).frame(width: 1, height: 22).padding(.horizontal, 4)
            tool("pause.fill", "Pause", tint: .white) { pauseTapped() }
            tool("power", "Shut down", tint: Desk.bad) { stopTapped() }
        }
        .padding(.horizontal, 8)
        .frame(height: 50)
        .deskGlass(in: Capsule())
        if controlsHidden {
            EmptyView()
        } else if let barY = layout.barY {
            pill.position(x: layout.touch.midX, y: barY)
        } else if landscape || typing {
            pill.position(x: layout.touch.midX, y: top + 25)
        } else {
            pill.position(x: layout.touch.midX, y: layout.touch.height - layout.insets.bottom - 34)
        }
        if followsPointer { zoomMap(layout) }
    }

    /// The whole screen, small, with where the zoomed view is on it.
    private func zoomMap(_ layout: Layout) -> some View {
        let width: CGFloat = 112, height = width / mac.aspect
        let viewW = min(layout.touch.width / layout.screen.width, 1) * width
        let viewH = min(layout.touch.height / layout.screen.height, 1) * height
        let left = (-layout.screen.minX / layout.screen.width) * width
        let top = (-layout.screen.minY / layout.screen.height) * height
        return ZStack(alignment: .topLeading) {
            Color.black
            if let map { Image(uiImage: map).resizable() }
            RoundedRectangle(cornerRadius: 3).stroke(Color.white, lineWidth: 1.5)
                .frame(width: viewW, height: viewH)
                .offset(x: left, y: top)
        }
        .frame(width: width, height: height)
        .clipShape(RoundedRectangle(cornerRadius: 9, style: .continuous))
        .padding(3)
        .deskGlass(in: RoundedRectangle(cornerRadius: 12, style: .continuous))
        .position(x: layout.touch.width - width / 2 - 15, y: layout.insets.top + height / 2 + 20)
        .allowsHitTesting(false)
    }

    // Neither the 30 Hz pointer poll nor the thumbnail belongs on a sleeping
    // Mac. Let SwiftUI restart both after waking or a failed Pause.
    private var followsPointer: Bool {
        zoomed && activeScene && !display.isExternal && !guestAsleep && !macDisplayOff &&
            !pointerNeeded && !returning
    }

    /// Keeps the pointer in view when it nears the edge of a zoomed screen.
    private func followPointer() async {
        var tick = 0, lastPoint = CGPoint(x: -1, y: -1)
        var lastFrame: UInt64?
        let height = Int(224 / mac.aspect)
        let generation = henge_vm_generation()
        while !Task.isCancelled {
            var x: Int32 = 0, y: Int32 = 0
            if henge_vm_pointer(&x, &y) == 0 {
                moveZoom(toward: CGPoint(x: CGFloat(x) / CGFloat(mac.screen.width), y: CGFloat(y) / CGFloat(mac.screen.height)))
            }
            if tick % 60 == 0 {
                let frame = henge_vm_gpu_frames()
                let point = CGPoint(x: CGFloat(x), y: CGFloat(y))
                if lastFrame != frame || lastPoint != point {
                    let image = await Task.detached(priority: .utility) { MacPreview.capture(width: 224, height: height) }.value
                    guard !Task.isCancelled, henge_vm_generation() == generation else { return }
                    if let image {
                        map = UIImage(cgImage: image)
                        lastFrame = frame
                        lastPoint = point
                    }
                }
            }
            tick += 1
            try? await Task.sleep(nanoseconds: 33_000_000)
        }
    }

    private func moveZoom(toward p: CGPoint) {
        // How much of the screen the view shows, and a margin inside that.
        let shownX = shown.width, shownY = shown.height
        let reachX = shownX * 0.3, reachY = shownY * 0.3
        var c = zoomCentre
        if p.x < c.x - reachX { c.x = p.x + reachX } else if p.x > c.x + reachX { c.x = p.x - reachX }
        if p.y < c.y - reachY { c.y = p.y + reachY } else if p.y > c.y + reachY { c.y = p.y - reachY }
        c.x = min(max(c.x, shownX / 2), 1 - shownX / 2)
        c.y = min(max(c.y, shownY / 2), 1 - shownY / 2)
        guard c != zoomCentre else { return }
        withAnimation(.linear(duration: 0.08)) { zoomCentre = c }
    }

    // MARK: Status

    private func errorCard(_ text: String, _ layout: Layout) -> some View {
        let hasSave = SavedSession.hasSave(for: mac)
        return VStack(alignment: .leading, spacing: 10) {
            Text("This Mac could not start").font(.system(size: 17, weight: .semibold))
            Text(text).font(.system(size: 14)).foregroundStyle(Desk.dim)
            if hasSave { Text("Henge kept your saved session.").font(.footnote) }
            HStack(spacing: 20) {
                Button("Retry") { bootAttempt += 1 }
                Button("Back to Macs", action: close)
            }
            .font(.subheadline.weight(.semibold))
            .foregroundStyle(Desk.accentLight)
            if hasSave { StartFreshButton(mac: mac) { bootAttempt += 1 } }
        }
        .padding(18)
        .frame(width: min(layout.touch.width, 390) - 32, alignment: .leading)
        .background(Desk.raised, in: RoundedRectangle(cornerRadius: 22, style: .continuous))
        .position(x: (layout.fillsPhone ? layout.touch.midX : layout.pad.midX), y: layout.fillsPhone ? layout.touch.midY : layout.pad.midY)
    }

    private var phase: String {
        switch state {
        case 0: return error == nil ? "Starting…" : "Not started"
        case 1 where guestAsleep: return "Mac asleep"
        case 1: return userCode ? "macOS is running" : "Booting"
        case 3: return "Finishing shutdown…"
        case 4: return "Paused"
        default: return "Stopped (\(String(cString: henge_vm_exit_reason())))"
        }
    }

    private func refreshDetails() {
        cpusOn = henge_vm_cpus_on()
        if let source = henge_vm_last_wake() {
            switch String(cString: source) {
            case "input": wakeReason = "Keyboard or pointer"
            case "RTC alarm": wakeReason = "Mac clock alarm"
            case "HV_SLEEP_TIMEOUT": wakeReason = "Test timer"
            case "sleep recovery": wakeReason = "Reopened sleeping Mac"
            default: wakeReason = nil
            }
        } else { wakeReason = nil }
        framesOut = henge_vm_net_frames(1)
        framesIn = henge_vm_net_frames(0)
        var sample = SessionMemory()
        sample.windows = henge_vm_scroll_memory(&sample.waitMS, &sample.readMB, &sample.decompressedMB)
        sample.guestPressure = henge_share_guest_memory(&sample.guestSwapMB)
        if sample != memory { memory = sample }
        helperRunning = Sharing.helperRunning
        helperVersion = Sharing.helperVersion
        sharedFolders = SharedFolders.entries
        log = HengeLog.recentLines(30)
    }

    @ViewBuilder private var memoryNote: some View {
        if Device.isPad && memory.repeated && !memoryNoteDismissed {
            Section("Scrolling and Memory") {
                Text("Henge recorded \(memory.windows) recent pauses while scrolling and recovering memory. The longest wait for a frame was \(memory.waitMS) ms.")
                LabeledContent("Henge read from swap", value: "\(memory.readMB) MB")
                LabeledContent("Henge decompressed", value: "\(memory.decompressedMB) MB")
                if let gb = memory.suggestion(runningMB: bootRAM, suggestedGB: Device.suggestedRAMGB) {
                    Text("To compare, shut down macOS, set Memory to \(gb) GB in this Mac’s settings and repeat the same work. Keep the current setting if the Mac slows down.")
                } else if memory.guestPressure == 0 {
                    Text("Check Memory Pressure in the Mac’s Activity Monitor before changing RAM. Henge Helper can show the Mac’s current pressure here.")
                } else if memory.guestPressure != 1 || memory.guestSwapMB >= 256 {
                    Text("macOS is also under memory pressure or using swap. Try closing unused apps before reducing the Mac’s RAM.")
                }
                Button("Dismiss for This Session") { memoryNoteDismissed = true }
            }
        }
    }

    private var details: some View {
        NavigationStack {
            List {
                Section(phase) {
                    LabeledContent("CPUs on", value: "\(cpusOn) of \(bootCPUs > 0 ? bootCPUs : cpus)")
                    LabeledContent("Temperature", value: Self.thermalLabel(thermalState))
                    if let wakeReason { LabeledContent("Last wake", value: wakeReason) }
                    if let summary = memory.guestSummary { LabeledContent("Mac memory pressure", value: summary) }
                    LabeledContent("Translated blocks", value: String(format: "%.1f M/s", blocksPerSecond / 1e6))
                    LabeledContent("Network frames", value: "\(framesOut) out, \(framesIn) in")
                    LabeledContent("Up", value: "\(Int(Date().timeIntervalSince(started))) s")
                }
                memoryNote
                if Device.isPad {
                    Section("Performance") { BatteryBoostControl() }
                }
                Section("Display") {
                    if refreshHz > 0 {
                        LabeledContent("Mac display", value: "\(mac.screen.width) × \(mac.screen.height) · \(refreshHz) Hz")
                    }
                    Toggle("Color matching", isOn: $matchScreenColors)
                    LabeledContent("Brightness", value: "\(Int(screenBrightness * 100))%")
                    Slider(value: $screenBrightness, in: 0.4...1)
                    Text("Brightness dims only the Mac's screen.")
                        .font(.footnote).foregroundStyle(.secondary)
                }
                Section("Pointer") {
                    Picker("Size", selection: $cursorScale) {
                        Text("1×").tag(1)
                        Text("2×").tag(2)
                        Text("3×").tag(3)
                    }
                    .pickerStyle(.segmented)
                    Toggle("Sharp edges", isOn: $sharpCursor)
                    if Device.isPad { HardwareScrollPicker() }
                    LabeledContent("Scroll speed", value: String(format: "%.1f×", scrollSpeed))
                    Slider(value: $scrollSpeed, in: 0.1...1.5)
                    Text("The Mac supplies a small pointer image. Enlarging it can look blurry; 1× is the sharpest on an iPad. Scroll speed changes apply immediately.")
                        .font(.footnote).foregroundStyle(.secondary)
                }
                Section("Shared Folders") {
                    LabeledContent("Shared", value: "Henge in Files")
                    ForEach(sharedFolders) { folder in
                        LabeledContent(folder.name, value: SharedFolders.isShared(folder.name) ? "" : "Not connected")
                    }
                    .onDelete { offsets in
                        for name in offsets.map({ sharedFolders[$0].name }) { SharedFolders.remove(name) }
                        sharedFolders = SharedFolders.entries
                    }
                    Button("Share a Folder from Files") { pickingFolder = true }
                    if let folderMessage {
                        Text(folderMessage)
                    }
                    Text("On the Mac, each one is a folder in My Shared Files (Finder, Locations), which is also the Henge folder in the Mac's home folder. If Finder already shows My Shared Files, click it again to see a new one. A folder on an SD card or a drive is there while it's connected; after plugging it back in, open Details again. Swipe left on one to stop sharing it.")
                        .font(.footnote).foregroundStyle(.secondary)
                }
                PhotoExportSection(macName: mac.name)
                Section("Henge Helper") {
                    LabeledContent("Menu bar helper", value: helperVersion != nil ? "On" : helperRunning ? "Clipboard only" : "Not set up")
                    if let helperVersion {
                        LabeledContent("Version", value: helperVersion)
                        if helperVersion != Sharing.bundledHelperVersion {
                            Text("The helper updates automatically. Auto-sleep needs the new version.")
                                .font(.footnote).foregroundStyle(.secondary)
                        }
                    }
                    if helperVersion == nil {
                        Button(helperRunning ? "Type the Update Command" : "Type the Set Up Command") {
                            typeDetailsCommand(Sharing.setUpCommand)
                        }
                    }
                    Text(helperVersion != nil
                         ? "Henge Helper is in the Mac's menu bar: this iPad's battery and temperature, clipboard sync, the shared folder (Files, Henge, Shared here; the Henge folder in the Mac's home folder), Lighter macOS, Quiet Mac (no automatic macOS downloads), removing downloaded updates and Pause Mac. It updates itself with Henge."
                         : (helperRunning ? "This Mac has the first, clipboard-only helper. " : "Once for each Mac. ")
                           + "Open Terminal on the Mac, tap this, then press Return: Henge Helper goes in the Mac's menu bar, with this iPad's battery and temperature, clipboard sync, the shared folder, Lighter macOS, Quiet Mac (no automatic macOS downloads), removing downloaded updates and Pause Mac. When macOS asks about Henge Helper and local networks, choose Allow. It types \(Sharing.setUpCommand) and needs the Mac's keyboard layout to be U.S.")
                        .font(.footnote).foregroundStyle(.secondary)
                    Toggle("Send iPad Copies to the Mac", isOn: $sendCopies)
                    Text("What you copy on this iPad goes to the Mac's clipboard too, as soon as you're back in Henge; what you copy on the Mac always comes here. iPadOS asks each time Henge reads what another app copied. To skip the question, set Paste from Other Apps to Allow in Settings, Apps, Henge.")
                        .font(.footnote).foregroundStyle(.secondary)
                    Toggle("Hide Controls While Henge Helper Runs", isOn: $autoHideControls)
                    Text("Henge's floating controls stay hidden while the Mac's menu bar has Henge Helper, which can show and hide them too. Four fingers on the screen bring them back.")
                        .font(.footnote).foregroundStyle(.secondary)
                    Button("Open Settings") {
                        if let url = URL(string: UIApplication.openSettingsURLString) { UIApplication.shared.open(url) }
                    }
                }
                Section("Lighter macOS") {
                    Button("Type the Lighter macOS Command") {
                        typeDetailsCommand(Sharing.lightenCommand)
                    }
                    Button("Type the Undo Command") {
                        typeDetailsCommand(Sharing.unlightenCommand)
                    }
                    Text("Less drawing for the emulated CPUs: window and Dock animations, desktop widgets, the screen saver and a moving wallpaper go. Open Terminal on the Mac, tap the button and press Return, then log out and back in. Also turn on Reduce Motion and Reduce Transparency in the Mac's System Settings, Accessibility. Undo puts it back, apart from the wallpaper. Needs the Mac's keyboard layout to be U.S.")
                        .font(.footnote).foregroundStyle(.secondary)
                }
                SequoiaAudioSection(typeCommand: typeDetailsCommand)
                Section("Log") {
                    VStack(alignment: .leading, spacing: 1) {
                        ForEach(Array(log.enumerated()), id: \.offset) { _, line in
                            Text(line).font(.system(size: 10, design: .monospaced)).foregroundStyle(.secondary)
                        }
                    }
                }
            }
            .navigationTitle("Details")
            .navigationBarTitleDisplayMode(.inline)
            .fileImporter(isPresented: $pickingFolder, allowedContentTypes: [.folder]) { result in
                switch result {
                case .success(let url): folderMessage = SharedFolders.add(url)
                case .failure(let error): folderMessage = error.localizedDescription
                }
                sharedFolders = SharedFolders.entries
            }
        }
    }

    private func cancelText() {
        textTask?.cancel()
        textTask = nil
    }

    // The sheet needs time to close before typing. The user presses Return in the guest.
    private func typeDetailsCommand(_ command: String) {
        cancelText()
        showDetails = false
        let target = Keys.TextTarget()
        textTask = Task {
            do { try await Task.sleep(for: .milliseconds(600)) } catch { return }
            await Keys.typeSlowly(command, into: target)
            if !Task.isCancelled { textTask = nil }
        }
    }

    // MARK: Running

    private static func thermalLabel(_ state: ProcessInfo.ThermalState) -> String {
        switch state {
        case .nominal: return "Normal"
        case .fair: return "Warm"
        case .serious: return "Hot — performance reduced"
        case .critical: return "Critical"
        @unknown default: return "Unknown"
        }
    }

    private func run() async {
        error = nil
        state = 0
        userCode = false
        cpusOn = 0
        refreshHz = 0
        wakeReason = nil
        blocksPerSecond = 0
        framesOut = 0
        framesIn = 0
        memory = SessionMemory()
        memoryNoteDismissed = false
        zoomed = false
        controlsHidden = false
        showRevealHint = false
        zoomCentre = CGPoint(x: 0.5, y: 0.5)
        map = nil
        showWallpaperTip = false
        bootRAM = 0
        pausing = false
        returning = false
        while henge_vm_state() == 3 && !Task.isCancelled {
            try? await Task.sleep(nanoseconds: 100_000_000)
        }
        guard !Task.isCancelled else { return }
        guestAsleep = false
        recovery = .none
        resetAutoSleep()
        HardwareMouse.shared.start()
        // An interrupted save can occupy several GB. Reclaim it before estimating available RAM.
        if henge_vm_can_start() != 0 { SavedSession.removePartialSave(for: mac) }
        let available = GuestMemory.prepare(mac)
        HengeLog.log("session", "available memory \(henge_available_memory() >> 20) MB")
        guard available >= 1024 else {
            UIApplication.shared.isIdleTimerDisabled = false
            error = "There is not room for this Mac's memory: it needs a few GB of free storage."
            return
        }
        JITBootstrap.releaseLingeringDebugger()
        Sharing.prepare()
        EngineTuning.apply()
        henge_vm_set_display(UInt32(mac.screen.width), UInt32(mac.screen.height))
        if mac.isRetina {
            henge_vm_set_display_mm(UInt32(Device.retinaMM.width), UInt32(Device.retinaMM.height))
        } else {
            henge_vm_set_display_mm(0, 0)
        }
        HengeLog.log("session", "screen \(mac.screen.width)x\(mac.screen.height) retina \(mac.isRetina)")
        // Every Mac reports a Mac identity, as upstream: the picker's model, and a serial, board serial and en0
        // address that are either saved in Mac settings or derived from the ECID by the engine (the same every boot).
        henge_vm_set_account_compat(AccountCompatibility.engineFlag)
        if mac.reportHostIdentity != true {
            henge_vm_set_hardware_identity(mac.resolvedChipName, mac.resolvedProductName, mac.resolvedModelID,
                                           mac.resolvedBoardID, mac.resolvedSerial, mac.resolvedMacAddress,
                                           mac.resolvedMLB)
            HengeLog.log("session", "Mac identity \(mac.resolvedProductName) (\(mac.resolvedModelID)), serial \(mac.resolvedSerial.isEmpty ? "from the ECID" : mac.resolvedSerial)")
        } else if mac.reportHostIdentity == true {
            let modelID = Device.snappedModelIdentifier(forOS: mac.osName)
            henge_vm_set_identity(Device.chipName, Device.marketingName,
                                  mac.reportHostModelID == true ? modelID : nil)
            HengeLog.log("session", "About This Mac reports \(Device.marketingName) (model \(modelID))")
        } else {
            henge_vm_set_identity(nil, nil, nil)
        }
        let resume: SavedSession?
        let ram: UInt64
        switch SavedSession.check(mac, availableMB: available) {
        case .blocked(let reason), .settingsMismatch(let reason):
            UIApplication.shared.isIdleTimerDisabled = false
            error = reason
            HengeLog.log("resume", "kept the save after a failed check: \(reason)")
            return
        case .resume(let saved):
            resume = saved
            ram = saved.ramMB
            bootSound = saved.sound
            bootCPUs = saved.cpus
            henge_vm_set_sound_device(bootSound ? 1 : 0)
            HengeLog.log("resume", "picking up the Mac saved \(Int(Date().timeIntervalSince(saved.at))) s ago, \(saved.cpus) CPUs")
        case .fresh:
            resume = nil
            ram = available
            bootSound = (mac.soundEnabled ?? true) && getenv("HV_NO_SOUND") == nil
            bootCPUs = cpus
            henge_vm_set_sound_device(bootSound ? 1 : 0)
        }
        let load = SessionStart(mac: mac, ram: ram, cpus: bootCPUs, saved: resume)
        launch = load
        let t0 = Date()
        let outcome = await load.start { activeScene && UIApplication.shared.applicationState == .active }
        if launch === load { launch = nil }
        switch outcome {
        case .running:
            state = 1
            if resume != nil { HengeLog.log("resume", String(format: "resumed in %.1f s", Date().timeIntervalSince(t0))) }
        case .failed(let reason):
            error = reason
            UIApplication.shared.isIdleTimerDisabled = false
            HengeLog.log("session", "could not start: \(reason)")
            return
        case .cancelled:
            if !Task.isCancelled { close() }
            return
        }
        HengeLog.log("session", "virtual sound device \(bootSound ? "on" : "off")")
        bootRAM = ram
        updateBoosts()
        InstantResume.protectSleep(of: mac, ramMB: ram, cpus: bootCPUs, sound: bootSound)
        QuickActions.offerPause(for: mac)
        started = Date()
        var used = mac
        used.lastUsed = started
        Machines.shared.update(used)
        var lastBlocks = henge_vm_blocks()
        var lastTime = Date()
        var lastGPUFrames = henge_vm_gpu_frames()
        var lastPreview: UInt64?
        var tick = 0
        while !Task.isCancelled {
            state = henge_vm_state()
            let asleep = henge_vm_sleeping() != 0
            let protection = InstantResume.recovery
            if protection != recovery {
                recovery = protection
                HengeLog.log("sleep", "recovery: \(protection)")
                if protection == .saving && scenePhase != .active { InstantResume.finishSleepSaveInBackground() }
                updateIdleTimer()
            }
            if asleep != guestAsleep {
                guestAsleep = asleep
                resetAutoSleep()
                HengeLog.log("session", asleep ? "macOS is asleep: the CPUs are stopped" : "macOS woke up")
                if let percent = Battery.percent { HengeLog.log("sleep", "battery \(percent)%") }
            }
            if state == 1 && asleep {
                // Leave the quiesced display and devices alone, including the periodic Home preview.
                try? await Task.sleep(nanoseconds: 1_000_000_000)
                continue
            }
            if state == 1 {
                if refreshHz == 0 || showDetails {
                    let hz = henge_vm_display_hz()
                    if hz > 0 && hz != refreshHz {
                        refreshHz = hz
                        HengeLog.log("session", "Mac display \(mac.screen.width)×\(mac.screen.height) at \(hz) Hz")
                    }
                }
                updateAutoSleep()
            }
            if state == 3 || state == 4 { /* starting, stopping, or paused while Henge is in the background */
                try? await Task.sleep(for: .milliseconds(state == 4 && !pausing ? 1000 : 100))
                continue
            }
            userCode = userCode || henge_vm_guest_el0() != 0
            let now = Date(), blocks = henge_vm_blocks()
            blocksPerSecond = Double(blocks &- lastBlocks) / max(now.timeIntervalSince(lastTime), 0.001)
            lastBlocks = blocks
            lastTime = now
            if showDetails { refreshDetails() }
            let heat = ProcessInfo.processInfo.thermalState
            if heat.rawValue != thermalState.rawValue {
                thermalState = heat
                HengeLog.log("session", "thermal state: \(Self.thermalLabel(heat))")
            }
            if state == 2 && pausing { break } /* paused and released: the session closes */
            if state == 2 {
                cancelText()
                BackgroundWork.shared.sessionClosed()
                Sharing.cancelSleepCheck()
                QuickActions.clear()
                typing = false
                showDetails = false
                confirmStop = false
                StickyKeys.shared.releaseAll()
                HardwareKeys.releaseAll()
                HardwareMouse.shared.stop()
                UIApplication.shared.isIdleTimerDisabled = false
                guestAsleep = false
                if shutDownAsked != nil {
                    shutDownAsked = nil
                    Sharing.shutDownRequest = nil
                    if henge_vm_exit_outcome() == Int32(HENGE_VM_OUTCOME_SHUTDOWN.rawValue) {
                        HengeLog.log("session", "macOS shut down, as Shut Down asked")
                        close()
                        break
                    }
                }
                HengeLog.log("session", "showing stopped Mac: \(String(cString: henge_vm_exit_reason()))")
                if henge_vm_exit_outcome() == Int32(HENGE_VM_OUTCOME_ERROR.rawValue), SavedSession.hasSave(for: mac) {
                    error = "Henge couldn’t resume the Mac safely. Check access to the Mac’s folder and try again."
                } else if henge_vm_exit_outcome() == Int32(HENGE_VM_OUTCOME_RESTART.rawValue) && henge_vm_can_start() != 0 {
                    bootAttempt += 1
                }
                break
            }
            if let asked = shutDownAsked, !shutDownSlow, Date().timeIntervalSince(asked) > 30 {
                shutDownSlow = true
                HengeLog.log("session", "macOS has not shut down 30 s after Shut Down")
            }
            tick += 1
            if tick % 10 == 0 {
                let gpuFrames = henge_vm_gpu_frames()
                let sent = henge_vm_net_frames(1), received = henge_vm_net_frames(0)
                var sentBytes: UInt64 = 0, receivedBytes: UInt64 = 0
                henge_vm_net_bytes(&sentBytes, &receivedBytes)
                var internetOut: UInt64 = 0, internetIn: UInt64 = 0, internetBytesOut: UInt64 = 0, internetBytesIn: UInt64 = 0, radioWakes: UInt64 = 0
                henge_vm_net_internet(&internetOut, &internetIn, &internetBytesOut, &internetBytesIn, &radioWakes)
                var sendsChecksummed: UInt64 = 0, sendsWhole: UInt64 = 0, receiveBuffers: UInt64 = 0
                henge_vm_net_offload(&sendsChecksummed, &sendsWhole, &receiveBuffers)
                var slowMs: UInt64 = 0, inputMs: UInt64 = 0, loadMs: UInt64 = 0, pointerMs: UInt64 = 0, startMs: UInt64 = 0, qosSwitches: UInt64 = 0
                henge_vm_efficiency(&slowMs, &inputMs, &loadMs, &pointerMs, &startMs, &qosSwitches)
                let cpuMilliseconds = clock_gettime_nsec_np(CLOCK_PROCESS_CPUTIME_ID) / 1_000_000
                var mouseQueued: UInt64 = 0, mouseDelivered: UInt64 = 0, mouseDropped: UInt64 = 0
                var mouseWaiting: UInt32 = 0, mouseBuffers: UInt32 = 0
                henge_vm_mouse_counts(&mouseQueued, &mouseDelivered, &mouseDropped, &mouseWaiting, &mouseBuffers)
                let mouse = HardwareMouse.shared
                HengeLog.log("perf", "blocks/s \(String(format: "%.0f", blocksPerSecond)), GPU frames/10s \(gpuFrames &- lastGPUFrames), "
                             + "network tx \(sent), rx \(received), dns \(henge_vm_dns(0)) answered \(henge_vm_dns(2)) unanswered, "
                             + "internet frames tx \(internetOut), rx \(internetIn), bytes tx \(internetBytesOut), rx \(internetBytesIn), radio wakes \(radioWakes), "
                             + "thermal \(Self.thermalLabel(heat)), network bytes tx \(sentBytes), rx \(receivedBytes), sends checksummed here \(sendsChecksummed), of many segments \(sendsWhole), guest receive buffers \(receiveBuffers), process CPU ms \(cpuMilliseconds), "
                             + "Mac CPUs ms on efficiency cores \(slowMs) fast for input \(inputMs) fast for load \(loadMs) fast for start \(startMs) pointer class \(pointerMs) switches \(qosSwitches), "
                             + HengeLog.processPowerCounters()
                             + ", mouse moves in \(mouse.movesIn) out \(mouse.stepsOut) buttons \(mouse.buttonsIn) locked \(PointerLock.isLocked ? 1 : 0)"
                             + ", mouse events queued \(mouseQueued) delivered \(mouseDelivered) dropped \(mouseDropped) waiting \(mouseWaiting) guest buffers \(mouseBuffers)")
                lastGPUFrames = gpuFrames
                JITBootstrap.releaseLingeringDebugger()
            }
            if tick == 60 && !stillWallpaperTipShown { // about when the desktop is up after a login
                stillWallpaperTipShown = true
                showWallpaperTip = true
                DispatchQueue.main.asyncAfter(deadline: .now() + 10) { showWallpaperTip = false }
            }
            if tick % 30 == 0 { HengeLog.logFootprint("session") } // how close to the limit, for a memory kill leaves no crash report
            if tick % 60 == 0, !macDisplayOff, activeScene, !pausing, lastPreview != lastGPUFrames {
                lastPreview = lastGPUFrames
                MacPreview.save(for: mac)
            }
            try? await Task.sleep(nanoseconds: 1_000_000_000)
        }
    }

    private func stopTapped() {
        if state == 1 && !pausing && !returning { confirmStop = true }
    }

    private func returnToSession() {
        guard activeScene, !returning, !pauseWanted, !pausing, bootRAM > 0 else { return }
        returning = true
        InstantResume.cameBack {
            returning = false
            let result = henge_vm_state()
            if result == 1 || result == 4 { state = result }
            resumeBlocked = result == 4
            if resumeBlocked { showDetails = false }
            updateBoosts()
        }
    }

    /// Saves the Mac as it is and closes it; starting it again picks it up there (InstantResume.pauseAndRelease).
    private func pauseTapped() {
        cancelText()
        pauseWanted = false
        returning = false
        let now = henge_vm_state()
        guard (now == 1 || now == 4) && bootRAM > 0 && !pausing && henge_vm_sleeping() == 0 else { return }
        BackgroundWork.shared.stop()
        resetAutoSleep()
        pausing = true
        typing = false
        showDetails = false
        confirmStop = false
        keepRunning()
        StickyKeys.shared.releaseAll()
        HardwareKeys.releaseAll()
        HardwareMouse.shared.releaseButtons()
        VolumeClicks.shared.releaseButtons()
        InstantResume.pauseAndRelease(mac, ramMB: bootRAM, cpus: bootCPUs, sound: bootSound) { reason in
            if let reason {
                pausing = false
                resumeBlocked = henge_vm_state() == 4
                if resumeBlocked { state = 4 }
                pauseError = reason
                return
            }
            QuickActions.clear()
            var used = mac
            used.lastUsed = Date()
            Machines.shared.update(used) /* and the Home screen, which cannot see the save, shows Resume */
            close()
        }
    }

    /// The Home Screen's Pause Mac arrives while Henge comes to the foreground; pausing needs it there (the GPU).
    private func pauseOnceInForeground() async {
        for _ in 0..<50 where UIApplication.shared.applicationState == .background {
            try? await Task.sleep(nanoseconds: 100_000_000)
        }
        guard pauseWanted else { return }
        if UIApplication.shared.applicationState == .background {
            pauseWanted = false
            HengeLog.log("resume", "Pause Mac: Henge did not come to the foreground")
            return
        }
        pauseTapped()
    }

    private func pausingCard(_ full: CGSize) -> some View {
        ZStack {
            Color.black.opacity(0.45).contentShape(Rectangle()).onTapGesture {} /* nothing reaches the Mac meanwhile */
            VStack(spacing: 12) {
                ProgressView().tint(.white).controlSize(.large)
                Text("Pausing \(mac.name)…").font(.headline)
                Text("Saving its memory to storage, so it picks up right here next time.")
                    .font(.subheadline).foregroundStyle(.white.opacity(0.7)).multilineTextAlignment(.center)
            }
            .foregroundStyle(.white)
            .padding(24)
            .frame(maxWidth: 340)
            .background(Color(white: 0.10), in: RoundedRectangle(cornerRadius: 22))
        }
        .frame(width: full.width, height: full.height)
        .transition(.opacity)
        .accessibilityIdentifier("pausing-mac")
    }

    /// Shut Down: macOS shuts down as from its Apple menu, and the session closes once the Mac has turned itself off.
    /// Henge Helper asks loginwindow, which quits the apps without a dialog; without the helper (or an older one) the
    /// power button is pressed, and macOS 15 asks on the Mac (Shut Down is its default button). Apps can still ask to
    /// save, or stop it; Turn Off Now is the old way, at once.
    private func shutDown() {
        cancelText()
        BackgroundWork.shared.stop()
        resetAutoSleep()
        confirmStop = false
        guard state == 1 else { return finish() }
        MacPreview.saveNow(for: mac) /* the Mac as it was, before macOS closes its windows */
        shutDownByHelper = Sharing.helperCanShutDown
        shutDownSlow = false
        shutDownAsked = Date()
        if shutDownByHelper {
            Sharing.shutDownRequest = UUID().uuidString
        } else {
            DispatchQueue.global(qos: .userInitiated).async { henge_vm_power_button() }
        }
        HengeLog.log("session", "Shut Down: " + (shutDownByHelper ? "Henge Helper asks macOS" : "the power button"))
    }

    private func keepRunning() {
        shutDownAsked = nil
        Sharing.shutDownRequest = nil
    }

    private func shutDownBanner(_ full: CGSize, _ insets: EdgeInsets) -> some View {
        VStack(alignment: .leading, spacing: 8) {
            HStack(spacing: 10) {
                ProgressView().tint(.white)
                Text("Shutting down \(mac.name)…").font(.system(size: 15, weight: .semibold))
            }
            Text(shutDownSlow ? "It is still running: an app on the Mac may be asking something, or the shutdown was cancelled there."
                 : shutDownByHelper ? "macOS is quitting its apps; any with unsaved changes ask first."
                 : "Choose Shut Down on the Mac.")
                .font(.system(size: 14)).foregroundStyle(.white.opacity(0.75))
                .fixedSize(horizontal: false, vertical: true)
            HStack(spacing: 18) {
                Spacer()
                Button("Keep Running") {
                    HengeLog.log("session", "Shut Down: kept running")
                    keepRunning()
                }
                Button("Turn Off Now") {
                    HengeLog.log("session", "Shut Down: turned off at once")
                    keepRunning()
                    finish()
                }
                .foregroundStyle(Desk.bad)
            }
            .font(.system(size: 15, weight: .semibold))
            .foregroundStyle(Desk.accentLight)
        }
        .foregroundStyle(.white)
        .padding(.horizontal, 18).padding(.vertical, 14)
        .frame(maxWidth: min(full.width - 40, 440))
        .deskGlass(in: RoundedRectangle(cornerRadius: 22, style: .continuous))
        .position(x: full.width / 2, y: insets.top + 74)
        .transition(.opacity)
        .accessibilityIdentifier("shutting-down")
    }

    private func finish() {
        Sharing.shutDownRequest = nil
        if state == 1 || state == 4 {
            MacPreview.saveNow(for: mac)
            henge_vm_stop()
        }
        close()
    }
}
