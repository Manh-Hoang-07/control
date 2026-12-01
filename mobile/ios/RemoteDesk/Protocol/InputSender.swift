import Foundation
import WebRTC

/// Mã hóa và gửi message điều khiển nhị phân qua DataChannel. Xem docs/protocol.md.
final class InputSender {
    enum MsgType: UInt8 {
        case mouseAbs = 0x01
        case mouseButton = 0x03
        case mouseWheel = 0x04
        case key = 0x05
        case text = 0x06
        case releaseAll = 0x07
    }

    enum Button: UInt8 {
        case left = 0, right = 1, middle = 2
    }

    private var motion: RTCDataChannel?
    private var events: RTCDataChannel?
    private var seqs: [UInt8: UInt16] = [:]
    private var lastMotion: Data?
    private let lock = NSLock()

    func attach(motion: RTCDataChannel, events: RTCDataChannel) {
        lock.lock()
        self.motion = motion
        self.events = events
        lock.unlock()
    }

    func detach() {
        releaseAll()
        lock.lock()
        motion = nil
        events = nil
        lock.unlock()
    }

    // MARK: - API

    func mouseAbs(x: Double, y: Double) {
        let data = make(.mouseAbs, u16(x) + u16(y))
        lock.lock()
        lastMotion = data
        lock.unlock()
        send(data, reliable: false)
    }

    func mouseButton(_ button: Button, down: Bool) {
        // Kênh motion không đảm bảo thứ tự/độ tin cậy: gửi lại vị trí mới nhất qua kênh tin cậy
        // ngay trước nút chuột để click luôn rơi đúng chỗ (host bỏ qua nếu đã áp dụng vị trí đó).
        lock.lock()
        let pos = lastMotion
        lock.unlock()
        if let pos { send(pos, reliable: true) }
        send(make(.mouseButton, [button.rawValue, down ? 1 : 0]), reliable: true)
    }

    func click(_ button: Button) {
        mouseButton(button, down: true)
        mouseButton(button, down: false)
    }

    /// Đơn vị WHEEL_DELTA (120 = 1 nấc). dy > 0 = cuộn lên.
    func wheel(dx: Int, dy: Int) {
        send(make(.mouseWheel, i16(dx) + i16(dy)), reliable: true)
    }

    func key(_ scancode: UInt16, down: Bool) {
        send(make(.key, le16(scancode) + [down ? 1 : 0]), reliable: true)
    }

    func tapKey(_ scancode: UInt16) {
        key(scancode, down: true)
        key(scancode, down: false)
    }

    func text(_ string: String) {
        guard !string.isEmpty else { return }
        send(make(.text, Array(string.utf8)), reliable: true)
    }

    func releaseAll() {
        send(make(.releaseAll, []), reliable: true)
    }

    // MARK: - mã hóa

    private func make(_ type: MsgType, _ payload: [UInt8]) -> Data {
        lock.lock()
        let seq = (seqs[type.rawValue] ?? 0) &+ 1
        seqs[type.rawValue] = seq
        lock.unlock()
        var bytes: [UInt8] = [type.rawValue, 0]
        bytes += le16(seq)
        bytes += payload
        return Data(bytes)
    }

    private func send(_ data: Data, reliable: Bool) {
        lock.lock()
        let channel = reliable ? events : motion
        lock.unlock()
        guard let channel, channel.readyState == .open else { return }
        channel.sendData(RTCDataBuffer(data: data, isBinary: true))
    }

    private func le16(_ v: UInt16) -> [UInt8] { [UInt8(v & 0xFF), UInt8(v >> 8)] }
    private func u16(_ f: Double) -> [UInt8] { le16(UInt16(max(0, min(65535, (f * 65535).rounded())))) }
    private func i16(_ v: Int) -> [UInt8] { le16(UInt16(bitPattern: Int16(clamping: v))) }
}
