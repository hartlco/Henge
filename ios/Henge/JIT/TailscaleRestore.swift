// SPDX-License-Identifier: GPL-2.0-or-later
import Darwin
import Foundation

/// A snapshot of the two tunnels used during JIT setup. Keep no addresses.
struct JITTunnels: Equatable {
    var localDevVPN = false
    var tailscale = false

    static var current: Self {
        var tunnels = Self()
        var list: UnsafeMutablePointer<ifaddrs>?
        guard getifaddrs(&list) == 0, let first = list else { return tunnels }
        defer { freeifaddrs(first) }
        for p in sequence(first: first, next: { $0.pointee.ifa_next }) {
            let item = p.pointee
            guard let address = item.ifa_addr else { continue }
            tunnels.observe(interface: String(cString: item.ifa_name), flags: item.ifa_flags, address: address)
        }
        return tunnels
    }

    mutating func observe(interface: String, flags: UInt32, address: UnsafePointer<sockaddr>) {
        guard flags & UInt32(IFF_UP) != 0, interface.hasPrefix("utun") else { return }
        switch Int32(address.pointee.sa_family) {
        case AF_INET:
            // LocalDevVPN assigns 10.7.1.1 and routes 10.7.0.0/16 to this device.
            let ip = address.withMemoryRebound(to: sockaddr_in.self, capacity: 1) {
                UInt32(bigEndian: $0.pointee.sin_addr.s_addr)
            }
            if ip >> 16 == 0x0a07 { localDevVPN = true }
        case AF_INET6:
            // Tailscale assigns fd7a:115c:a1e0::/48 even on IPv4-only networks.
            // Its IPv4 range (100.64.0.0/10) is also used by other VPNs.
            let ip = address.withMemoryRebound(to: sockaddr_in6.self, capacity: 1) { $0.pointee.sin6_addr }
            if withUnsafeBytes(of: ip, { $0.starts(with: [0xfd, 0x7a, 0x11, 0x5c, 0xa1, 0xe0]) }) {
                tailscale = true
            }
        default: break
        }
    }
}

/// One in-memory request per LocalDevVPN handoff. A canceled setup must never
/// reconnect Tailscale on an unrelated launch or a much later foreground event.
enum TailscaleRestore: Equatable {
    static let enabledKey = "henge.jit.restoreTailscale"
    static let shortcutName = "Henge Tailscale"
    static let shortcutURL: URL = {
        var url = URLComponents(string: "shortcuts://x-callback-url/run-shortcut")!
        url.queryItems = [
            URLQueryItem(name: "name", value: shortcutName),
            URLQueryItem(name: "x-success", value: "henge://tailscale/success"),
            URLQueryItem(name: "x-cancel", value: "henge://tailscale/cancel"),
            URLQueryItem(name: "x-error", value: "henge://tailscale/error")
        ]
        return url.url!
    }()

    case idle
    case waitingForJIT(until: ContinuousClock.Instant)
    case ready(until: ContinuousClock.Instant)
    case runningShortcut

    mutating func willConnect(enabled: Bool, tunnels: JITTunnels, now: ContinuousClock.Instant = .now) {
        // Leave time for the initial Developer Disk Image download in the walkthrough.
        self = enabled && tunnels.tailscale && !tunnels.localDevVPN
            ? .waitingForJIT(until: now + .seconds(600)) : .idle
    }

    mutating func helperFinished(detached: Bool) {
        guard case .waitingForJIT(let deadline) = self else { return }
        self = detached ? .ready(until: deadline) : .idle
    }

    mutating func takeShortcut(active: Bool, tunnels: @autoclosure () -> JITTunnels,
                               now: ContinuousClock.Instant = .now) -> URL? {
        guard case .ready(let deadline) = self, active else { return nil }
        // Do not displace a VPN the user selected while Henge was away.
        guard now < deadline, tunnels() == JITTunnels(localDevVPN: true) else {
            self = .idle
            return nil
        }
        self = .runningShortcut
        return Self.shortcutURL
    }

    /// Ignore all shortcut output, including any text appended to the callback URL.
    mutating func shortcutFailed(onReturn url: URL) -> Bool {
        guard self == .runningShortcut, url.scheme == "henge", url.host == "tailscale",
              ["/success", "/cancel", "/error"].contains(url.path) else { return false }
        self = .idle
        return url.path == "/error"
    }
}
