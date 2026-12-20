import CoreGraphics

@main
struct ArchDisplayTests {
    static func main() {
        let panel = CGSize(width: 1668, height: 2420)
        let screen = CGSize(width: 1210, height: 834)
        func check(_ view: CGSize, _ width: UInt32, _ height: UInt32, _ scale: UInt32,
                   bounds: CGSize = screen, native: CGSize = panel, retina: Bool = true, pad: Bool = true) {
            let mode = ArchDisplayLayout(view: view, screen: bounds, native: native, retina: retina, isPad: pad)
            guard let mode, mode.width == width, mode.height == height, mode.scale == scale else {
                fatalError("Expected \(width) × \(height) at \(scale)× for \(view), got \(String(describing: mode))")
            }
        }

        // Full screen, rotation, split view and keyboard use the same logical
        // units at both densities. nativeBounds stays in portrait.
        for (w, h) in [(1210, 834), (1376, 1032), (1366, 1024), (1133, 744), (1180, 820), (1024, 768)] {
            let native = CGSize(width: 2 * h, height: 2 * w)
            for (x, y) in [(w, h), (h, w)] {
                let full = CGSize(width: x, height: y)
                for (a, b) in [(x, y), (x / 2, y), (x, y - 408)] {
                    for scale: UInt32 in [1, 2] {
                        check(CGSize(width: a, height: b), UInt32(a), UInt32(b), scale,
                              bounds: full, native: native, retina: scale == 2)
                    }
                }
            }
        }

        // More Space can expose 1408 × 970 points on a 2420 × 1668 panel.
        let zoom = CGSize(width: 1408, height: 970)
        let portrait = CGSize(width: 970, height: 1408)
        check(zoom, 1408, 970, 1, bounds: zoom, retina: false)
        check(zoom, 1210, 834, 2, bounds: zoom)
        check(portrait, 834, 1210, 2, bounds: portrait)
        check(CGSize(width: 704, height: 485), 605, 417, 2, bounds: zoom)
        check(CGSize(width: 1210, height: 391), 1210, 391, 2)
        check(CGSize(width: 733.5, height: 801.25), 734, 801, 2)
        check(screen, 1210, 834, 1, native: .zero)
        check(screen, 1210, 834, 1, native: screen)
        check(CGSize(width: 400, height: 800), 864, 1728, 1, pad: false)
        check(CGSize(width: 3840, height: 2160), 1920, 1080, 2)
        check(CGSize(width: 2000, height: 5000), 819, 2048, 2)
        check(CGSize(width: 240, height: 480), 320, 640, 2)

        for bad: CGFloat in [0, -1, .nan, .infinity, -.infinity] {
            for size in [CGSize(width: bad, height: 800), CGSize(width: 800, height: bad)] {
                precondition(ArchDisplayLayout(view: size, screen: screen, native: panel, retina: true, isPad: true) == nil)
                check(screen, 1210, 834, 1, bounds: size)
                check(screen, 1210, 834, 1, native: size)
            }
        }
        print("Omarchy display sizing, Retina, rotation, Display Zoom, keyboard and limits passed")
    }
}
