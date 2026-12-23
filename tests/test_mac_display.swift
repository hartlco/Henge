import SwiftUI

// Supply the physical panel and iPadOS desktop independently, as Display Zoom does.
enum Device {
    static var isPad = true
    static var screenSize = CGSize(width: 1408, height: 970)
    static var retinaScreen = (width: 2420, height: 1668)
    static let performanceScreen = (width: 1600, height: 1104)
    static let fittingScreen = (width: 1920, height: 1320)
    static let marketingName = "iPad"
    static let chipName: String? = nil
    static func snappedModelIdentifier(forOS: String?) -> String { "iPad17,1" }
}

enum Machines {
    static func directory(for id: UUID) -> URL { fatalError("Unexpected disk access") }
}

@main
struct MacDisplayTests {
    static func main() throws {
        var mac = VirtualMac(name: "Display test", ecid: 1, seed: 1, ramMB: 4096, diskBytes: 0)
        func layout(_ size: CGSize = Device.screenSize, zoomed: Bool = false,
                    typing: Bool = false, insets: EdgeInsets = EdgeInsets()) -> MacDisplayLayout {
            MacDisplayLayout(full: size, insets: insets, zoomed: zoomed, typing: typing,
                             centre: CGPoint(x: 0.5, y: 0.5), mac: mac)
        }
        func checkPanel() {
            let result = layout()
            precondition(result.fillsPanel && result.screen == CGRect(origin: .zero, size: Device.screenSize))
            precondition(result.touch == result.screen)
        }
        func reloaded() throws -> VirtualMac {
            try JSONDecoder().decode(VirtualMac.self, from: JSONEncoder().encode(mac))
        }

        precondition(mac.screenMode == .wide && mac.screen == (1920, 1080))
        // A pre-existing machine has a Retina flag and no More Space field.
        mac.retina = true
        mac = try reloaded()
        precondition(mac.screenMode == .retina && mac.screen == (2420, 1668))
        checkPanel()
        precondition(!layout(zoomed: true).fillsPanel && !layout(typing: true).fillsPanel)
        precondition(!layout(insets: EdgeInsets(top: 0, leading: 8, bottom: 0, trailing: 8)).fillsPanel)
        let window = layout(CGSize(width: 1100, height: 700))
        precondition(!window.fillsPanel && abs(window.screen.width / window.screen.height - mac.aspect) < 1e-8)
        precondition(!layout(CGSize(width: 970, height: 1408)).fillsPanel)

        mac.screenMode = .fit
        precondition(mac.screen == Device.fittingScreen && !mac.isRetina && !layout().fillsPanel)
        mac.screenMode = .moreSpace
        mac = try reloaded()
        precondition(mac.screenMode == .moreSpace && mac.isRetina && mac.screen == (2816, 1940))
        checkPanel()
        Device.screenSize = CGSize(width: 1210, height: 834)
        precondition(mac.screen == (2816, 1940))
        checkPanel()
        Device.isPad = false
        precondition(!mac.isRetina && mac.screen == Device.fittingScreen && !layout().fillsPanel)
        Device.isPad = true
        Device.retinaScreen = (2752, 2064)
        Device.screenSize = CGSize(width: 1376, height: 1032)
        precondition(mac.screen == (2816, 2112))
        checkPanel()
        mac.screenMode = .retina
        mac = try reloaded()
        precondition(mac.screen == Device.retinaScreen && mac.retinaMoreSpace == nil)
        checkPanel()
        mac.screenMode = .performance
        precondition(mac.screenMode == .performance && mac.screen == Device.performanceScreen && !mac.isRetina)
        mac.screenMode = .wide
        precondition(mac.screen == (1920, 1080) && !mac.isRetina)
        print("Mac display modes, persistence, full-panel alignment and window fitting passed")
    }
}
