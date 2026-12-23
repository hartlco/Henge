// SPDX-License-Identifier: GPL-2.0-or-later
import Darwin
import Foundation

@main
struct TailscaleRestoreTests {
    static func tunnels(_ address: String, on interface: String = "utun4", up: Bool = true) -> JITTunnels {
        var hints = addrinfo()
        hints.ai_flags = AI_NUMERICHOST
        var info: UnsafeMutablePointer<addrinfo>?
        precondition(getaddrinfo(address, nil, &hints, &info) == 0)
        defer { freeaddrinfo(info) }
        var result = JITTunnels()
        result.observe(interface: interface, flags: up ? UInt32(IFF_UP) : 0, address: info!.pointee.ai_addr)
        return result
    }

    static func main() {
        let local = JITTunnels(localDevVPN: true)
        let tail = JITTunnels(tailscale: true)
        let both = JITTunnels(localDevVPN: true, tailscale: true)
        let neither = JITTunnels()
        let address = "fd7a:115c:a1e0:1234::42"
        precondition(tunnels(address) == tail)
        precondition(tunnels(address, on: "en0") == neither)
        precondition(tunnels(address, up: false) == neither)
        precondition(tunnels("fd7a:115c:a1e1::42") == neither)
        precondition(tunnels("100.64.5.1") == neither)
        precondition(tunnels("10.7.1.1") == local)
        precondition(tunnels("10.7.1.1", on: "en0") == neither)
        precondition(tunnels("10.7.1.1", up: false) == neither)
        precondition(tunnels("10.8.1.1") == neither)

        let now = ContinuousClock.now
        var restore = TailscaleRestore.idle
        for (enabled, prior) in [(false, tail), (true, local), (true, neither), (true, both)] {
            restore.willConnect(enabled: enabled, tunnels: prior)
            restore.helperFinished(detached: true)
            precondition(restore.takeShortcut(active: true, tunnels: local) == nil)
        }

        // Returning from LocalDevVPN or seeing the debugger attach is too soon.
        restore.willConnect(enabled: true, tunnels: tail, now: now)
        precondition(restore.takeShortcut(active: true, tunnels: local) == nil)
        restore.helperFinished(detached: false)
        precondition(restore == .idle)

        // Never take over another VPN or reconnect after an abandoned setup.
        for current in [neither, tail, both] {
            restore.willConnect(enabled: true, tunnels: tail)
            restore.helperFinished(detached: true)
            precondition(restore.takeShortcut(active: true, tunnels: current) == nil)
            precondition(restore == .idle)
        }
        restore.willConnect(enabled: true, tunnels: tail, now: now)
        restore.helperFinished(detached: true)
        precondition(restore.takeShortcut(active: true, tunnels: local, now: now + .seconds(601)) == nil)
        precondition(restore == .idle)

        for result in ["success", "cancel", "error"] {
            restore.willConnect(enabled: true, tunnels: tail)
            restore.helperFinished(detached: true)
            precondition(restore.takeShortcut(active: false, tunnels: local) == nil)
            let url = restore.takeShortcut(active: true, tunnels: local)!
            precondition(url.scheme == "shortcuts" && url.host == "x-callback-url" && url.path == "/run-shortcut")
            let items = URLComponents(url: url, resolvingAgainstBaseURL: false)!.queryItems!
            precondition(items.count == 4 && items.contains(URLQueryItem(name: "name", value: "Henge Tailscale")))
            precondition(restore.takeShortcut(active: true, tunnels: local) == nil)
            precondition(!restore.shortcutFailed(onReturn: URL(string: "henge://")!))
            precondition(restore == .runningShortcut)
            let callback = items.first { $0.name == "x-" + result }!.value!
            precondition(callback == "henge://tailscale/" + result)
            let returned = URL(string: callback + "?result=ignored")!
            precondition(restore.shortcutFailed(onReturn: returned) == (result == "error"))
            precondition(restore == .idle)
            precondition(!restore.shortcutFailed(onReturn: returned))
            precondition(restore.takeShortcut(active: true, tunnels: local) == nil)
        }
        print("Tailscale detection, JIT handoff and Shortcuts callbacks passed")
    }
}
