import CoreGraphics

/// iPadOS decides whether to grant a requested lock. Exactly one source
/// owns the physical pointer at a time, including during a window resize.
enum ArchPointer: String {
    case inactive, absolute, relative

    static func mode(active: Bool, isPad: Bool, locked: Bool) -> Self {
        guard active else { return .inactive }
        return isPad && !locked ? .absolute : .relative
    }

    /// Metal fills the view. The boot console and the software desktop
    /// are aspect fitted. Clamp drags even when they leave the view.
    static func position(_ point: CGPoint, in bounds: CGRect, metal: Bool) -> CGPoint? {
        guard bounds.width > 0, bounds.height > 0, bounds.width.isFinite, bounds.height.isFinite,
              bounds.minX.isFinite, bounds.minY.isFinite,
              point.x.isFinite, point.y.isFinite else { return nil }
        var rect = bounds
        if !metal {
            let scale = min(bounds.width / 1280, bounds.height / 864)
            let w = 1280 * scale, h = 864 * scale
            rect = CGRect(x: bounds.midX - w / 2, y: bounds.midY - h / 2, width: w, height: h)
        }
        return CGPoint(x: min(1, max(0, (point.x - rect.minX) / rect.width)),
                       y: min(1, max(0, (point.y - rect.minY) / rect.height)))
    }
}
