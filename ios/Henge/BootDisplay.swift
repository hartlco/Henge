import SwiftUI
import QuartzCore
import CoreGraphics

/// The Mac's screen, refreshed a few times a second: what its GPU draws once
/// macOS is up. Before that, the boot framebuffer, which only ever holds the
/// progress bar (a virtual Mac's firmware draws no logo into it), so the logo
/// over it is the app's own.
struct BootDisplay: View {
    let display: DisplayRouter
    let role: DisplayTargetSelection.Role
    /// The id this view's layer connects to the router under.
    var surface = UUID()
    var fillsPanel = false

    @State private var image: CGImage?
    @State private var gpuLive = false
    @State private var stopped = false
    @AppStorage("henge.matchScreenColors") private var matchScreenColors = true
    @AppStorage("henge.display.brightness") private var screenBrightness = 1.0

    var body: some View {
        ZStack {
            Color.black
            if !stopped {
                if !gpuLive {
                    if let image {
                        Image(decorative: image, scale: 1).resizable().interpolation(.medium).aspectRatio(contentMode: .fit)
                        if image.height > image.width {
                            Image(systemName: "apple.logo")
                                .font(.system(size: 44))
                                .foregroundStyle(.white)
                        }
                    } else {
                        Image(systemName: "apple.logo")
                            .font(.system(size: 44))
                            .foregroundStyle(.white)
                    }
                }
                // The boot picture is behind this layer, so it stays see-through until macOS draws.
                GPUScreen(display: display, role: role, surface: surface, fillsPanel: fillsPanel, opaque: fillsPanel && gpuLive,
                          matchScreenColors: matchScreenColors, brightness: screenBrightness)
                    .allowsHitTesting(false)
            }
        }
        .task {
            var generation = henge_vm_generation()
            // Keep watching the lifecycle after the GPU takes over. Removing
            // GPUScreen clears its last frame on both device and external screens.
            while !Task.isCancelled {
                let next = henge_vm_generation(), state = henge_vm_state()
                if next != generation {
                    generation = next
                    gpuLive = false
                    image = nil
                }
                if state == 2 || state == 3 {
                    stopped = true
                    image = nil
                    gpuLive = false
                } else if state == 1 && henge_vm_sleeping() == 0 {
                    stopped = false
                    if !gpuLive && henge_vm_gpu_frames() > 0 {
                        gpuLive = true
                        image = nil
                    }
                    if !gpuLive {
                        // Finding the progress bar can fault in guest memory.
                        // Wait for this read before scheduling another one.
                        let frame = await Task.detached(priority: .utility) { Self.snapshot() }.value
                        guard !Task.isCancelled else { return }
                        if let frame, henge_vm_generation() == generation, henge_vm_state() == 1,
                           henge_vm_sleeping() == 0, henge_vm_gpu_frames() == 0 {
                            image = frame
                        }
                    }
                }
                let slow = gpuLive || state == 2 || state == 4 || henge_vm_sleeping() != 0
                try? await Task.sleep(for: .milliseconds(slow ? 1000 : 250))
            }
        }
    }

    nonisolated static func snapshot() -> CGImage? {
        var px: UnsafePointer<UInt8>?
        var w: Int32 = 0, h: Int32 = 0, stride: Int32 = 0
        guard henge_vm_boot_display(&px, &w, &h, &stride) == 0, let px else { return nil }
        let bytes = Int(stride) * Int(h)
        // The bridge already copied the frame out of guest RAM. Let Core
        // Graphics keep that immutable allocation for the image's lifetime.
        guard let provider = CGDataProvider(dataInfo: nil, data: px, size: bytes, releaseData: { _, data, _ in
            henge_vm_free_display(data.assumingMemoryBound(to: UInt8.self))
        }) else {
            henge_vm_free_display(px)
            return nil
        }
        let info = CGBitmapInfo(rawValue: CGImageAlphaInfo.noneSkipFirst.rawValue | CGBitmapInfo.byteOrder32Little.rawValue)
        return CGImage(width: Int(w), height: Int(h), bitsPerComponent: 8, bitsPerPixel: 32, bytesPerRow: Int(stride),
                       space: CGColorSpaceCreateDeviceRGB(), bitmapInfo: info, provider: provider, decode: nil,
                       shouldInterpolate: true, intent: .defaultIntent)
    }
}

/// A layer the engine draws the Mac's frames into, with the GPU, without the main thread.
private struct GPUScreen: UIViewRepresentable {
    let display: DisplayRouter
    let role: DisplayTargetSelection.Role
    let surface: UUID
    let fillsPanel: Bool
    let opaque: Bool
    let matchScreenColors: Bool
    let brightness: Double
    private static let srgb = CGColorSpace(name: CGColorSpace.sRGB)

    final class Screen: UIView {
        override class var layerClass: AnyClass { CAMetalLayer.self }

        private let id: UUID
        private let display: DisplayRouter
        private let role: DisplayTargetSelection.Role
        private var attached = false
        private var lastSize: CGSize = .zero

        init(display: DisplayRouter, role: DisplayTargetSelection.Role, surface: UUID) {
            self.id = surface
            self.display = display
            self.role = role
            super.init(frame: .zero)
            backgroundColor = .clear
            isOpaque = false
            layer.isOpaque = false
        }

        required init?(coder: NSCoder) { fatalError("made in code") }

        override func didMoveToWindow() {
            super.didMoveToWindow()
            if window == nil { detach() } else { attachIfReady() }
        }

        override func layoutSubviews() {
            super.layoutSubviews()
            attachIfReady()
        }

        private func attachIfReady() {
            guard let window, bounds.width > 0, bounds.height > 0,
                  let metal = layer as? CAMetalLayer else { return }
            let scale = window.screen.nativeScale
            let scaleChanged = contentScaleFactor != scale
            if scaleChanged { contentScaleFactor = scale }
            if !attached {
                attached = true
                lastSize = bounds.size
                display.connect(id, layer: metal, role: role)
            } else if lastSize != bounds.size || scaleChanged {
                lastSize = bounds.size
                display.refresh(id)
            }
        }

        /// An opaque layer that fills the panel, with nothing on top, can reach the screen without iPadOS scaling it.
        /// The engine reads this when it is handed the layer, and then draws the pointer into the frame.
        func setOpaque(_ opaque: Bool) {
            guard layer.isOpaque != opaque else { return }
            isOpaque = opaque
            layer.isOpaque = opaque
            if attached { display.refresh(id) }
            // SwiftUI sets the new frame after this, so bounds here is still the old one.
            HengeLog.log("display", "Mac's layer \(opaque ? "opaque on the whole panel, pointer in the frame" : "see-through, pointer on top"), brightness \(alpha)")
        }

        func detach() {
            guard attached else { return }
            attached = false
            display.disconnect(id)
        }
    }

    private func configure(_ view: Screen) {
        let metalLayer = view.layer as! CAMetalLayer
        // A second aspect fit here would undo the full-panel alignment in MacDisplayLayout.
        metalLayer.contentsGravity = fillsPanel ? .resize : .resizeAspect
        // The guest's display profile is sRGB, and the presenter writes sRGB
        // values. A nil colorspace skips matching on wide-gamut iPad screens.
        metalLayer.colorspace = matchScreenColors ? Self.srgb : nil
        view.alpha = CGFloat(min(max(brightness, 0.4), 1))
        view.setOpaque(opaque)
    }

    func makeUIView(context: Context) -> Screen {
        if ProcessInfo.processInfo.environment["HV_COLOR_PROBE"] != nil {
            // What the screen itself is, for the colour probe (the engine logs the layer and the frames).
            let s = UIScreen.main
            let gamut = s.traitCollection.displayGamut == .P3 ? "P3" : s.traitCollection.displayGamut == .SRGB ? "sRGB" : "unspecified"
            HengeLog.log("colorprobe", "colorprobe: v=1 src=swift event=screen gamut=\(gamut) scale=\(s.scale) nativeScale=\(s.nativeScale) "
                       + "bounds=\(Int(s.bounds.width))x\(Int(s.bounds.height)) maxEDR=\(s.potentialEDRHeadroom) currentEDR=\(s.currentEDRHeadroom) "
                       + "brightness=\(String(format: "%.2f", s.brightness)) refreshHz=\(s.maximumFramesPerSecond)")
        }
        let view = Screen(display: display, role: role, surface: surface)
        configure(view)
        return view
    }
    func updateUIView(_ view: Screen, context: Context) { configure(view) }
    static func dismantleUIView(_ view: Screen, coordinator: ()) { view.detach() }
}
