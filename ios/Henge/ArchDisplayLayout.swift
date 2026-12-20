import CoreGraphics

/// Wayland sizes windows and pointer motion in logical pixels. The output
/// scale determines the backing buffer size requested from applications.
struct ArchDisplayLayout: Equatable {
    let width: UInt32
    let height: UInt32
    let scale: UInt32

    init?(view: CGSize, screen: CGSize, native: CGSize, retina: Bool, isPad: Bool) {
        guard Self.valid(view) else { return nil }
        var points = view
        var density: UInt32 = 1
        if isPad && retina && Self.valid(screen) && Self.valid(native) {
            // nativeBounds is portrait-oriented even in landscape. Derive
            // both ratios so Display Zoom still uses the panel's exact pixels.
            let long = max(native.width, native.height), short = min(native.width, native.height)
            let landscape = screen.width > screen.height
            let x = (landscape ? long : short) / screen.width
            let y = (landscape ? short : long) / screen.height
            if min(x, y) > 1 {
                density = 2
                points = CGSize(width: (view.width * x / 2).rounded(),
                                height: (view.height * y / 2).rounded())
            }
        }
        guard Self.valid(points) else { return nil }
        // Keep the phone's larger virtual desktop. iPad windows follow
        // their own bounds, including split view and keyboard changes.
        let minimum: CGFloat = isPad ? 320 : 864
        let w = points.width, h = points.height
        let fit = min(max(1, minimum / min(w, h)), 2048 / max(w, h), sqrt(2_073_600 / (w * h)))
        guard fit.isFinite, fit > 0 else { return nil }
        width = UInt32(max(320, floor(w * fit)))
        height = UInt32(max(320, floor(h * fit)))
        scale = density
    }

    private static func valid(_ size: CGSize) -> Bool {
        size.width.isFinite && size.height.isFinite && min(size.width, size.height) > 0
    }
}
