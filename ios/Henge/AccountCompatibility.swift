import SwiftUI

/// Apple Account compatibility: the engine answers Apple's account, activation and cloud
/// services as a real Mac instead of a virtual one, which is the only thing that makes
/// iCloud sign-in and Family Sharing work inside a Mac.
///
/// It works by replacing one instruction in XNU's `vmm-present` handler. That handler is
/// recognised by its exact instruction shape and by the kernel's own Darwin version string,
/// and only three kernel builds are named, so on any other macOS build the replacement is
/// simply not made and the account path stops working without saying so.
///
/// Apple can read it as a terms violation and suspend the account that signs in. It is off
/// until a person has read that and accepted it, and nothing else in the app turns it on.
enum AccountCompatibility {
    private static let key = "henge.accountCompatibility"

    /// The wording the person accepts. It has to name the account-ban risk: that is the
    /// consequence, and it belongs where the choice is made rather than in a footnote.
    static let warning = """
    A Mac made by henge-ngx reports itself to Apple as a virtual machine. Apple's account \
    services refuse to sign in from one, so to use iCloud, the App Store or Family Sharing \
    inside this Mac, henge-ngx has to answer those services as if it were a real Mac.

    That answer is a deliberate override of a signal macOS relies on. It is matched to three \
    specific macOS versions and will stop working without warning on any other one.

    Apple may treat this as a breach of the macOS and Apple Account terms and can suspend or \
    permanently disable the Apple Account you sign in with. Do not use an account you cannot \
    afford to lose.

    This Mac keeps its own identity, generated from its own ECID. Nothing here reads or reuses \
    this device's serial number, Apple Account, iCloud data or Keychain, so a lockout inside \
    the Mac does not affect the Apple Account signed in on this \(Device.name).
    """

    static var isAccepted: Bool {
        get { UserDefaults.standard.bool(forKey: key) }
        set { UserDefaults.standard.set(newValue, forKey: key) }
    }

    /// What the engine reads for the next boot. Off unless the warning was accepted.
    static var engineFlag: Int32 { isAccepted ? 1 : 0 }
}

/// The acknowledgement itself. Turning the feature on goes through this, and cancelling
/// leaves it off.
struct AccountCompatibilitySheet: View {
    @Environment(\.dismiss) private var dismiss
    var onAccept: () -> Void

    var body: some View {
        NavigationStack {
            ScrollView {
                VStack(alignment: .leading, spacing: 16) {
                    Label("This can get your Apple Account banned", systemImage: "exclamationmark.triangle.fill")
                        .font(.system(size: 17, weight: .semibold))
                        .foregroundStyle(.orange)
                    Text(AccountCompatibility.warning)
                        .font(.system(size: 15))
                        .fixedSize(horizontal: false, vertical: true)
                }
                .padding(20)
                .frame(maxWidth: .infinity, alignment: .leading)
            }
            .navigationTitle("Apple Account compatibility")
            .navigationBarTitleDisplayMode(.inline)
            .safeAreaInset(edge: .bottom) {
                VStack(spacing: 10) {
                    Button {
                        AccountCompatibility.isAccepted = true
                        onAccept()
                        dismiss()
                    } label: {
                        Text("I understand, turn it on").frame(maxWidth: .infinity)
                    }
                    .buttonStyle(.borderedProminent)
                    Button("Cancel") { dismiss() }
                }
                .padding(20)
                .background(.bar)
            }
        }
    }
}
