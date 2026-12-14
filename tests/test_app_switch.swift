import Foundation

@main
struct TestAppSwitch {
    static func main() {
        var scene = AppSwitch()
        let inactive = scene.leave(10)
        let first = scene.save(10)!
        precondition(inactive === first && scene.save(10) == nil)
        precondition(first.isCurrent(10) && !first.cancelSave && !first.isCurrent(11))

        let writing = DispatchSemaphore(value: 0)
        let returned = DispatchSemaphore(value: 0)
        let done = DispatchSemaphore(value: 0)
        let queue = DispatchQueue(label: "save")
        queue.async {
            writing.signal()
            returned.wait()
            precondition(first.cancelSave)
            done.signal()
        }
        writing.wait()
        let resume = scene.returnToApp(10)
        returned.signal()
        precondition(done.wait(timeout: .now() + 2) == .success)
        precondition(resume.isCurrent(10) && !first.isCurrent(10))

        // The app goes back out while the cancelled write drains. Its queued
        // continue is now stale. The new background save is independent.
        let second = scene.save(10)!
        precondition(!resume.isCurrent(10) && second.isCurrent(10))
        first.expire()
        precondition(!second.cancelSave)
        second.expire()
        precondition(second.cancelSave && second.isCurrent(10)) // still pause safely
        let again = scene.returnToApp(10)
        scene.pauseAndRelease()
        precondition(!again.isCurrent(10))
        let third = scene.save(10)!
        let another = scene.save(11)!
        precondition(!third.isCurrent(10) && third.cancelSave && another.isCurrent(11))
        third.expire()
        precondition(!another.cancelSave)
        for _ in 0..<1_000 {
            let foreground = scene.returnToApp(11)
            let pending = scene.save(11)!
            precondition(!foreground.isCurrent(11) && pending.isCurrent(11) && !pending.cancelSave)
        }
        print("App switches, background expiration and explicit Pause passed")
    }
}
