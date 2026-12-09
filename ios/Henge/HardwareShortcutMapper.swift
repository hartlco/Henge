import Foundation

/// Sends Command in place of Control (or Option, by choice) for selected shortcuts on a physical keyboard.
struct HardwareShortcutMapper {
    /// The key held for these shortcuts in place of Command.
    enum Modifier: String, CaseIterable {
        case control, option

        static let defaultsKey = "henge.keyboard.shortcutModifier"

        /// The choice in Settings; Control unless Option was picked.
        static func chosen(in defaults: UserDefaults = .standard) -> Modifier {
            defaults.string(forKey: defaultsKey).flatMap(Modifier.init(rawValue:)) ?? .control
        }

        var name: String { self == .control ? "Control" : "Option" }

        /// Its left and right keys.
        var keys: [UInt8] { self == .control ? [0xe0, 0xe4] : [0xe2, 0xe6] }
    }

    enum Shortcut: UInt8 {
        case appSwitcher = 0x2b
        case quit = 0x14
        case spotlight = 0x2c

        var defaultsKey: String {
            switch self {
            case .appSwitcher: "henge.keyboard.controlTab"
            case .quit: "henge.keyboard.controlQ"
            case .spotlight: "henge.keyboard.controlSpace"
            }
        }
    }

    /// The old switch covered Tab and Q together. Keep that choice for both.
    static func migrateSettings(in defaults: UserDefaults = .standard) {
        let oldKey = "henge.keyboard.controlMacShortcuts"
        guard defaults.object(forKey: oldKey) != nil else { return }
        for shortcut in [Shortcut.appSwitcher, .quit] where defaults.object(forKey: shortcut.defaultsKey) == nil {
            defaults.set(defaults.bool(forKey: oldKey), forKey: shortcut.defaultsKey)
        }
        defaults.removeObject(forKey: oldKey)
    }

    struct KeyEvent: Equatable {
        let usage: UInt8
        let down: Bool
    }

    private static let leftCommand: UInt8 = 0xe3
    private static let rightCommand: UInt8 = 0xe7
    /// Control and Option, left and right.
    private static let controlAndOption: Set<UInt8> = [0xe0, 0xe4, 0xe2, 0xe6]

    private var activeShortcut: Shortcut?
    /// The key the active shortcut was started with: a change in Settings mid-chord waits for the next one.
    private var activeModifier = Modifier.control
    private var physical: Set<UInt8> = []
    private var guest: Set<UInt8> = []

    var hasHeldKey: Bool { physical.contains { $0 < 0xe0 } }

    private func held(_ modifier: Modifier) -> Bool { modifier.keys.contains { physical.contains($0) } }

    private mutating func send(_ usage: UInt8, _ down: Bool, into events: inout [KeyEvent]) {
        let changed = down ? guest.insert(usage).inserted : guest.remove(usage) != nil
        if changed { events.append(KeyEvent(usage: usage, down: down)) }
    }

    private mutating func endMapping(into events: inout [KeyEvent]) {
        activeShortcut = nil
        if !physical.contains(Self.leftCommand) { send(Self.leftCommand, false, into: &events) }
        for key in activeModifier.keys where physical.contains(key) {
            send(key, true, into: &events)
        }
    }

    /// `modifier` is the key that stands in for Command (Settings, Keyboard); it is read when a shortcut starts.
    mutating func event(_ usage: UInt8, down: Bool, modifier: Modifier = .control, enabled: (Shortcut) -> Bool) -> [KeyEvent] {
        var events: [KeyEvent] = []
        let changed = down ? physical.insert(usage).inserted : physical.remove(usage) != nil
        guard changed else { return events }

        if activeShortcut != nil, activeModifier.keys.contains(usage) {
            if !held(activeModifier) { endMapping(into: &events) }
            return events
        }

        // Let the next key see Control (or Option) again, even if the shortcut key is still down.
        if down, let activeShortcut, usage < 0xe0, usage != activeShortcut.rawValue {
            endMapping(into: &events)
        }

        // Only the chosen key: not with Command, nor with the other of Control and Option.
        let noOtherModifier = physical.isDisjoint(with: controlAndOptionAndCommand(besides: modifier))
        let noOtherKey = !physical.contains { $0 < 0xe0 && $0 != usage }
        let noShift = physical.isDisjoint(with: [0xe1, 0xe5])
        if down, activeShortcut == nil, held(modifier), noOtherModifier, noOtherKey,
           let shortcut = Shortcut(rawValue: usage), shortcut == .appSwitcher || noShift, enabled(shortcut) {
            for key in modifier.keys { send(key, false, into: &events) }
            activeShortcut = shortcut
            activeModifier = modifier
            send(Self.leftCommand, true, into: &events)
        }

        // Releasing the physical Command doesn't lift the Command held by the shortcut.
        if usage != Self.leftCommand || down || activeShortcut == nil {
            send(usage, down, into: &events)
        }
        // Leave Command down between Tab presses so the app switcher stays open.
        if !down, let activeShortcut, activeShortcut != .appSwitcher, usage == activeShortcut.rawValue {
            endMapping(into: &events)
        }
        return events
    }

    private func controlAndOptionAndCommand(besides modifier: Modifier) -> Set<UInt8> {
        Self.controlAndOption.subtracting(modifier.keys).union([Self.leftCommand, Self.rightCommand])
    }

    mutating func releaseAll() -> [KeyEvent] {
        let releases = guest.sorted { a, b in
            let am = a >= 0xe0, bm = b >= 0xe0
            return am != bm ? !am : a < b
        }.map { KeyEvent(usage: $0, down: false) }
        physical.removeAll()
        guest.removeAll()
        activeShortcut = nil
        return releases
    }
}
