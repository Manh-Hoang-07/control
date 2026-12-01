import Foundation

/// WebSocket tới signaling server (JSON). Xem docs/protocol.md.
/// Mọi callback được gọi trên main thread.
final class SignalingClient {
    var onMessage: (([String: Any]) -> Void)?
    var onClose: ((String?) -> Void)?

    private var task: URLSessionWebSocketTask?
    private let session = URLSession(configuration: .default)

    func connect(url: URL) {
        let task = session.webSocketTask(with: url)
        self.task = task
        task.resume()
        receive(task)
    }

    func send(_ object: [String: Any]) {
        guard let task,
              let data = try? JSONSerialization.data(withJSONObject: object),
              let text = String(data: data, encoding: .utf8) else { return }
        task.send(.string(text)) { _ in }
    }

    func close() {
        task?.cancel(with: .goingAway, reason: nil)
        task = nil
    }

    func sendAndClose(_ object: [String: Any]) {
        guard let currentTask = task,
              let data = try? JSONSerialization.data(withJSONObject: object),
              let text = String(data: data, encoding: .utf8) else {
            close()
            return
        }
        task = nil
        var closed = false
        let finishClose = {
            guard !closed else { return }
            closed = true
            currentTask.cancel(with: .goingAway, reason: nil)
        }
        currentTask.send(.string(text)) { _ in
            DispatchQueue.main.async { finishClose() }
        }
        DispatchQueue.main.asyncAfter(deadline: .now() + 0.15) {
            finishClose()
        }
    }

    private func receive(_ task: URLSessionWebSocketTask) {
        task.receive { [weak self] result in
            guard let self, self.task === task else { return }
            switch result {
            case .success(let message):
                var data: Data?
                switch message {
                case .string(let s): data = s.data(using: .utf8)
                case .data(let d): data = d
                @unknown default: break
                }
                if let data, let obj = try? JSONSerialization.jsonObject(with: data) as? [String: Any] {
                    DispatchQueue.main.async { self.onMessage?(obj) }
                }
                self.receive(task)
            case .failure(let error):
                DispatchQueue.main.async {
                    guard self.task === task else { return }
                    self.task = nil
                    self.onClose?(error.localizedDescription)
                }
            }
        }
    }
}
