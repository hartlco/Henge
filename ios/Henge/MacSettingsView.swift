import SwiftUI

/// One Mac: what it has, and what can be done with it.
struct MacSettingsView: View {
    @ObservedObject private var machines = Machines.shared
    @Environment(\.dismiss) private var dismiss
    @State private var mac: VirtualMac
    @State private var confirmDelete = false
    @State private var movingExport = false
    @State private var audioToolMessage: String?
    @State private var askingAboutAccount = false
    @State private var repairSettings: String?
    @AppStorage("henge.cpus") private var cpus = 4

    init(mac: VirtualMac) { _mac = State(initialValue: mac) }

    private var accountSheet: some View {
        AccountCompatibilitySheet { save() }
    }

    var body: some View {
        let paused = repairSettings == nil && SavedSession.hasSave(for: mac)
        ScrollView {
            VStack(spacing: 0) {
                DeskHeading("Name")
                TextField("Name", text: $mac.name)
                    .font(.system(size: 16))
                    .submitLabel(.done)
                    .padding(.horizontal, 17)
                    .padding(.vertical, 14)
                    .deskCard()
                    .onSubmit(save)

                DeskHeading("Memory")
                VStack(alignment: .leading, spacing: 12) {
                    if let repairSettings {
                        Text(repairSettings).font(.footnote).foregroundStyle(Desk.warn)
                    } else if paused {
                        Text("Resume and shut down macOS before changing its memory, screen or identity. These settings belong to the saved session.")
                            .font(.footnote).foregroundStyle(Desk.dim)
                    }
                    HStack(alignment: .firstTextBaseline) {
                        Text("\(mac.ramMB / 1024) GB").font(.system(size: 26, weight: .bold))
                        Spacer()
                        Text(Entitlements.increasedMemory ? "Outside the app's limit once JIT is on" : "Used from free storage if needed")
                            .font(.system(size: 13)).foregroundStyle(Desk.dim).multilineTextAlignment(.trailing)
                    }
                    Stepper("Memory", value: Binding(get: { mac.ramMB / 1024 }, set: { mac.ramMB = $0 * 1024; save() }), in: Device.memoryChoices)
                        .font(.system(size: 16))
                        .disabled(paused)
                    if let note = Device.memoryNote(mac.ramMB / 1024) {
                        Text(note).font(.system(size: 13)).foregroundStyle(Desk.dim)
                    }
                }
                .padding(17)
                .deskCard()

                DeskHeading("Processors")
                Stepper(value: $cpus, in: 1...6) {
                    HStack {
                        Text("CPUs").font(.system(size: 16))
                        Spacer()
                        Text("\(cpus)").font(.system(size: 16, weight: .semibold))
                    }
                }
                .padding(.horizontal, 17)
                .padding(.vertical, 10)
                .deskCard()

                DeskHeading("Sound")
                VStack(alignment: .leading, spacing: 12) {
                    Toggle(isOn: Binding(get: { mac.soundEnabled ?? true }, set: {
                        mac.soundEnabled = $0
                        save()
                    })) {
                        Text("Mac audio output").font(.system(size: 16))
                    }
                    Text("Turn this off to save power when you don’t need sound. Changes take effect after you shut down macOS and start it again.")
                        .font(.system(size: 13)).foregroundStyle(Desk.dim)
                    if let tool = Bundle.main.url(forResource: "guest-audio-routing", withExtension: "sh") {
                        DisclosureGroup("Undo Audio Power Saving") {
                            VStack(alignment: .leading, spacing: 10) {
                                Text("Audio Power Saving from earlier henge-ngx builds makes Safari’s video crash and saves no power henge-ngx can measure. henge-ngx Helper offers to turn it off. Without it, open Terminal in the running Mac and choose Details → Sequoia audio to type the restore command, or copy the tool below.")
                                Button("Copy audio tool to Shared") { copyAudioTool(tool) }
                                if let audioToolMessage {
                                    Text(audioToolMessage)
                                }
                                Text("With henge-ngx file sharing set up, run this in the virtual Mac’s Terminal and restart macOS.")
                                Text("sudo /bin/sh ~/Henge/guest-audio-routing.sh restore")
                                    .font(.system(.caption, design: .monospaced))
                                    .textSelection(.enabled)
                            }
                            .padding(.top, 8)
                            .font(.footnote)
                        }
                        .font(.system(size: 15))
                    }
                }
                .padding(17)
                .deskCard()

                DeskHeading("About This Mac")
                VStack(alignment: .leading, spacing: 12) {
                    Toggle(isOn: Binding(get: { mac.reportHostIdentity ?? false }, set: {
                        mac.reportHostIdentity = $0
                        if !$0 { mac.reportHostModelID = false }
                        save()
                    })) {
                        Text("Report this \(Device.name)").font(.system(size: 16))
                    }
                    Text("The Mac says it is \(Device.marketingName)\(Device.chipName.map { " with the \($0) chip" } ?? ""). Changes apply the next time this Mac starts.")
                        .font(.system(size: 13)).foregroundStyle(Desk.dim)
                    if mac.reportHostIdentity == true {
                        Toggle(isOn: Binding(get: { mac.reportHostModelID ?? false }, set: { mac.reportHostModelID = $0; save() })) {
                            Text("Also report a model identifier").font(.system(size: 16))
                        }
                        Text("Reports \(Device.snappedModelIdentifier(forOS: mac.osName)) so this Mac shows a matching icon; the name stays \(Device.marketingName). Snaps to the newest \(Device.name) this macOS recognises. Experimental: macOS keys some hardware decisions off the model.")
                            .font(.system(size: 13)).foregroundStyle(Desk.dim)
                    }
                }
                .padding(17)
                .deskCard()
                .disabled(paused)

                DeskHeading("Mac Hardware Identity")
                VStack(alignment: .leading, spacing: 12) {
                    HStack(spacing: 8) {
                        ForEach(MacHardwareIdentity.presets) { preset in
                            let selected = mac.resolvedModelID == preset.modelID && mac.resolvedProductName == preset.productName
                            Button(preset.title) {
                                mac.hardwareProductName = preset.productName
                                mac.hardwareModelID = preset.modelID
                                mac.hardwareBoardID = preset.boardID
                                mac.hardwareChipName = preset.chipName
                                // A board serial follows a saved serial; with none, the engine derives both from the ECID.
                                mac.hardwareMLB = mac.resolvedSerial.isEmpty ? nil : MacHardwareIdentity.generateMLB(serial: mac.resolvedSerial, boardID: preset.boardID)
                                save()
                            }
                            .font(.system(size: 13, weight: .semibold))
                            .padding(.horizontal, 11)
                            .padding(.vertical, 6)
                            .background(selected ? Desk.accent : Desk.raised.opacity(0.6), in: Capsule())
                            .foregroundStyle(selected ? Color.white : Desk.text)
                        }
                    }

                    identityField(title: "Model Name", text: Binding(
                        get: { mac.hardwareProductName ?? MacHardwareIdentity.defaultProductName },
                        set: { mac.hardwareProductName = String($0.prefix(23)); save() }), monospaced: false)

                    HStack(spacing: 10) {
                        identityField(title: "Model ID", text: Binding(
                            get: { mac.hardwareModelID ?? MacHardwareIdentity.defaultModelID },
                            set: { mac.hardwareModelID = String($0.prefix(13)); save() }), monospaced: true)
                        identityField(title: "Board ID", text: Binding(
                            get: { mac.hardwareBoardID ?? MacHardwareIdentity.defaultBoardID },
                            set: { mac.hardwareBoardID = String($0.prefix(16)); save() }), monospaced: true)
                    }

                    identityField(title: "Processor / Chip", text: Binding(
                        get: { mac.hardwareChipName ?? MacHardwareIdentity.defaultChipName },
                        set: { mac.hardwareChipName = String($0.prefix(31)); save() }), monospaced: false)

                    identityField(title: "Serial Number", text: Binding(
                        get: { mac.hardwareSerial ?? mac.resolvedSerial },
                        set: { mac.hardwareSerial = String($0.uppercased().prefix(20)); save() }), monospaced: true,
                        placeholder: "From the ECID")

                    identityField(title: "Board Serial (MLB)", text: Binding(
                        get: { mac.hardwareMLB ?? mac.resolvedMLB },
                        set: { mac.hardwareMLB = String($0.uppercased().prefix(24)); save() }), monospaced: true,
                        placeholder: "From the ECID")

                    identityField(title: "Ethernet MAC (en0)", text: Binding(
                        get: { mac.hardwareMacAddress ?? mac.resolvedMacAddress },
                        set: { mac.hardwareMacAddress = String($0.uppercased().prefix(17)); save() }), monospaced: true,
                        placeholder: "From the ECID")

                    HStack {
                        Text("ECID (Boot Signature)").font(.system(size: 13)).foregroundStyle(Desk.dim)
                        Spacer()
                        Text(mac.formattedECID).font(.system(size: 13, design: .monospaced))
                            .foregroundStyle(Desk.text).textSelection(.enabled)
                    }
                    .padding(.top, 2)

                    divider.padding(.vertical, 2)

                    Button {
                        UIImpactFeedbackGenerator(style: .medium).impactOccurred()
                        mac.regenerateHardwareIdentity(resetECID: false)
                        save()
                    } label: {
                        Label("Regenerate Serial, MLB & MAC", systemImage: "arrow.triangle.2.circlepath")
                            .font(.system(size: 15, weight: .semibold)).foregroundStyle(Desk.accentLight)
                    }

                    Text("A Mac reports these instead of \"Apple Virtual Machine 1\", and Apple's servers read them as one machine. The ECID is left alone: it is the one the disk was installed under. Changes apply the next time this Mac starts.")
                        .font(.system(size: 13)).foregroundStyle(Desk.dim)
                }
                .padding(17)
                .deskCard()
                .disabled(paused)

                DeskHeading("Apple Account")
                VStack(alignment: .leading, spacing: 12) {
                    Toggle(isOn: Binding(get: { AccountCompatibility.isAccepted }, set: { wantsAccount in
                        if wantsAccount { askingAboutAccount = true } else { AccountCompatibility.isAccepted = false }
                    })) {
                        Text("Sign in to iCloud inside this Mac").font(.system(size: 16))
                    }
                    Text(AccountCompatibility.isAccepted
                         ? "On. Apple's account services see this Mac as a real Mac. May breach Apple's terms and put the account at risk."
                         : "Off. iCloud, the App Store and Family Sharing will not sign in from inside this Mac.")
                        .font(.system(size: 13)).foregroundStyle(Desk.dim)
                    if AccountCompatibility.isAccepted {
                        Text("Changes apply the next time this Mac starts.").font(.system(size: 13)).foregroundStyle(Desk.dim)
                    }
                }
                .padding(17)
                .deskCard()

                if Device.fittingScreen.height != 1080 {
                    DeskHeading("Screen")
                    MacScreenSettings(mode: $mac.screenMode, pixels: mac.screen)
                        .disabled(paused)
                        .onChange(of: mac.screenMode) { save() }
                }

                DeskHeading("Storage")
                VStack(spacing: 11) {
                    HStack {
                        Text("\(ByteText.string(UInt64(max(mac.bytesUsed, 0)))) used").font(.system(size: 16))
                        Spacer()
                        Text("of \(ByteText.string(UInt64(max(mac.diskBytes, 0))))").font(.system(size: 16)).foregroundStyle(Desk.dim)
                    }
                    DeskBar(fraction: Double(mac.bytesUsed) / Double(max(mac.diskBytes, 1)))
                }
                .padding(17)
                .deskCard()

                DeskHeading("Manage")
                manage
            }
            .padding(.horizontal, 16)
            .padding(.bottom, 24)
            .deskColumn()
        }
        .background(Desk.page)
        .navigationTitle(mac.name)
        .navigationBarTitleDisplayMode(.inline)
        .onAppear(perform: checkSavedSettings)
        .onDisappear(perform: save)
        .sheet(isPresented: $askingAboutAccount) { accountSheet }
        .fileMover(isPresented: $movingExport, file: machines.lastExport) { result in
            switch result {
            case .success: machines.lastExport = nil
            case .failure(let error): machines.lastError = error.localizedDescription
            }
        }
        .confirmationDialog("Delete \(mac.name)?", isPresented: $confirmDelete, titleVisibility: .visible) {
            Button("Delete", role: .destructive) {
                machines.delete(mac.id)
                dismiss()
            }
        } message: {
            Text("Its disk is removed from this \(Device.name).")
        }
    }

    private func copyAudioTool(_ tool: URL) {
        let fm = FileManager.default
        let destination = Sharing.folder.appendingPathComponent(tool.lastPathComponent)
        do {
            try fm.createDirectory(at: Sharing.folder, withIntermediateDirectories: true)
            do {
                try fm.copyItem(at: tool, to: destination)
            } catch CocoaError.fileWriteFileExists {
                guard fm.contentsEqual(atPath: tool.path, andPath: destination.path) else {
                    audioToolMessage = "A different file named guest-audio-routing.sh is in Shared. Rename it in Files, then copy the tool again."
                    return
                }
            }
            audioToolMessage = "Audio tool is ready in Shared."
        } catch {
            audioToolMessage = "Couldn’t copy the audio tool. \(error.localizedDescription)"
        }
    }

    private var manage: some View {
        VStack(spacing: 0) {
            if let name = machines.exporting {
                VStack(alignment: .leading, spacing: 9) {
                    Text("Exporting \(name)… keep henge-ngx open").font(.system(size: 15))
                    DeskBar(fraction: machines.exported)
                }
                .padding(17)
            } else if SavedSession.hasSave(for: mac) {
                Text("Resume and shut down macOS before exporting. A disk export can’t include a paused session.")
                    .font(.system(size: 14)).foregroundStyle(Desk.dim)
                    .frame(maxWidth: .infinity, alignment: .leading)
                    .padding(17)
            } else {
                row("Export", symbol: "square.and.arrow.up", tint: Desk.accentLight) { machines.export(mac) }
                    .disabled(machines.importing != nil || Installer.shared.busy)
            }
            if let error = machines.lastError {
                Text(error).font(.system(size: 14)).foregroundStyle(Desk.bad)
                    .frame(maxWidth: .infinity, alignment: .leading)
                    .padding(17)
            }
            if let folder = machines.lastExport, machines.lastExportID == mac.id {
                divider
                VStack(alignment: .leading, spacing: 8) {
                    Text("Saved in Files, under henge-ngx, Exports, \(folder.lastPathComponent). Deleting henge-ngx deletes it too, so move it somewhere else first.")
                        .font(.system(size: 13)).foregroundStyle(Desk.dim)
                    Button("Move Out of henge-ngx…") { movingExport = true }
                        .font(.system(size: 15, weight: .semibold)).foregroundStyle(Desk.accentLight)
                }
                .padding(17)
                .frame(maxWidth: .infinity, alignment: .leading)
            }
            divider
            row("Delete this Mac", symbol: nil, tint: Desk.bad) { confirmDelete = true }
                .disabled(machines.exportingID == mac.id)
        }
        .deskCard()
    }

    private func identityField(title: String, text: Binding<String>, monospaced: Bool, placeholder: String? = nil) -> some View {
        VStack(alignment: .leading, spacing: 6) {
            Text(title).font(.system(size: 12)).foregroundStyle(Desk.dim)
            TextField(placeholder ?? title, text: text)
                .font(.system(size: 15, design: monospaced ? .monospaced : .default))
                .textInputAutocapitalization(.characters)
                .autocorrectionDisabled()
                .padding(.horizontal, 11)
                .padding(.vertical, 9)
                .background(Desk.raised.opacity(0.5), in: RoundedRectangle(cornerRadius: 9))
        }
    }

    private var divider: some View { Rectangle().fill(Desk.hairline).frame(height: 0.5) }

    private func row(_ title: String, symbol: String?, tint: Color, action: @escaping () -> Void) -> some View {
        Button(action: action) {
            HStack {
                Text(title).font(.system(size: 16)).foregroundStyle(tint)
                Spacer()
                if let symbol { Image(systemName: symbol).foregroundStyle(tint) }
            }
            .padding(.horizontal, 17)
            .padding(.vertical, 14)
            .contentShape(Rectangle())
        }
    }

    // Older versions allowed edits with a save present. Let the user put those settings back.
    private func checkSavedSettings() {
        if case .settingsMismatch(let reason) = SavedSession.check(mac) { repairSettings = reason }
        else { repairSettings = nil }
    }

    private func save() {
        if mac.name.isEmpty { mac.name = "Mac" }
        machines.update(mac)
        if repairSettings != nil { checkSavedSettings() }
    }
}

private struct MacScreenSettings: View {
    @Binding var mode: VirtualMac.ScreenMode
    let pixels: (width: Int, height: Int)

    var body: some View {
        VStack(alignment: .leading, spacing: 12) {
            if Device.isPad {
                let picker = Picker("Resolution", selection: $mode) {
                    Text("Retina · \(desktop(Device.retinaScreen))").tag(VirtualMac.ScreenMode.retina)
                    Text("More Space · \(desktop(VirtualMac.moreSpaceScreen))").tag(VirtualMac.ScreenMode.moreSpace)
                    Text("Performance").tag(VirtualMac.ScreenMode.performance)
                    Text("Fit this iPad").tag(VirtualMac.ScreenMode.fit)
                    Text("16:9").tag(VirtualMac.ScreenMode.wide)
                }
                .labelsHidden()
                .pickerStyle(.menu)
                ViewThatFits(in: .horizontal) {
                    HStack {
                        Text("Resolution").fixedSize()
                        Spacer()
                        picker.fixedSize()
                    }
                    picker
                }
            } else {
                Picker("Screen", selection: $mode) {
                    Text("Fit this \(Device.name)").tag(VirtualMac.ScreenMode.fit)
                    Text("16:9").tag(VirtualMac.ScreenMode.wide)
                }
                .pickerStyle(.segmented)
            }
            VStack(alignment: .leading, spacing: 4) {
                switch mode {
                case .retina:
                    Text("2× at the iPad’s native resolution for the sharpest text.")
                case .moreSpace:
                    Text("Fits more on screen at 2×. Text is smaller, and scaling can soften fine details. Uses more power than Retina.")
                case .performance:
                    Text("Renders about 30% fewer pixels than Fit this iPad.")
                case .fit, .wide:
                    EmptyView()
                }
                Text("\(String(pixels.width)) × \(String(pixels.height)) pixels. Changes apply the next time this Mac starts.")
            }
            .font(.footnote)
            .foregroundStyle(Desk.dim)
            .fixedSize(horizontal: false, vertical: true)
        }
        .frame(maxWidth: .infinity, alignment: .leading)
        .padding(17)
        .deskCard()
    }

    private func desktop(_ pixels: (width: Int, height: Int)) -> String {
        "\(pixels.width / 2) × \(pixels.height / 2)"
    }
}
