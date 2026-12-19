/// GameController's Y axis points up. Carry subpixel motion between
/// reports, but never let a bad sample poison the next valid movement.
struct PhysicalMouseMotion {
    private var restX: Float = 0, restY: Float = 0

    mutating func move(_ dx: Float, _ dy: Float, speed: Float) -> (Int32, Int32)? {
        let x = restX + dx * speed, y = restY - dy * speed
        // GameController can report NaN during a pointer lock transition.
        // Reject nonfinite or implausibly large deltas before converting
        // to integers or accumulating steps for click steadying.
        guard abs(x) <= Float(Int16.max), abs(y) <= Float(Int16.max) else { return nil }
        let stepX = x.rounded(), stepY = y.rounded()
        restX = x - stepX
        restY = y - stepY
        guard stepX != 0 || stepY != 0 else { return nil }
        return (Int32(stepX), Int32(stepY))
    }
}
