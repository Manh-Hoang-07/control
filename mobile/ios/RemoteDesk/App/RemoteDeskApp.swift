import SwiftUI
import UIKit

@main
struct RemoteDeskApp: App {
    @UIApplicationDelegateAdaptor(AppDelegate.self) private var appDelegate

    var body: some Scene {
        WindowGroup {
            ConnectView()
                .preferredColorScheme(.dark)
        }
    }
}

/// Khóa hướng màn hình: danh sách thiết bị chỉ hiện dọc, phiên điều khiển chỉ hiện ngang.
final class AppDelegate: NSObject, UIApplicationDelegate {
    static var orientationLock: UIInterfaceOrientationMask = .portrait

    func application(_ application: UIApplication,
                     supportedInterfaceOrientationsFor window: UIWindow?) -> UIInterfaceOrientationMask {
        Self.orientationLock
    }

    /// Đổi khóa hướng rồi yêu cầu hệ thống xoay ngay.
    static func lockOrientation(_ mask: UIInterfaceOrientationMask, rotateTo orientation: UIInterfaceOrientation) {
        orientationLock = mask
        if #available(iOS 16.0, *) {
            for case let scene as UIWindowScene in UIApplication.shared.connectedScenes {
                scene.windows.forEach { $0.rootViewController?.setNeedsUpdateOfSupportedInterfaceOrientations() }
                scene.requestGeometryUpdate(.iOS(interfaceOrientations: mask))
            }
        } else {
            UIDevice.current.setValue(orientation.rawValue, forKey: "orientation")
            UIViewController.attemptRotationToDeviceOrientation()
        }
    }
}

/// Trình bày SessionViewController bằng UIKit (không qua fullScreenCover của SwiftUI) để
/// prefersHomeIndicatorAutoHidden, hướng ngang và cử chỉ mép màn hình có hiệu lực.
enum SessionPresenter {
    /// Luôn gọi `onEnd` đúng một lần, kể cả khi không mở được màn hình điều khiển.
    static func present(_ config: SessionConfig, onEnd: @escaping (String) -> Void) {
        guard let root = UIApplication.shared.connectedScenes
            .compactMap({ $0 as? UIWindowScene })
            .flatMap({ $0.windows })
            .first(where: { $0.isKeyWindow })?.rootViewController else {
            onEnd("Lỗi: Không mở được màn hình điều khiển")
            return
        }
        var top = root
        while let presented = top.presentedViewController, !presented.isBeingDismissed { top = presented }

        AppDelegate.lockOrientation(.landscape, rotateTo: .landscapeRight)
        var finished = false
        var controller: SessionViewController?
        controller = SessionViewController(config: config) { reason in
            DispatchQueue.main.async {
                guard !finished else { return }
                finished = true
                AppDelegate.lockOrientation(.portrait, rotateTo: .portrait)
                // Chỉ báo "đã kết thúc" sau khi dismiss xong, để lần vào lại không bị chặn
                // bởi màn hình cũ đang đóng dở.
                if let controller, controller.presentingViewController != nil {
                    controller.dismiss(animated: true) { onEnd(reason) }
                } else {
                    onEnd(reason)
                }
                controller = nil
            }
        }
        controller!.modalPresentationCapturesStatusBarAppearance = true
        top.present(controller!, animated: true)
    }
}
