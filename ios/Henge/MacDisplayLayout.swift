import SwiftUI

/// Where everything goes, in points from the device's top left corner.
struct MacDisplayLayout {
    let screen: CGRect
    let touch: CGRect     // what is a trackpad besides the pad itself
    let fillsPanel: Bool
    let fillsPhone: Bool
    let toolsY: CGFloat
    let pad: CGRect
    let insets: EdgeInsets
    var barY: CGFloat?    // where the controls go in the space beside the screen, if it has room for them

    var shown: CGSize {
        CGSize(width: min(touch.width / max(screen.width, 1), 1), height: min(touch.height / max(screen.height, 1), 1))
    }

    init(full: CGSize, insets: EdgeInsets, zoomed: Bool, typing: Bool, centre: CGPoint, mac: VirtualMac) {
        let landscape = full.width > full.height
        let aspect = mac.aspect
        self.insets = insets
        let big = full.height >= 600 // an iPad on its side, or a window on one
        // Display Zoom rounds each axis independently. Fitting 2420 × 1668 into
        // 1408 × 970 would inset each edge by 0.34 pt and resample the desktop.
        // Only absorb rounding on the full panel, never in a window or while zoomed.
        fillsPanel = mac.isRetina && landscape && big && !zoomed && !typing &&
            insets.leading == 0 && insets.trailing == 0 && full == Device.screenSize &&
            abs(full.width / aspect - full.height) < 1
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
            let height = fillsPanel ? full.height : max(min(room, (full.width - side) / aspect), 200)
            let width = fillsPanel ? full.width : height * aspect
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
