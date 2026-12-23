import SwiftUI

struct HardwareScrollPicker: View {
    @AppStorage(HardwareMouse.twoFingerScrollKey) private var twoFingerScroll = false

    var body: some View {
        Picker("Hardware scrolling", selection: $twoFingerScroll) {
            Text("Wheel steps").tag(false)
            Text("Two-finger gesture").tag(true)
        }
        .pickerStyle(.menu)
    }
}

struct TailscaleSettings: View {
    @Binding var enabled: Bool

    var body: some View {
        Toggle("Reconnect Tailscale after JIT", isOn: $enabled)
        if enabled {
            VStack(alignment: .leading, spacing: 8) {
                Text("Built-in StikJIT reconnects Tailscale only if it was connected before henge-ngx opened LocalDevVPN.")
                Text("In Shortcuts, create a shortcut named “\(TailscaleRestore.shortcutName)” with the Connect action from Tailscale. Shortcuts opens briefly and returns here.")
            }
            .font(.footnote)
            .foregroundStyle(.secondary)
            Link("Create Shortcut", destination: URL(string: "shortcuts://create-shortcut")!)
        }
    }
}

struct SettingsView: View {
    private enum Page: Hashable { case keyboard }

    @ObservedObject private var jit = JITCoordinator.shared
    @AppStorage(JITCoordinator.autoEnableKey) private var jitAtLaunch = false
    @AppStorage(HardwareMouse.speedKey) private var mouseSpeed = 1.0
    @AppStorage(HardwareMouse.reverseKey) private var reverseScrolling = false
    @AppStorage(HardwareMouse.scrollSpeedKey) private var scrollSpeed = 0.3
    @AppStorage(VolumeClicks.inputModeKey) private var inputMode = VolumeClicks.InputMode.touchscreen
    @AppStorage(VolumeClicks.modeKey) private var volumeMode = VolumeClicks.Mode.delayHold
    @AppStorage(VolumeClicks.swapKey) private var swapButtons = false
    @AppStorage(PhysicalMouseButtons.swapKey) private var swapMouseButtons = false
    @AppStorage(EngineTuning.refreshKey) private var refreshRate = 60
    @AppStorage(EngineTuning.fastFlushKey) private var fastFlush = true
    @AppStorage(EngineTuning.wfiSpinKey) private var wfiSpin = false
    @AppStorage(EngineTuning.superblocksKey) private var superblocks = true
    @AppStorage(EngineTuning.groupsKey) private var groups = true
    @AppStorage(JITBootstrap.codeCacheKey) private var codeCacheMB = JITBootstrap.defaultCodeCacheMB
    @AppStorage(EngineTuning.sipKey) private var sip = EngineTuning.SIPMode.standard
    @AppStorage(DeskAppearance.key) private var appearance = DeskAppearance.system
    @AppStorage(InstantResume.key) private var instantResume = false
    @AppStorage("henge.guestSleep") private var guestSleep = true
    @AppStorage(GuestSleep.batteryKey) private var batteryMinutes = GuestSleep.defaultMinutes
    @AppStorage(GuestSleep.pluggedKey) private var pluggedMinutes = 0
    @AppStorage(GuestSleep.lockKey) private var displayLock = Device.isPad ? GuestSleep.DisplayLock.battery : .never

    /// The second footer paragraph: how you click, given the selected input mode.
    private var inputDescription: String {
        if inputMode == .touchscreen {
            return "Tap to click once. Tap then hold to begin dragging. Quickly tap with two fingers to right-click."
        }
        switch volumeMode {
        case .delayHold:
            return "Delay hold waits to see if you're holding or just clicking the volume button, which results in all clicks being ~0.5s long."
        case .tapThenDrag:
            return "Tap then drag waits to see if you're holding or just clicking the volume button, but it unconditionally sends a single click regardless of whether you tap or hold, which results in shorter clicks at the cost of sending a click before holding."
        case .intercept:
            return "Activates the camera in order to intercept volume keys properly. This causes the volume keys to behave in the same way a mouse's buttons do, but it causes higher temperatures, as the camera is always on."
        }
    }

    /// The SIP footer: what the chosen configuration is, that it is per boot, and what it costs.
    private var sipDescription: String {
        let what: String
        switch sip {
        case .standard: what = "The Mac keeps the SIP configuration its installer made."
        case .filesystemOnly: what = "The Mac boots with filesystem protections off (0x2); SIP's other protections stay on."
        case .off: what = "The Mac boots with SIP off (0x7f), the configuration a Mac disabled from Recovery has."
        }
        return what + " SIP protects system files and Apple's own services; with it off, things running as root can change them. The configuration is held in the Mac's memory for that boot only — nothing on disk changes, and On restores the installer's policy at the next boot. Applies the next time a Mac starts; henge-ngx Helper in the Mac's menu bar shows the state."
    }

    var body: some View {
        NavigationStack {
            Form {
                Section("JIT") {
                    LabeledContent("Status", value: JITBootstrap.ready ? "On" : "Off")
                    Picker("Method", selection: $jit.method) {
                        ForEach(JITMethod.allCases) { Text($0.title).tag($0) }
                    }
                    Text(jit.method == .automatic ? jit.automaticDescription : "henge-ngx uses \(jit.method.title).")
                        .font(.footnote).foregroundStyle(.secondary)
                    Button("Set up JIT") { jit.showSetup = true }
                    Toggle("Turn on JIT when henge-ngx opens", isOn: $jitAtLaunch)
                    if jitAtLaunch {
                        Text("henge-ngx connects LocalDevVPN first when it is off, and comes back.")
                            .font(.footnote).foregroundStyle(.secondary)
                    }
                    TailscaleSettings(enabled: $jit.restoreTailscaleAfterJIT)
                    LabeledContent("Code region", value: "\(JITBootstrap.jitBytes >> 20) MB, claimed once per launch")
                }
                .listRowBackground(Desk.card)
                Section("Memory") {
                    LabeledContent("Extra memory", value: Entitlements.increasedMemory ? "On" : "Off")
                    LabeledContent("henge-ngx's limit", value: ByteText.string(UInt64(Entitlements.memoryLimitAtLaunch)))
                    LabeledContent("Free for henge-ngx", value: ByteText.string(UInt64(henge_available_memory())))
                    Text(Entitlements.increasedMemory
                         ? "A Mac's memory is kept out of this limit once JIT is on. If iOS refuses that, it uses free storage instead."
                         : "This install isn't signed with the increased memory limit entitlement. Reinstall henge-ngx with a certificate that has it. Export your Mac first if the reinstall replaces the app's data.")
                        .font(.footnote).foregroundStyle(.secondary)
                }
                .listRowBackground(Desk.card)
                Section {
                    NavigationLink("Keyboard", value: Page.keyboard)
                }
                .listRowBackground(Desk.card)
                if Device.isPad {
                    Section("Mouse and Trackpad") {
                        VStack(alignment: .leading, spacing: 4) {
                            Text("Pointer speed")
                            Slider(value: $mouseSpeed, in: 0.5...3)
                        }
                        HardwareScrollPicker()
                        Toggle("Reverse scrolling", isOn: $reverseScrolling)
                        VStack(alignment: .leading, spacing: 4) {
                            Text("Scroll speed")
                            Slider(value: $scrollSpeed, in: 0.1...1.5)
                        }
                        Toggle("Swap physical right and middle buttons", isOn: $swapMouseButtons)
                        Text("Only enable this if your physical mouse's right and middle buttons are reversed in the Mac. Touch controls stay unchanged. Restart the Mac session to apply.")
                            .font(.footnote).foregroundStyle(.secondary)
                        Text("A Magic Keyboard or a Bluetooth mouse moves the Mac's pointer. Pointer speed changes apply the next time a Mac starts; scroll speed changes apply immediately.")
                            .font(.footnote).foregroundStyle(.secondary)
                    }
                    .listRowBackground(Desk.card)
                }
                if !Device.isPad {
                    Section("Trackpad") {
                        Picker("Input mode", selection: $inputMode) {
                            Text("Touchscreen").tag(VolumeClicks.InputMode.touchscreen)
                            Text("Volume buttons").tag(VolumeClicks.InputMode.volumeButtons)
                        }
                        .pickerStyle(.menu)
                        if inputMode == .volumeButtons {
                            Picker("Button mode", selection: $volumeMode) {
                                Text("Delay hold").tag(VolumeClicks.Mode.delayHold)
                                Text("Tap then drag").tag(VolumeClicks.Mode.tapThenDrag)
                                Text("Camera intercept").tag(VolumeClicks.Mode.intercept)
                            }
                            .pickerStyle(.menu)
                            Toggle("Swap buttons", isOn: $swapButtons)
                        }
                        Text("henge-ngx is able to emulate a Magic Trackpad, allowing you to perform native macOS gestures using your device's touchscreen.\n\n\(inputDescription)")
                            .font(.footnote).foregroundStyle(.secondary)
                    }
                    .listRowBackground(Desk.card)
                }
                Section("Performance") {
                    Picker("Mac refresh rate", selection: $refreshRate) {
                        Text("30 Hz").tag(30)
                        Text("60 Hz").tag(60)
                        Text("120 Hz").tag(120)
                    }
                    .pickerStyle(.segmented)
                    Toggle("Faster disk writes", isOn: $fastFlush)
                    Toggle("Quicker wake from idle", isOn: $wfiSpin)
                    Toggle("Grouped memory accesses", isOn: $groups)
                    Toggle("Superblocks (experimental)", isOn: $superblocks)
                    Picker("Code cache", selection: $codeCacheMB) {
                        Text("512 MB").tag(512)
                        Text("1 GB").tag(1024)
                        Text("1.5 GB").tag(1536)
                    }
                    Text("A bigger code cache empties less often, but takes more memory (about 1.75 times its size) and leaves less for the Mac. 512 MB is the default: emptying it takes a few milliseconds. To apply a change, close henge-ngx in the app switcher and open it again. If JIT stops turning on with a bigger one, go back to 512 MB.")
                        .font(.footnote).foregroundStyle(.secondary)
                    Text("macOS draws a frame for every refresh: 30 Hz leaves the most of the emulated CPU to apps, at the cost of choppier animation; 60 Hz is smoother. Faster disk writes order them without waiting for a full sync; a sudden power loss could lose the last ones. Quicker wake keeps an idle CPU watching for work for 50 µs, at some battery cost. Grouped memory accesses check a page once for several accesses next to each other, at the cost of a little more code. Superblocks let translated code run past conditional branches. Changes apply the next time a Mac starts.")
                        .font(.footnote).foregroundStyle(.secondary)
                }
                .listRowBackground(Desk.card)
                Section("System Integrity Protection") {
                    Picker("SIP", selection: $sip) {
                        ForEach(EngineTuning.SIPMode.allCases) { Text($0.title).tag($0) }
                    }
                    .pickerStyle(.menu)
                    Text(sipDescription)
                        .font(.footnote).foregroundStyle(.secondary)
                }
                .listRowBackground(Desk.card)
                Section("Instant Resume") {
                    Toggle("Resume where you left off", isOn: $instantResume)
                    Text(instantResume
                         ? "When you switch apps, henge-ngx pauses the Mac and saves it to storage. A quick return cancels an unfinished save and resumes from memory. For important work, use Pause and wait for it to finish."
                         : "Switching apps pauses the Mac in memory and stops its sound. If the system closes henge-ngx, unsaved work can be lost. Use Pause before leaving for longer.")
                        .font(.footnote).foregroundStyle(.secondary)
                }
                .listRowBackground(Desk.card)
                Section("Sleep") {
                    Picker("Lock with Mac Display", selection: $displayLock) {
                        Text("Never").tag(GuestSleep.DisplayLock.never)
                        Text("On Battery").tag(GuestSleep.DisplayLock.battery)
                        Text("Always").tag(GuestSleep.DisplayLock.always)
                    }
                    Text("When macOS turns off its display, let this \(Device.name) dim and lock on its usual schedule. henge-ngx checks for active work first and saves the Mac if the device locks. Tap or press a key to wake the display.")
                        .font(.footnote).foregroundStyle(.secondary)
                    Toggle("Let the Mac sleep on battery", isOn: $guestSleep)
                    if guestSleep {
                        Picker("On Battery", selection: $batteryMinutes) {
                            Text("1 minute").tag(1)
                            ForEach([5, 10, 15, 30], id: \.self) { Text("\($0) minutes").tag($0) }
                        }
                    }
                    Picker("When Plugged In", selection: $pluggedMinutes) {
                        Text("Never").tag(0)
                        ForEach([15, 30, 60], id: \.self) { Text("\($0) minutes").tag($0) }
                    }
                    Text("After this long without input, henge-ngx Helper checks whether an app needs the Mac awake. If it’s free, the Mac can sleep and this device can lock. Tap or press a key to wake it. If it’s still awake a minute later, henge-ngx checks again before pausing and saving it. macOS can also sleep on its own.")
                        .font(.footnote).foregroundStyle(.secondary)
                    Text("When macOS sleeps, henge-ngx saves a recovery copy even with Instant Resume off. Once saving finishes, you can resume if iPadOS closes henge-ngx. Waking the Mac removes the copy.")
                        .font(.footnote).foregroundStyle(.secondary)
                }
                .listRowBackground(Desk.card)
                Section("Appearance") {
                    Picker("Appearance", selection: $appearance) {
                        ForEach(DeskAppearance.allCases) { Text($0.title).tag($0) }
                    }
                    .pickerStyle(.segmented)
                    Text("System follows the \(Device.name)'s Light or Dark setting. henge-ngx stays dark while a Mac is running.")
                        .font(.footnote).foregroundStyle(.secondary)
                }
                .listRowBackground(Desk.card)
                Section("Log") {
                    ShareLink(item: HengeLog.logFileURL) { Label("Share henge.log", systemImage: "square.and.arrow.up") }
                }
                .listRowBackground(Desk.card)
            }
            .scrollContentBackground(.hidden)
            .background(Desk.page)
            .navigationTitle("Settings")
            .navigationDestination(for: Page.self) { page in
                switch page {
                case .keyboard: KeyboardSettingsView()
                }
            }
        }
    }
}

private struct KeyboardSettingsView: View {
    @AppStorage(HardwareShortcutMapper.Shortcut.appSwitcher.defaultsKey) private var appSwitcher = false
    @AppStorage(HardwareShortcutMapper.Shortcut.quit.defaultsKey) private var quit = false
    @AppStorage(HardwareShortcutMapper.Shortcut.spotlight.defaultsKey) private var spotlight = false
    @AppStorage(HardwareShortcutMapper.Modifier.defaultsKey) private var modifier = HardwareShortcutMapper.Modifier.control

    var body: some View {
        Form {
            Section {
                Picker("Use in place of Command", selection: $modifier) {
                    ForEach(HardwareShortcutMapper.Modifier.allCases, id: \.self) { Text($0.name).tag($0) }
                }
                Toggle("\(modifier.name)-Tab to switch apps", isOn: $appSwitcher)
                Toggle("\(modifier.name)-Q to quit the current app", isOn: $quit)
                Toggle("\(modifier.name)-Space for Spotlight", isOn: $spotlight)
            } header: {
                Text("Mac Shortcuts")
            } footer: {
                Text(modifier == .control
                     ? "Use Control in place of Command on a physical keyboard. Hold Control and press Tab again to cycle through apps. Add Shift to cycle backwards. iOS may use Control-Space to switch keyboards."
                     : "Use Option in place of Command on a physical keyboard. Hold Option and press Tab again to cycle through apps. Add Shift to cycle backwards. The Mac no longer gets these Option keys themselves: on a U.S. layout Option-Q types œ and Option-Space a non-breaking space.")
            }
            .listRowBackground(Desk.card)
        }
        .scrollContentBackground(.hidden)
        .background(Desk.page)
        .navigationTitle("Keyboard")
    }
}
