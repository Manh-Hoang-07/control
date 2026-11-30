import Foundation
import UIKit
import WebRTC

/// Log chẩn đoán cho mỗi phiên (vd. lỗi màn đen). Ghi vào Documents/Logs:
/// - session-<thời gian>.log: sự kiện của app (SDP video, ICE, thống kê giải mã, keyframe…).
/// - webrtc/: log nội bộ của thư viện WebRTC (lỗi decoder VideoToolbox nằm ở đây).
/// Người dùng lấy file qua nút "Gửi log chẩn đoán" hoặc app Tệp (Files) > Trên iPhone > RemoteDesk.
final class DiagnosticLog {
    static let shared = DiagnosticLog()

    let directory: URL
    private let queue = DispatchQueue(label: "remotedesk.diagnostic-log")
    private var handle: FileHandle?
    private var fileURL: URL?
    private var rtcLogger: RTCFileLogger?
    private let timeFormatter: DateFormatter = {
        let f = DateFormatter()
        f.locale = Locale(identifier: "en_US_POSIX")
        f.dateFormat = "HH:mm:ss.SSS"
        return f
    }()
    private let maxSessionLogs = 10

    private init() {
        let docs = FileManager.default.urls(for: .documentDirectory, in: .userDomainMask)[0]
        directory = docs.appendingPathComponent("Logs", isDirectory: true)
    }

    private var rtcDirectory: URL { directory.appendingPathComponent("webrtc", isDirectory: true) }

    /// Mở file log mới cho một phiên điều khiển và bật log nội bộ WebRTC.
    func startSession(hostId: String) {
        stopSession()
        queue.sync {
            let fm = FileManager.default
            try? fm.createDirectory(at: directory, withIntermediateDirectories: true)
            try? fm.createDirectory(at: rtcDirectory, withIntermediateDirectories: true)
            pruneOldLogs()
            let stamp = DateFormatter()
            stamp.locale = Locale(identifier: "en_US_POSIX")
            stamp.dateFormat = "yyyyMMdd-HHmmss"
            let url = directory.appendingPathComponent("session-\(stamp.string(from: Date())).log")
            fm.createFile(atPath: url.path, contents: nil)
            fileURL = url
            handle = try? FileHandle(forWritingTo: url)
        }

        let logger = RTCFileLogger(dirPath: rtcDirectory.path, maxFileSize: 4 * 1024 * 1024)
        logger.severity = .info
        logger.start()
        rtcLogger = logger

        let info = Bundle.main.infoDictionary
        let device = UIDevice.current
        write("=== RemoteDesk iOS \(info?["CFBundleShortVersionString"] ?? "?") (\(info?["CFBundleVersion"] ?? "?"))"
              + " · \(Self.machine()) · \(device.systemName) \(device.systemVersion) · host \(hostId)")
    }

    func stopSession() {
        rtcLogger?.stop()
        rtcLogger = nil
        queue.sync {
            try? handle?.synchronize()
            try? handle?.close()
            handle = nil
        }
    }

    func write(_ message: String) {
        let line = "\(timeFormatter.string(from: Date())) \(message)\n"
        #if DEBUG
        print("[diag] \(message)")
        #endif
        queue.async { [weak self] in
            guard let handle = self?.handle, let data = line.data(using: .utf8) else { return }
            try? handle.write(contentsOf: data)
        }
    }

    /// Các file để gửi: log phiên gần nhất + bản gộp log WebRTC.
    func exportFiles() -> [URL] {
        var urls: [URL] = []
        queue.sync {
            try? handle?.synchronize()
            if let fileURL { urls.append(fileURL) } else if let latest = latestSessionLog() { urls.append(latest) }
        }
        let logger = rtcLogger ?? RTCFileLogger(dirPath: rtcDirectory.path, maxFileSize: 4 * 1024 * 1024)
        if let data = logger.logData(), !data.isEmpty {
            let url = directory.appendingPathComponent("webrtc-latest.log")
            if (try? data.write(to: url)) != nil { urls.append(url) }
        }
        return urls
    }

    private func latestSessionLog() -> URL? {
        sessionLogs().last
    }

    private func sessionLogs() -> [URL] {
        let files = (try? FileManager.default.contentsOfDirectory(at: directory, includingPropertiesForKeys: nil)) ?? []
        return files.filter { $0.lastPathComponent.hasPrefix("session-") }
            .sorted { $0.lastPathComponent < $1.lastPathComponent }
    }

    private func pruneOldLogs() {
        let logs = sessionLogs()
        guard logs.count >= maxSessionLogs else { return }
        logs.prefix(logs.count - maxSessionLogs + 1).forEach { try? FileManager.default.removeItem(at: $0) }
    }

    private static func machine() -> String {
        var info = utsname()
        uname(&info)
        return withUnsafeBytes(of: &info.machine) { raw in
            String(decoding: raw.prefix { $0 != 0 }, as: UTF8.self)
        }
    }

    /// Chỉ giữ các dòng SDP liên quan tới video để log gọn.
    static func videoSdpSummary(_ sdp: String) -> String {
        var inVideo = false
        var lines: [String] = []
        for raw in sdp.split(whereSeparator: \.isNewline) {
            let line = String(raw)
            if line.hasPrefix("m=") { inVideo = line.hasPrefix("m=video") }
            guard inVideo else { continue }
            if line.hasPrefix("m=") || line.hasPrefix("a=rtpmap") || line.hasPrefix("a=fmtp") ||
                line.hasPrefix("a=extmap") || line.hasPrefix("a=sendonly") || line.hasPrefix("a=recvonly") ||
                line.hasPrefix("a=inactive") || line.hasPrefix("a=sendrecv") || line.hasPrefix("a=rtcp-fb") {
                lines.append(line)
            }
        }
        return lines.isEmpty ? "(không có m=video)" : lines.joined(separator: " | ")
    }
}

/// Đếm frame thực sự tới được khâu hiển thị (gắn song song với RTCMTLVideoView vào video track).
final class FrameCounter: NSObject, RTCVideoRenderer {
    private let lock = NSLock()
    private var count = 0
    private var logged = false

    var frames: Int {
        lock.lock()
        defer { lock.unlock() }
        return count
    }

    func setSize(_ size: CGSize) {
        DiagnosticLog.shared.write("Renderer setSize \(Int(size.width))x\(Int(size.height))")
    }

    func renderFrame(_ frame: RTCVideoFrame?) {
        guard let frame else { return }
        lock.lock()
        count += 1
        let first = !logged
        logged = true
        lock.unlock()
        if first {
            DiagnosticLog.shared.write("Frame đầu tiên tới renderer: \(frame.width)x\(frame.height) rotation \(frame.rotation.rawValue)"
                                       + " buffer \(type(of: frame.buffer)) timeStampNs \(frame.timeStampNs)")
        }
    }
}
