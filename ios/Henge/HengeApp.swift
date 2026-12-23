import SwiftUI
import AVFAudio

@main
struct HengeApp: App {
    /// Answers for external display scenes before iOS 27 (LegacyExternalDisplay.swift).
    @UIApplicationDelegateAdaptor(HengeAppDelegate.self) private var appDelegate
    @Environment(\.scenePhase) private var scenePhase

    init() {
        // Order matters: HengeLog takes over stderr, so the engine's and the JIT
        // allocator's first lines land in Documents/henge.log too.
        HengeLog.start()
        HengeLog.log("boot", "address space: \(henge_largest_reservation_gb()) GB can be reserved in one piece")
        EngineTuning.apply()
        HardwareShortcutMapper.migrateSettings()
        HengeLog.logFootprint("app-launch")
        JITBootstrap.noteLaunchState()
        HengeLog.log("app", "increased memory limit: \(Entitlements.increasedMemory ? "yes" : "no"); extended addressing: \(Entitlements.extendedAddressing ? "yes" : "no"); limit \(Entitlements.memoryLimitAtLaunch >> 20) MB")
        // Without the guard, a brk no debugger answers kills the app instead of failing.
        JITBootstrap.installTrapGuard()
        try? AVAudioSession.sharedInstance().setCategory(.playback, options: [.mixWithOthers])
        Machines.shared.collectImports()
        // The display question: does this iOS have Apple's paravirtualized graphics at all?
        for path in ["/System/Library/Frameworks/ParavirtualizedGraphics.framework/ParavirtualizedGraphics",
                     "/System/Library/PrivateFrameworks/ParavirtualizedGraphics.framework/ParavirtualizedGraphics"] {
            HengeLog.log("app", "\(path): \(dlopen(path, RTLD_LAZY) != nil ? "present" : "absent")")
        }
    }

    var body: some Scene {
        WindowGroup {
            RootView()
        }
    }
}

/// A session owns the one engine until the guest has released its disks.
enum RunningGuest {
    case mac(VirtualMac)
    case omarchy(OmarchyInstaller, OmarchyInstaller.Source?) // A source installs. No source boots the installed disk.
}

struct RootView: View {
    enum Tab: Hashable { case macs, install, settings }

    @ObservedObject private var machines = Machines.shared
    @ObservedObject private var jit = JITCoordinator.shared
    @Environment(\.scenePhase) private var scenePhase
    @State private var running: RunningGuest?
    @State private var tab = Tab.macs
    @AppStorage(DeskAppearance.key) private var appearance = DeskAppearance.system

    var body: some View {
        ZStack {
            TabView(selection: $tab) {
                HomeView(running: $running, tab: $tab)
                    .tabItem {
                        if OmarchyInstaller.bundled != nil { Label("Machines", systemImage: "desktopcomputer") }
                        else { Label("Macs", systemImage: "macwindow") }
                    }
                    .tag(Tab.macs)
                InstallView()
                    .tabItem { Label("Install", systemImage: "arrow.down.circle") }
                    .tag(Tab.install)
                SettingsView()
                    .tabItem { Label("Settings", systemImage: "gearshape") }
                    .tag(Tab.settings)
            }
            .tint(Desk.accentLight)
            .allowsHitTesting(running == nil)
            .accessibilityHidden(running != nil)
            if case .mac(let mac) = running {
                SessionView(mac: mac) { self.running = nil }
                    .environment(\.colorScheme, .dark) // still dark while it fades out over a light page
                    .transition(.opacity)
            } else if case .omarchy(let installer, let source) = running {
                OmarchySessionView(installer: installer, source: source) { running = nil }
                    .environment(\.colorScheme, .dark)
                    .transition(.opacity)
            }
        }
        .background(WindowStyle(style: running != nil ? .dark : appearance.style))
        .sheet(isPresented: $jit.showSetup) { JITSetupFlow() }
        .onOpenURL { url in
            // Shortcuts may append private output to the URL. Never log the query.
            if url.host == "tailscale" { jit.returnedFromShortcut(url) }
            else { HengeLog.log("app", "opened via URL") }
        }
        .alert("Couldn’t reconnect Tailscale", isPresented: $jit.showTailscaleError) {
            Button("OK") {}
        } message: {
            Text("JIT is on. Reconnect Tailscale manually and check that your “\(TailscaleRestore.shortcutName)” shortcut uses Tailscale’s Connect action.")
        }
        .task(id: scenePhase) {
            guard scenePhase == .active else { return }
            machines.collectImports()
            jit.enableAtLaunchIfAsked()
            // StikDebug can launch Henge before it attaches. A task also runs
            // on the first appearance, when there may be no phase change.
            for _ in 0..<100 {
                guard !Task.isCancelled else { return }
                if JITBootstrap.prewarmed || JITBootstrap.isLive {
                    jit.objectWillChange.send()
                    return
                }
                if JITBootstrap.debuggedFlag || JITBootstrap.canGrantOwnJIT {
                    JITBootstrap.prewarm()
                    // Readiness lives outside the observable coordinator.
                    jit.objectWillChange.send()
                    return
                }
                do { try await Task.sleep(nanoseconds: 100_000_000) }
                catch { return } // going into the background cancels this wait
            }
        }
        .onChange(of: jit.attachGeneration) { JITBootstrap.prewarm() } // the built-in helper attached
        .task { // testing only: HENGE_AUTOPILOT
            await Autopilot.run { mac in
                // A session still on screen (its Mac stopped) is closed first: the same value again would start nothing.
                if case .omarchy = running { return }
                guard running != nil else { running = .mac(mac); return }
                running = nil
                DispatchQueue.main.asyncAfter(deadline: .now() + 1) {
                    if running == nil { running = .mac(mac) }
                }
            }
        }
    }
}

extension View {
    /// Husk's screens are written against an iOS 15 shim; Henge needs iOS 17, so this is the real thing.
    func hengeDestination<D: Hashable, C: View>(for data: D.Type, @ViewBuilder destination: @escaping (D) -> C) -> some View {
        navigationDestination(for: data, destination: destination)
    }
}
