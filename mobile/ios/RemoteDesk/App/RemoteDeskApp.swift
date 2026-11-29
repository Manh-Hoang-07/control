import SwiftUI

@main
struct RemoteDeskApp: App {
    var body: some Scene {
        WindowGroup {
            ConnectView()
                .preferredColorScheme(.dark)
        }
    }
}
