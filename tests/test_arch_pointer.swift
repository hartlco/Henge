import CoreGraphics

@main
struct ArchPointerTests {
    static func main() {
        for pad in [false, true] {
            for locked in [false, true] {
                precondition(ArchPointer.mode(active: false, isPad: pad, locked: locked) == .inactive)
                let active = ArchPointer.mode(active: true, isPad: pad, locked: locked)
                precondition(active == (pad && !locked ? .absolute : .relative))
            }
        }

        func check(_ view: CGRect, _ metal: Bool, _ x: CGFloat, _ y: CGFloat, _ u: CGFloat, _ v: CGFloat) {
            let point = ArchPointer.position(CGPoint(x: x, y: y), in: view, metal: metal)
            guard let point, abs(point.x - u) < 1e-8, abs(point.y - v) < 1e-8 else {
                fatalError("Expected (\(u), \(v)) at (\(x), \(y)) in \(view), got \(String(describing: point))")
            }
        }

        // Full screen, portrait, a narrower window, and a raised keyboard.
        for (width, height) in [(1376, 1032), (1032, 1376), (1210, 834), (733, 975), (1408, 970), (1376, 508)] {
            let view = CGRect(x: 0, y: 0, width: width, height: height)
            check(view, true, 0, 0, 0, 0)
            check(view, true, view.width, view.height, 1, 1)
            check(view, true, view.width * 0.125, view.height * 0.875, 0.125, 0.875)
            check(view, true, -12, view.maxY + 9, 0, 1)
            check(view, true, view.maxX + 9, -12, 1, 0)
        }
        // Console and software output are centered and aspect fitted.
        let tall = CGRect(x: 40, y: 30, width: 640, height: 800)
        check(tall, false, 360, 430, 0.5, 0.5)
        check(tall, false, 200, 214, 0.25, 0)
        check(tall, false, 520, 646, 0.75, 1)
        check(tall, false, 360, 820, 0.5, 1)
        let wide = CGRect(x: 10, y: 15, width: 1600, height: 864)
        check(wide, false, 100, 447, 0, 0.5)
        check(wide, false, 490, 663, 0.25, 0.75)
        check(wide, false, 1540, 447, 1, 0.5)
        precondition(ArchPointer.position(.zero, in: .zero, metal: true) == nil)
        precondition(ArchPointer.position(.zero, in: .null, metal: false) == nil)
        precondition(ArchPointer.position(CGPoint(x: CGFloat.nan, y: 1), in: wide, metal: true) == nil)
        precondition(ArchPointer.position(CGPoint(x: 2, y: CGFloat.infinity), in: tall, metal: false) == nil)

        var motion = PhysicalMouseMotion()
        precondition(motion.move(0.2, 0.3, speed: 1) == nil)
        for bad in [Float.nan, .infinity, -.infinity, .greatestFiniteMagnitude, -32768] {
            precondition(motion.move(bad, 4, speed: 1) == nil)
            precondition(motion.move(4, bad, speed: 1) == nil)
        }
        let carry = motion.move(0.35, 0.25, speed: 1)
        precondition(carry?.0 == 1 && carry?.1 == -1)
        motion = PhysicalMouseMotion()
        let step = motion.move(-5, 2, speed: 2)
        precondition(step?.0 == -10 && step?.1 == -4)
        print("PASS: Omarchy pointer lock, screen mapping, edge drags and raw motion")
    }
}
