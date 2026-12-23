import Foundation
import QuartzCore

private struct Contact {
    let id, phase, left, right, y: Int32
    let ms: UInt32
}

private var reports: [Contact] = []
func henge_vm_scroll_pair(_ id: Int32, _ phase: Int32, _ left: Int32, _ right: Int32, _ y: Int32, _ ms: UInt32) {
    reports.append(Contact(id: id, phase: phase, left: left, right: right, y: y, ms: ms))
}

@main
struct ScrollTests {
    private static func checkRelease(_ contacts: ArraySlice<Contact>, held: Bool = false) {
        let tail = Array(contacts.suffix(4))
        precondition(tail.map(\.phase) == [1, 1, 1, 2])
        let lastMove = tail[0]
        for sample in tail.dropFirst() {
            precondition(sample.id == lastMove.id && sample.left == lastMove.left &&
                         sample.right == lastMove.right && sample.y == lastMove.y)
        }
        precondition(tail[1].ms - lastMove.ms >= 49)
        precondition((19...21).contains(tail[2].ms - tail[1].ms))
        let liftDelay = tail[3].ms - tail[2].ms
        precondition(held ? liftDelay >= 30 : (9...11).contains(liftDelay))
    }

    static func testWheel() {
        var wheel = ScrollWheel()
        for i in 0..<3 {
            precondition(wheel.move(dx: 1, dy: 0, scale: 1, at: Double(i) / 120) == (0, 0))
        }
        precondition(wheel.move(dx: 1, dy: 4, scale: 1, at: 0.025) == (1, -1))
        for _ in 0..<1000 {
            precondition(wheel.move(dx: 80, dy: 160, scale: 1, at: 0.025) == (0, 0))
        }
        precondition(wheel.move(dx: 0, dy: 0, scale: 1, at: 0.07) == (0, 0))
        precondition(wheel.move(dx: -2, dy: -2, scale: 2, at: 0.075) == (-1, 1))
        precondition(wheel.move(dx: -2, dy: -2, scale: -2, at: 0.125) == (1, -1))

        wheel = ScrollWheel()
        precondition(wheel.move(dx: 3, dy: 0, scale: 1, at: 0) == (0, 0))
        precondition(wheel.move(dx: 1, dy: 4, scale: 1, at: 0.15) == (0, -1))
        precondition(wheel.move(dx: .nan, dy: .infinity, scale: 1, at: 0.16) == (0, 0))
        precondition(wheel.move(dx: 3, dy: 4, scale: 1, at: 0.17) == (1, 0))
        precondition(wheel.move(dx: 0, dy: -4, scale: 1, at: 0.20) == (0, 1))

        wheel = ScrollWheel()
        var steps = 0
        for i in 0..<120 {
            let (x, y) = wheel.move(dx: 0, dy: 200, scale: 1, at: Double(i) / 120)
            precondition(x == 0 && (y == 0 || y == -1))
            if y != 0 { steps += 1 }
        }
        precondition((20...24).contains(steps))
        print("Wheel: \(steps) one-notch steps for 120 samples in one second; burst, reversal, speed and idle reset passed")
    }

    private static func testPauseWithFingersDown() {
        var clock = 500.0
        let fingers = ScrollFingers(now: { clock })
        fingers.setGestureActive(true)
        fingers.move(dx: 0, dy: 90, at: clock)
        clock += 0.001
        fingers.tick()
        clock += 0.200
        fingers.tick()
        precondition(reports.map(\.phase) == [0, 1, 1, 1])
        precondition(reports.suffix(3).allSatisfy { $0.y == reports[1].y })

        // Even a long pause leaves the same fingers down, with no drift.
        clock += 2
        fingers.tick()
        precondition(reports.count == 4)
        fingers.move(dx: 0, dy: -12, at: clock)
        clock += 0.001
        fingers.tick()
        precondition(reports.count == 5 && reports[4].phase == 1)
        precondition(reports[4].id == reports[0].id && reports[4].y == reports[1].y - 12)

        // The pan ends after a pause while the main queue is still busy.
        clock += 0.300
        fingers.setGestureActive(false)
        fingers.tick()
        checkRelease(reports[...], held: true)
        precondition(reports.last!.ms == UInt32(clock * 1000))
        reports.removeAll()

        // A forced end (disconnect or session exit) also clears the hold.
        fingers.setGestureActive(true)
        fingers.end()
        fingers.move(dx: 40, dy: 0, at: clock)
        clock += 0.001
        fingers.tick()
        clock += 0.110
        fingers.tick()
        checkRelease(reports[...])
        reports.removeAll()
    }

    static func main() {
        testWheel()
        testPauseWithFingersDown()
        var clock = 100.0
        let fingers = ScrollFingers(now: { clock })
        // 30 Hz with a zero between samples is one slow swipe, even on a busy main queue.
        for i in 0..<30 {
            clock = 100 + Double(i) / 30
            fingers.move(dx: 0, dy: 34, at: clock)
            fingers.move(dx: 0, dy: 0, at: clock + 0.001)
            clock += 0.002
            fingers.tick()
        }
        clock += 0.110
        fingers.tick()
        precondition(reports.map(\.phase) == [0] + Array(repeating: Int32(1), count: 32) + [2])
        precondition(reports[30].y - reports[0].y == 1020)
        checkRelease(reports[...])

        // Both axes of each hardware sample arrive separately. At the edge the
        // guest sees a stationary pair before a lift, and a fresh pair before motion.
        reports.removeAll()
        for i in 0..<150 {
            clock = 200 + Double(i) / 120
            fingers.move(dx: 0, dy: 88, at: clock)
            fingers.move(dx: 12, dy: 0, at: clock)
            fingers.move(dx: 0, dy: 0, at: clock)
            clock += 0.001
            fingers.tick()
        }
        fingers.end(at: clock + 0.005)
        var previous: Contact?
        var moving = 0, grips = 0
        for report in reports {
            precondition(report.right - report.left == 1100 && (12...15).contains(report.id))
            if report.phase == 2 { previous = nil; continue }
            if report.phase == 0 { precondition(previous == nil); grips += 1 }
            if let p = previous {
                precondition(p.id == report.id && report.phase == 1 && (7...10).contains(report.ms - p.ms))
                let dx = report.left - p.left, dy = report.y - p.y
                precondition((0...12).contains(dx) && (0...88).contains(dy))
                if dx > 0 || dy > 0 { moving += 1 }
            }
            previous = report
        }
        precondition(previous == nil && grips > 1 && moving > 125)

        // A stalled main queue can deliver many callbacks at once with the same
        // profile timestamp. Limit the first frame and react immediately to a reversal.
        reports.removeAll()
        clock = 300
        for _ in 0..<100 { fingers.move(dx: 0, dy: 40, at: clock - 0.030) }
        clock += 0.001
        fingers.tick()
        precondition(reports.map(\.phase) == [0, 1])
        let burstTravel = reports[1].y - reports[0].y
        precondition((119...121).contains(burstTravel))
        clock += 0.010
        fingers.move(dx: 0, dy: -20, at: clock)
        fingers.tick()
        precondition(reports.count == 3 && reports[2].y - reports[1].y == -20)
        // No old movement is paid out after the reversal or on a delayed wake.
        clock += 0.012
        fingers.move(dx: 0, dy: 800, at: clock)
        clock += 0.150
        fingers.tick()
        precondition(reports.map(\.phase) == [0, 1, 1, 1, 1, 2])
        checkRelease(reports[...])

        // A fast final movement followed immediately by an axis reset used
        // to lift at the movement timestamp, even after 100 ms of silence.
        reports.removeAll()
        clock = 400
        fingers.move(dx: 0, dy: 120, at: clock)
        fingers.move(dx: 0, dy: 0, at: clock)
        clock += 0.001
        fingers.tick()
        clock = 400.051
        fingers.tick()
        precondition(reports.map(\.phase) == [0, 1, 1])
        clock = 400.071
        fingers.tick()
        precondition(reports.map(\.phase) == [0, 1, 1, 1])
        // The next swipe arrives before a delayed lift timer gets to run.
        clock = 400.100
        fingers.move(dx: 0, dy: -60, at: clock - 0.020)
        checkRelease(reports[...])
        clock += 0.001
        fingers.tick()
        precondition(reports.count == 7 && reports[5].phase == 0 && reports[5].id != reports[4].id)
        precondition(reports[5].ms > reports[4].ms + 1 && reports[6].y - reports[5].y == -60)
        fingers.end()

        // Drive the real one-shot main-queue timer through motion, lift, and restart.
        reports.removeAll()
        let live = ScrollFingers()
        for _ in 0..<2 {
            live.move(dx: 16, dy: 0, at: CACurrentMediaTime())
            RunLoop.main.run(until: Date(timeIntervalSinceNow: 0.18))
        }
        precondition(reports.map(\.phase) == [0, 1, 1, 1, 2, 0, 1, 1, 1, 2])
        checkRelease(reports.prefix(5))
        checkRelease(reports.suffix(5))
        print("One gesture at 30 Hz; 150 two-axis samples at 120 Hz; burst travel \(burstTravel) units; reversal, stationary release, delayed delivery and timer restart passed")
    }
}
