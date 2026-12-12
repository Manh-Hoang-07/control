import Foundation
import QuartzCore
import UIKit
import WebRTC

struct CursorShape {
    let image: UIImage
    let width: Int
    let height: Int
    let hotX: Int
    let hotY: Int
}

/// Mọi callback được gọi trên main thread.
protocol PeerSessionDelegate: AnyObject {
    func peerSession(_ session: PeerSession, didReceiveVideoTrack track: RTCVideoTrack)
    func peerSessionDidConnect(_ session: PeerSession)
    func peerSessionInputReady(_ session: PeerSession)
    func peerSession(_ session: PeerSession, didEndWith reason: String)
    func peerSession(_ session: PeerSession, cursorX x: Double, y: Double, visible: Bool)
    func peerSession(_ session: PeerSession, cursorShape shape: CursorShape)
    func peerSession(_ session: PeerSession, displayWidth width: Int, height: Int)
    func peerSession(_ session: PeerSession, stats text: String)
    func peerSession(_ session: PeerSession, fileOffer id: String, name: String, size: Int64)
    func peerSession(_ session: PeerSession, didReceiveFileAt url: URL, name: String, transferID: String)
    func peerSession(_ session: PeerSession, transferStatus text: String)
    func peerSession(_ session: PeerSession, clipboardText text: String)
    func peerSession(_ session: PeerSession, clipboardResult ok: Bool)
}

/// Phiên WebRTC phía điện thoại: signaling, nhận video, DataChannel điều khiển. Xem docs/protocol.md.
final class PeerSession: NSObject {
    private static let factory: RTCPeerConnectionFactory = {
        RTCInitializeSSL()
        return RTCPeerConnectionFactory(encoderFactory: RTCDefaultVideoEncoderFactory(),
                                        decoderFactory: RTCDefaultVideoDecoderFactory())
    }()

    weak var delegate: PeerSessionDelegate?
    let input = InputSender()

    private let signaling = SignalingClient()
    private var pc: RTCPeerConnection?
    private var channels: [String: RTCDataChannel] = [:]
    private var pendingCandidates: [RTCIceCandidate] = []
    private var remoteDescriptionSet = false
    private var connected = false
    private var ended = false
    private var authenticated = false
    private var hostId = ""
    private var timer: Timer?
    private var connectTimeoutTimer: Timer?
    private var lastCursorSeq: UInt16?
    private var dcRtt: Double?
    private var prev: (t: Double, bytes: Double, frames: Double, jb: Double, jbn: Double)?
    private let constraints = RTCMediaConstraints(mandatoryConstraints: nil, optionalConstraints: nil)
    private let maxTransferBytes: Int64 = 64 * 1024 * 1024 * 1024
    private let maxClipboardBytes = 64 * 1024
    private let fileChunkBytes = 32 * 1024
    private let fileTransferLock = NSLock()
    private var outgoingCancelled = false
    private var hostFileRequestPending = false
    private var pendingIncomingOffer: (id: String, name: String, size: Int64)?
    private var incomingFileID: String?
    private var incomingFileName: String?
    private var incomingFileURL: URL?
    private var incomingFileHandle: FileHandle?
    private var incomingFileSize: Int64 = 0
    private var incomingFileReceived: Int64 = 0
    private var incomingFileSequence: UInt32 = 0
    private var incomingFileComplete = false
    private var outgoingFileID: String?
    private var outgoingFileURL: URL?
    private var outgoingFileSize: Int64 = 0
    private var outgoingFileScoped = false
    private var outgoingWorkerRunning = false

    // Chẩn đoán màn đen + tự phục hồi khi hình đứng (giống web client).
    private let log = DiagnosticLog.shared
    private let frameCounter = FrameCounter()
    private var prevRendered = 0
    private var frozenTicks = 0
    private var statsTicks = 0

    // Chất lượng 1 (mượt, ít băng thông) .. 5 (nét); Host quyết định thông số theo mức.
    private static let qualityKey = "quality"
    private var qualitySent = false
    static var savedQuality: Int {
        let level = UserDefaults.standard.integer(forKey: qualityKey)
        return (1...5).contains(level) ? level : 3
    }

    func setQuality(_ level: Int) {
        UserDefaults.standard.set(level, forKey: Self.qualityKey)
        sendControl(["t": "quality", "level": level])
    }

    private func trySendQuality() {
        guard !qualitySent, !ended, channels["control"]?.readyState == .open else { return }
        qualitySent = true
        sendControl(["t": "quality", "level": Self.savedQuality])
    }

    // MARK: - vòng đời

    func connect(_ config: SessionConfig) {
        hostId = config.hostId
        authenticated = false
        qualitySent = false
        log.startSession(hostId: config.hostId)
        log.write("Kết nối signaling \(config.server)")
        signaling.onMessage = { [weak self] m in self?.handleSignal(m) }
        signaling.onClose = { [weak self] error in
            guard let self, !self.connected else { return }  // P2P vẫn chạy khi signaling rớt
            self.finish("Không kết nối được máy chủ: \(error ?? "")")
        }
        signaling.connect(url: config.server)
        signaling.send(["type": "authenticate", "token": config.accountToken])
        connectTimeoutTimer?.invalidate()
        connectTimeoutTimer = Timer.scheduledTimer(withTimeInterval: 18, repeats: false) { [weak self] _ in
            guard let self, !self.connected, !self.ended else { return }
            self.finish("Hết thời gian kết nối (máy tính không phản hồi hoặc mạng bị chặn)")
        }
    }

    func close() {
        guard !ended else { return }
        ended = true
        connectTimeoutTimer?.invalidate()
        connectTimeoutTimer = nil
        timer?.invalidate()
        timer = nil
        input.detach()
        if let id = incomingFileID ?? outgoingFileID { sendFilesMessage(["t": "file-cancel", "id": id]) }
        signaling.sendAndClose(["type": "bye"])
        resetFileTransfer(removePartial: true)
        channels.values.forEach { $0.close() }
        channels.removeAll()
        pc?.close()
        pc = nil
        log.write("Đóng phiên · tổng frame tới renderer: \(frameCounter.frames)")
        log.stopSession()
    }

    private func finish(_ reason: String) {
        guard !ended else { return }
        log.write("Kết thúc: \(reason)")
        close()
        delegate?.peerSession(self, didEndWith: reason)
    }

    // MARK: - signaling

    private func handleSignal(_ m: [String: Any]) {
        if let type = m["type"] as? String, type != "signal" {
            log.write("Signaling: \(type)\((m["reason"] as? String).map { " (\($0))" } ?? "")")
        }
        switch m["type"] as? String {
        case "authenticated":
            guard !authenticated else { return }
            authenticated = true
            signaling.send(["type": "connect", "id": hostId])
        case "auth-error":
            finish("Lỗi xác thực tài khoản: \(m["reason"] as? String ?? "unauthorized")")
        case "accepted":
            createPeer(iceServers: m["iceServers"] as? [[String: Any]] ?? [])
        case "rejected":
            finish(Self.reasonText(m["reason"] as? String))
        case "signal":
            if let data = m["data"] as? [String: Any] { handleRemote(data) }
        case "peer-left":
            finish("Máy tính đã ngắt kết nối")
        case "error":
            finish("Lỗi máy chủ: \(m["reason"] as? String ?? "")")
        default:
            break
        }
    }

    private static func reasonText(_ reason: String?) -> String {
        switch reason {
        case "offline": return "Máy tính không online hoặc sai ID"
        case "bad-password": return "Sai mật khẩu"
        case "busy": return "Máy tính đang có phiên điều khiển khác"
        case "rate-limited": return "Thử quá nhiều lần, vui lòng đợi 1 phút"
        case "unauthorized": return "Tài khoản không có quyền truy cập máy này"
        case "not-paired": return "Máy này chưa được ghép với tài khoản"
        default: return "Bị từ chối (\(reason ?? "?"))"
        }
    }

    private func createPeer(iceServers: [[String: Any]]) {
        let config = RTCConfiguration()
        config.iceServers = iceServers.compactMap { s in
            var urls: [String] = []
            if let u = s["urls"] as? String { urls = [u] } else if let a = s["urls"] as? [String] { urls = a }
            guard !urls.isEmpty else { return nil }
            return RTCIceServer(urlStrings: urls, username: s["username"] as? String, credential: s["credential"] as? String)
        }
        config.sdpSemantics = .unifiedPlan
        config.bundlePolicy = .maxBundle
        config.continualGatheringPolicy = .gatherContinually

        log.write("Tạo PeerConnection · \(config.iceServers.count) ICE server")
        let created: RTCPeerConnection? = Self.factory.peerConnection(with: config, constraints: constraints, delegate: self)
        guard let created else {
            finish("Không tạo được kết nối WebRTC")
            return
        }
        pc = created
    }

    private func handleRemote(_ d: [String: Any]) {
        guard let pc else { return }
        if let sdp = d["sdp"] as? String {
            let type: RTCSdpType = (d["sdpType"] as? String) == "answer" ? .answer : .offer
            log.write("SDP từ Host (\(type == .offer ? "offer" : "answer")) video: \(DiagnosticLog.videoSdpSummary(sdp))")
            pc.setRemoteDescription(RTCSessionDescription(type: type, sdp: sdp)) { [weak self] error in
                DispatchQueue.main.async {
                    guard let self, let pc = self.pc else { return }
                    if let error {
                        self.log.write("setRemoteDescription lỗi: \(error.localizedDescription)")
                        self.finish("SDP không hợp lệ: \(error.localizedDescription)")
                        return
                    }
                    self.remoteDescriptionSet = true
                    self.pendingCandidates.forEach { pc.add($0) { _ in } }
                    self.pendingCandidates.removeAll()
                    if type == .offer { self.sendAnswer(pc) }
                }
            }
        } else if let cand = d["candidate"] as? String {
            let candidate = RTCIceCandidate(sdp: cand, sdpMLineIndex: 0, sdpMid: d["mid"] as? String ?? "0")
            if remoteDescriptionSet { pc.add(candidate) { _ in } } else { pendingCandidates.append(candidate) }
        }
    }

    private func sendAnswer(_ pc: RTCPeerConnection) {
        pc.answer(for: constraints) { [weak self] answer, error in
            guard let answer, error == nil else {
                DiagnosticLog.shared.write("Tạo answer lỗi: \(error?.localizedDescription ?? "?")")
                DispatchQueue.main.async { self?.finish("Không tạo được answer") }
                return
            }
            DiagnosticLog.shared.write("SDP answer của iOS video: \(DiagnosticLog.videoSdpSummary(answer.sdp))")
            pc.setLocalDescription(answer) { error in
                if let error { DiagnosticLog.shared.write("setLocalDescription lỗi: \(error.localizedDescription)") }
                DispatchQueue.main.async {
                    self?.signaling.send(["type": "signal", "data": ["sdp": answer.sdp, "sdpType": "answer"]])
                }
            }
        }

    }

    private var inputAttached = false

    fileprivate func tryAttachInput() {
        guard !inputAttached, !ended,
              let motion = channels["motion"], let events = channels["events"],
              motion.readyState == .open, events.readyState == .open else { return }
        inputAttached = true
        input.attach(motion: motion, events: events)
        delegate?.peerSessionInputReady(self)
    }

    private func sendControl(_ object: [String: Any]) {
        guard let ch = channels["control"], ch.readyState == .open,
              let data = try? JSONSerialization.data(withJSONObject: object) else { return }
        ch.sendData(RTCDataBuffer(data: data, isBinary: false))
    }

    func requestHostFile() {
        guard incomingFileID == nil, outgoingFileID == nil, pendingIncomingOffer == nil,
              !outgoingWorkerRunning, !hostFileRequestPending else {
            delegate?.peerSession(self, transferStatus: "Đang có một tác vụ file khác")
            return
        }
        guard sendFilesMessage(["t": "request-file"]) else {
            delegate?.peerSession(self, transferStatus: "Kênh truyền file chưa sẵn sàng")
            return
        }
        hostFileRequestPending = true
        delegate?.peerSession(self, transferStatus: "Đang chờ chọn file trên máy nhận…")
    }

    func requestHostClipboard() {
        guard sendFilesMessage(["t": "clipboard-request"]) else {
            delegate?.peerSession(self, transferStatus: "Kênh clipboard chưa sẵn sàng")
            return
        }
        delegate?.peerSession(self, transferStatus: "Đang chờ máy nhận cho phép đọc clipboard…")
    }

    func sendClipboardText(_ text: String) {
        guard text.lengthOfBytes(using: .utf8) <= maxClipboardBytes else {
            delegate?.peerSession(self, transferStatus: "Văn bản vượt giới hạn 64 KiB")
            return
        }
        guard sendFilesMessage(["t": "clipboard-set", "text": text]) else {
            delegate?.peerSession(self, clipboardResult: false)
            return
        }
        delegate?.peerSession(self, transferStatus: "Đang chờ máy nhận xác nhận clipboard…")
    }

    func sendFile(at url: URL) {
        guard channels["files"]?.readyState == .open,
              outgoingFileID == nil, incomingFileID == nil, pendingIncomingOffer == nil,
              !outgoingWorkerRunning, !hostFileRequestPending else {
            delegate?.peerSession(self, transferStatus: "Kênh file đang bận hoặc chưa sẵn sàng")
            return
        }
        guard let values = try? url.resourceValues(forKeys: [.fileSizeKey, .nameKey, .isRegularFileKey]),
              values.isRegularFile == true,
              let fileSize = values.fileSize, fileSize >= 0, Int64(fileSize) <= maxTransferBytes else {
            delegate?.peerSession(self, transferStatus: "Không đọc được file hoặc file vượt giới hạn 64 MiB")
            return
        }
        let scoped = url.startAccessingSecurityScopedResource()
        let id = UUID().uuidString.replacingOccurrences(of: "-", with: "").lowercased()
        outgoingFileID = id
        outgoingFileURL = url
        outgoingFileSize = Int64(fileSize)
        outgoingFileScoped = scoped
        guard sendFilesMessage(["t": "upload-offer", "id": id, "name": values.name ?? url.lastPathComponent,
                                "size": fileSize]) else {
            resetFileTransfer(removePartial: false)
            delegate?.peerSession(self, transferStatus: "Không gửi được yêu cầu truyền file")
            return
        }
        delegate?.peerSession(self, transferStatus: "Đang chờ máy nhận xác nhận file…")
    }

    func acceptIncomingFileOffer(id: String) {
        guard let offer = pendingIncomingOffer, offer.id == id else { return }
        let safeName = URL(fileURLWithPath: offer.name).lastPathComponent
        let name = safeName.isEmpty || safeName == "." || safeName == ".." ? "remote-file" : safeName
        let url = FileManager.default.temporaryDirectory
            .appendingPathComponent("RemoteDesk-\(id).download")
        guard FileManager.default.createFile(atPath: url.path, contents: nil),
              let file = try? FileHandle(forWritingTo: url) else {
            sendFilesMessage(["t": "file-reject", "id": id, "reason": "cannot-open"])
            pendingIncomingOffer = nil
            delegate?.peerSession(self, transferStatus: "Không tạo được file tạm để nhận")
            return
        }
        pendingIncomingOffer = nil
        incomingFileID = id
        incomingFileName = name
        incomingFileURL = url
        incomingFileHandle = file
        incomingFileSize = offer.size
        incomingFileReceived = 0
        incomingFileSequence = 0
        guard sendFilesMessage(["t": "file-accept", "id": id]) else {
            resetFileTransfer(removePartial: true)
            delegate?.peerSession(self, transferStatus: "Không thể bắt đầu nhận file")
            return
        }
        delegate?.peerSession(self, transferStatus: "Đang nhận \(name)…")
    }

    func rejectIncomingFileOffer(id: String) {
        guard pendingIncomingOffer?.id == id else { return }
        pendingIncomingOffer = nil
        sendFilesMessage(["t": "file-reject", "id": id, "reason": "declined"])
        delegate?.peerSession(self, transferStatus: "Đã từ chối file")
    }

    func completeIncomingFileExport(id: String) {
        guard incomingFileID == id, incomingFileComplete else { return }
        sendFilesMessage(["t": "file-done", "id": id])
        resetFileTransfer(removePartial: false)
    }

    func cancelIncomingFileExport(id: String) {
        guard incomingFileID == id, incomingFileComplete else { return }
        sendFilesMessage(["t": "file-cancel", "id": id, "reason": "export-cancelled"])
        resetFileTransfer(removePartial: true)
    }

    private func sendFilesMessage(_ object: [String: Any]) -> Bool {
        guard let channel = channels["files"] else { return false }
        return Self.sendFilesMessage(object, on: channel)
    }

    private static func sendFilesMessage(_ object: [String: Any], on channel: RTCDataChannel) -> Bool {
        guard channel.readyState == .open,
              let data = try? JSONSerialization.data(withJSONObject: object) else { return false }
        return channel.sendData(RTCDataBuffer(data: data, isBinary: false))
    }

    private func handleFilesMessage(_ message: [String: Any]) {
        switch message["t"] as? String {
        case "file-offer":
            hostFileRequestPending = false
            guard incomingFileID == nil, outgoingFileID == nil, pendingIncomingOffer == nil,
                  let id = message["id"] as? String, Self.validTransferID(id),
                  let name = message["name"] as? String,
                  let sizeNumber = message["size"] as? NSNumber else {
                if let id = message["id"] as? String {
                    sendFilesMessage(["t": "file-reject", "id": id, "reason": "invalid-or-busy"])
                }
                return
            }
            let size = sizeNumber.int64Value
            guard size >= 0, size <= maxTransferBytes, name.utf8.count <= 255 else {
                sendFilesMessage(["t": "file-reject", "id": id, "reason": "too-large"])
                delegate?.peerSession(self, transferStatus: "File vượt giới hạn 64 MiB")
                return
            }
            pendingIncomingOffer = (id, name, size)
            delegate?.peerSession(self, fileOffer: id, name: name, size: size)
        case "file-accept":
            guard let id = message["id"] as? String, id == outgoingFileID else { return }
            startOutgoingFile(id: id)
        case "file-reject":
            guard let id = message["id"] as? String, id == outgoingFileID else { return }
            resetFileTransfer(removePartial: false)
            delegate?.peerSession(self, transferStatus: "Máy nhận từ chối hoặc không thể lưu file")
        case "file-complete":
            guard let id = message["id"] as? String, id == incomingFileID else { return }
            guard !incomingFileComplete else { return }
            guard incomingFileReceived == incomingFileSize,
                  let fileURL = incomingFileURL, let name = incomingFileName,
                  let handle = incomingFileHandle else {
                cancelIncomingFile()
                return
            }
            do {
                try handle.synchronize()
                try handle.close()
            } catch {
                sendFilesMessage(["t": "file-error", "id": id, "reason": "write-failed"])
                resetFileTransfer(removePartial: true)
                delegate?.peerSession(self, transferStatus: "Không lưu được file nhận")
                return
            }
            incomingFileHandle = nil
            // Đổi file tạm sang đúng tên gốc để khi xuất (Lưu vào Tệp) giữ tên/đuôi file.
            var exportURL = fileURL
            let folder = FileManager.default.temporaryDirectory.appendingPathComponent("RemoteDesk-\(id)", isDirectory: true)
            let named = folder.appendingPathComponent(name)
            do {
                try FileManager.default.createDirectory(at: folder, withIntermediateDirectories: true)
                try? FileManager.default.removeItem(at: named)
                try FileManager.default.moveItem(at: fileURL, to: named)
                exportURL = named
                incomingFileURL = named
            } catch {
                log.write("Không đổi tên file nhận: \(error.localizedDescription)")
            }
            incomingFileComplete = true
            delegate?.peerSession(self, didReceiveFileAt: exportURL, name: name, transferID: id)
        case "file-done":
            guard let id = message["id"] as? String, id == outgoingFileID else { return }
            resetFileTransfer(removePartial: false)
            delegate?.peerSession(self, transferStatus: "Đã lưu file trên máy nhận")
        case "file-error", "file-cancel":
            if let id = message["id"] as? String {
                guard id == incomingFileID || id == outgoingFileID else { return }
            } else if !hostFileRequestPending {
                return
            }
            resetFileTransfer(removePartial: true)
            delegate?.peerSession(self, transferStatus: "Truyền file đã bị hủy hoặc gặp lỗi")
        case "clipboard-text":
            if let text = message["text"] as? String,
               text.lengthOfBytes(using: .utf8) <= maxClipboardBytes {
                delegate?.peerSession(self, clipboardText: text)
            } else {
                delegate?.peerSession(self, transferStatus: "Clipboard vượt giới hạn 64 KiB")
            }
        case "clipboard-denied":
            delegate?.peerSession(self, transferStatus: "Người ở máy nhận không cho phép đọc clipboard")
        case "clipboard-error":
            delegate?.peerSession(self, transferStatus: "Không đọc được clipboard máy nhận")
        case "clipboard-result":
            delegate?.peerSession(self, clipboardResult: message["ok"] as? Bool == true)
        default:
            break
        }
    }

    private func handleFileChunk(_ data: Data) {
        guard data.count > 36, let id = incomingFileID, !incomingFileComplete,
              let handle = incomingFileHandle,
              let headerID = String(data: data.prefix(32), encoding: .ascii) else { return }
        guard headerID == id else {
            cancelIncomingFile()
            return
        }
        let bytes = [UInt8](data.prefix(36))
        let sequence = UInt32(bytes[32]) | (UInt32(bytes[33]) << 8) |
            (UInt32(bytes[34]) << 16) | (UInt32(bytes[35]) << 24)
        let payloadSize = data.count - 36
        guard sequence == incomingFileSequence, payloadSize <= fileChunkBytes,
              incomingFileReceived + Int64(payloadSize) <= incomingFileSize else {
            cancelIncomingFile()
            return
        }
        do {
            try handle.write(contentsOf: Data(data.suffix(payloadSize)))
            incomingFileReceived += Int64(payloadSize)
            incomingFileSequence &+= 1
            delegate?.peerSession(self, transferStatus: "Đang nhận \(incomingFileName ?? "file"): \(incomingFileReceived * 100 / max(incomingFileSize, 1))%")
        } catch {
            cancelIncomingFile()
        }
    }

    private func cancelIncomingFile() {
        if let id = incomingFileID { sendFilesMessage(["t": "file-cancel", "id": id]) }
        resetFileTransfer(removePartial: true)
        delegate?.peerSession(self, transferStatus: "File nhận không hợp lệ hoặc chưa đủ dữ liệu")
    }

    private func resetFileTransfer(removePartial: Bool) {
        try? incomingFileHandle?.close()
        if removePartial, let url = incomingFileURL { try? FileManager.default.removeItem(at: url) }
        fileTransferLock.lock()
        if outgoingWorkerRunning { outgoingCancelled = true }
        fileTransferLock.unlock()
        if outgoingFileScoped && !outgoingWorkerRunning, let url = outgoingFileURL {
            url.stopAccessingSecurityScopedResource()
        }
        pendingIncomingOffer = nil
        hostFileRequestPending = false
        incomingFileID = nil
        incomingFileName = nil
        incomingFileURL = nil
        incomingFileHandle = nil
        incomingFileSize = 0
        incomingFileReceived = 0
        incomingFileSequence = 0
        incomingFileComplete = false
        outgoingFileID = nil
        outgoingFileURL = nil
        outgoingFileSize = 0
        outgoingFileScoped = false
    }

    private func startOutgoingFile(id: String) {
        guard let url = outgoingFileURL, outgoingFileID == id, let channel = channels["files"],
              !outgoingWorkerRunning else { return }
        let expectedSize = outgoingFileSize
        let chunkSize = fileChunkBytes
        let scoped = outgoingFileScoped
        outgoingFileScoped = false
        outgoingWorkerRunning = true
        fileTransferLock.lock()
        outgoingCancelled = false
        fileTransferLock.unlock()
        DispatchQueue.global(qos: .utility).async { [weak self] in
            var failure: String?
            defer {
                if scoped { url.stopAccessingSecurityScopedResource() }
                DispatchQueue.main.async {
                    guard let self else { return }
                    self.outgoingWorkerRunning = false
                    guard self.outgoingFileID == id else { return }
                    if let failure = failure {
                        self.sendFilesMessage(["t": "file-error", "id": id, "reason": "read-failed"])
                        self.resetFileTransfer(removePartial: false)
                        self.delegate?.peerSession(self, transferStatus: "Không đọc được file để gửi: \(failure)")
                    } else {
                        self.delegate?.peerSession(self, transferStatus: "Đã gửi file; đang chờ xác nhận lưu")
                    }
                }
            }
            do {
                let file = try FileHandle(forReadingFrom: url)
                defer { try? file.close() }
                var sent: Int64 = 0
                var sequence: UInt32 = 0
                while sent < expectedSize {
                    guard !Self.isOutgoingCancelled(self), channel.readyState == .open else {
                        throw CocoaError(.fileReadUnknown)
                    }
                    let wanted = min(chunkSize, Int(expectedSize - sent))
                    guard let chunk = try file.read(upToCount: wanted), chunk.count == wanted else {
                        throw CocoaError(.fileReadCorruptFile)
                    }
                    while channel.readyState == .open && channel.bufferedAmount > 512 * 1024 &&
                            !Self.isOutgoingCancelled(self) {
                        Thread.sleep(forTimeInterval: 0.01)
                    }
                    guard !Self.isOutgoingCancelled(self), channel.readyState == .open else {
                        throw CocoaError(.fileReadUnknown)
                    }
                    var frame = Data(id.utf8)
                    var sequenceLE = sequence.littleEndian
                    withUnsafeBytes(of: &sequenceLE) { frame.append(contentsOf: $0) }
                    frame.append(chunk)
                    guard channel.sendData(RTCDataBuffer(data: frame, isBinary: true)) else {
                        throw CocoaError(.fileWriteUnknown)
                    }
                    sent += Int64(chunk.count)
                    sequence &+= 1
                    if sent == expectedSize || sent % (1024 * 1024) < Int64(chunk.count) {
                        let percent = sent * 100 / max(expectedSize, 1)
                        DispatchQueue.main.async {
                            guard let self, self.outgoingFileID == id else { return }
                            self.delegate?.peerSession(self, transferStatus: "Đang gửi file: \(percent)%")
                        }
                    }
                }
                guard Self.sendFilesMessage(["t": "file-complete", "id": id], on: channel) else {
                    throw CocoaError(.fileWriteUnknown)
                }
            } catch {
                failure = error.localizedDescription
            }
        }
    }

    private static func validTransferID(_ id: String) -> Bool {
        let bytes = Array(id.utf8)
        return bytes.count == 32 && bytes.allSatisfy {
            (0x30...0x39).contains($0) || (0x61...0x66).contains($0)
        }
    }

    private static func isOutgoingCancelled(_ session: PeerSession?) -> Bool {
        guard let session else { return true }
        session.fileTransferLock.lock()
        defer { session.fileTransferLock.unlock() }
        return session.outgoingCancelled
    }

    // MARK: - thống kê

    private func startTimer() {
        timer?.invalidate()
        timer = Timer.scheduledTimer(withTimeInterval: 1, repeats: true) { [weak self] _ in
            guard let self else { return }
            self.sendControl(["t": "ping", "ts": CACurrentMediaTime() * 1000])
            self.pc?.statistics { report in
                DispatchQueue.main.async { self.handleStats(report) }
            }
        }
    }

    private func handleStats(_ report: RTCStatisticsReport) {
        func num(_ s: RTCStatistics, _ k: String) -> Double { (s.values[k] as? NSNumber)?.doubleValue ?? 0 }
        var video: RTCStatistics?
        var pair: RTCStatistics?
        for (_, s) in report.statistics {
            if s.type == "inbound-rtp",
               ((s.values["kind"] as? String) ?? (s.values["mediaType"] as? String)) == "video" {
                video = s
            }
            if s.type == "candidate-pair", (s.values["nominated"] as? NSNumber)?.boolValue == true,
               (s.values["state"] as? String) == "succeeded" { pair = s }
        }
        statsTicks += 1
        guard let v = video else {
            if statsTicks <= 30 || statsTicks % 10 == 0 { log.write("Stats: chưa có inbound-rtp video") }
            delegate?.peerSession(self, stats: "Chưa nhận được thống kê video (inbound RTP)")
            return
        }
        let cur = (t: v.timestamp_us / 1000, bytes: num(v, "bytesReceived"), frames: num(v, "framesDecoded"),
                   jb: num(v, "jitterBufferDelay"), jbn: num(v, "jitterBufferEmittedCount"))
        defer { prev = cur }
        guard let p = prev, cur.t > p.t else { return }
        let dt = (cur.t - p.t) / 1000
        let fps = (cur.frames - p.frames) / dt
        let mbps = (cur.bytes - p.bytes) * 8 / dt / 1_000_000
        let jbMs = cur.jbn > p.jbn ? (cur.jb - p.jb) / (cur.jbn - p.jbn) * 1000 : 0
        var rtt = dcRtt
        if let pair, let r = pair.values["currentRoundTripTime"] as? NSNumber { rtt = r.doubleValue * 1000 }
        let size = "\(Int(num(v, "frameWidth")))x\(Int(num(v, "frameHeight")))"
        let rendered = frameCounter.frames
        let renderFps = Double(rendered - prevRendered) / dt
        prevRendered = rendered
        let text = String(format: "%@  %.0f fps decoded · %.0f fps rendered\n%.1f Mbps · RTT %@ ms · jitter buffer %.1f ms\nmất gói %.0f",
                          size, fps, renderFps, mbps, rtt.map { String(format: "%.0f", $0) } ?? "?", jbMs,
                          num(v, "packetsLost"))
        delegate?.peerSession(self, stats: text)

        // Hình đứng mà vẫn nhận dữ liệu: xin keyframe để phục hồi (giống web client).
        let stalled = fps < 0.5 && mbps > 0.05
        frozenTicks = stalled ? frozenTicks + 1 : 0
        if frozenTicks >= 2 {
            frozenTicks = 0
            log.write("Hình đứng (decoded \(String(format: "%.1f", fps)) fps, \(String(format: "%.2f", mbps)) Mbps) → xin keyframe")
            sendControl(["t": "keyframe"])
        }

        // 30 giây đầu ghi mỗi giây, sau đó 10 giây một lần; luôn ghi khi đang đứng hình.
        if statsTicks <= 30 || statsTicks % 10 == 0 || stalled || renderFps < 0.5 {
            let decoder = v.values["decoderImplementation"] as? String ?? "?"
            log.write(String(format: "Stats %@ recv %.0f decoded %.0f (key %.0f) dropped %.0f rendered %ld · %.1f fps dec / %.1f fps render"
                             + " · %.2f Mbps · lost %.0f · nack %.0f pli %.0f fir %.0f · decodeTime %.3fs · decoder %@ · RTT %@",
                             size, num(v, "framesReceived"), num(v, "framesDecoded"), num(v, "keyFramesDecoded"),
                             num(v, "framesDropped"), rendered, fps, renderFps, mbps, num(v, "packetsLost"),
                             num(v, "nackCount"), num(v, "pliCount"), num(v, "firCount"), num(v, "totalDecodeTime"),
                             decoder, rtt.map { String(format: "%.0f ms", $0) } ?? "?"))
        }
    }

    // MARK: - message từ Host

    private func handleChannelMessage(_ buffer: RTCDataBuffer, channelLabel: String) {
        let data = buffer.data
        if channelLabel == "files" {
            if buffer.isBinary {
                DispatchQueue.main.async { self.handleFileChunk(data) }
            } else if let message = try? JSONSerialization.jsonObject(with: data) as? [String: Any] {
                DispatchQueue.main.async { self.handleFilesMessage(message) }
            }
            return
        }
        if !buffer.isBinary {
            guard let m = try? JSONSerialization.jsonObject(with: data) as? [String: Any] else { return }
            DispatchQueue.main.async {
                switch m["t"] as? String {
                case "display":
                    self.delegate?.peerSession(self, displayWidth: m["w"] as? Int ?? 0, height: m["h"] as? Int ?? 0)
                case "pong":
                    if let ts = m["ts"] as? Double { self.dcRtt = CACurrentMediaTime() * 1000 - ts }
                default:
                    break
                }
            }
            return
        }
        let b = [UInt8](data)
        guard b.count >= 4 else { return }
        let seq = UInt16(b[2]) | UInt16(b[3]) << 8
        func u16(_ i: Int) -> Int { Int(b[i]) | Int(b[i + 1]) << 8 }

        switch b[0] {
        case 0x81 where b.count >= 9:  // CursorPos
            DispatchQueue.main.async {
                if let last = self.lastCursorSeq {
                    let d = seq &- last
                    if d == 0 || d >= 0x8000 { return }  // gói cũ
                }
                self.lastCursorSeq = seq
                self.delegate?.peerSession(self, cursorX: Double(u16(4)) / 65535, y: Double(u16(6)) / 65535, visible: b[8] != 0)
            }
        case 0x82 where b.count >= 12:  // CursorShape
            let w = u16(4), h = u16(6)
            guard w > 0, h > 0, b.count >= 12 + w * h * 4,
                  let image = Self.makeImage(Data(b[12..<(12 + w * h * 4)]), width: w, height: h) else { return }
            let shape = CursorShape(image: image, width: w, height: h, hotX: u16(8), hotY: u16(10))
            DispatchQueue.main.async { self.delegate?.peerSession(self, cursorShape: shape) }
        default:
            break
        }
    }

    private static func makeImage(_ rgba: Data, width: Int, height: Int) -> UIImage? {
        guard let provider = CGDataProvider(data: rgba as CFData),
              let cg = CGImage(width: width, height: height, bitsPerComponent: 8, bitsPerPixel: 32,
                               bytesPerRow: width * 4, space: CGColorSpaceCreateDeviceRGB(),
                               bitmapInfo: CGBitmapInfo(rawValue: CGImageAlphaInfo.last.rawValue),
                               provider: provider, decode: nil, shouldInterpolate: true, intent: .defaultIntent)
        else { return nil }
        return UIImage(cgImage: cg)
    }
}

// MARK: - RTCPeerConnectionDelegate

extension PeerSession: RTCPeerConnectionDelegate {
    func peerConnection(_ peerConnection: RTCPeerConnection, didChange stateChanged: RTCSignalingState) {}
    func peerConnection(_ peerConnection: RTCPeerConnection, didAdd stream: RTCMediaStream) {}
    func peerConnection(_ peerConnection: RTCPeerConnection, didRemove stream: RTCMediaStream) {}
    func peerConnectionShouldNegotiate(_ peerConnection: RTCPeerConnection) {}
    func peerConnection(_ peerConnection: RTCPeerConnection, didChange newState: RTCIceGatheringState) {}
    func peerConnection(_ peerConnection: RTCPeerConnection, didRemove candidates: [RTCIceCandidate]) {}

    func peerConnection(_ peerConnection: RTCPeerConnection, didChange newState: RTCIceConnectionState) {
        log.write("ICE state: \(newState.rawValue) (0 new,1 checking,2 connected,3 completed,4 failed,5 disconnected,6 closed)")
        DispatchQueue.main.async {
            switch newState {
            case .connected, .completed:
                guard !self.connected else { return }
                self.connected = true
                self.connectTimeoutTimer?.invalidate()
                self.connectTimeoutTimer = nil
                self.startTimer()
                self.delegate?.peerSessionDidConnect(self)
            case .failed:
                self.finish("Kết nối thất bại (mạng chặn kết nối trực tiếp, cần TURN)")
            case .closed:
                self.finish("Đã ngắt kết nối")
            default:
                break
            }
        }
    }

    func peerConnection(_ peerConnection: RTCPeerConnection, didGenerate candidate: RTCIceCandidate) {
        DispatchQueue.main.async {
            self.signaling.send(["type": "signal", "data": ["candidate": candidate.sdp, "mid": candidate.sdpMid ?? "0"]])
        }
    }

    func peerConnection(_ peerConnection: RTCPeerConnection, didOpen dataChannel: RTCDataChannel) {
        DispatchQueue.main.async {
            dataChannel.delegate = self
            self.channels[dataChannel.label] = dataChannel
            self.tryAttachInput()
            self.trySendQuality()
        }
    }

    func peerConnection(_ peerConnection: RTCPeerConnection, didAdd rtpReceiver: RTCRtpReceiver,
                        streams mediaStreams: [RTCMediaStream]) {
        log.write("Nhận track: \(rtpReceiver.track?.kind ?? "nil") id \(rtpReceiver.track?.trackId ?? "?")")
        guard let track = rtpReceiver.track as? RTCVideoTrack else { return }
        track.add(frameCounter)
        DispatchQueue.main.async { self.delegate?.peerSession(self, didReceiveVideoTrack: track) }
    }
}

// MARK: - RTCDataChannelDelegate

extension PeerSession: RTCDataChannelDelegate {
    func dataChannelDidChangeState(_ dataChannel: RTCDataChannel) {
        DispatchQueue.main.async {
            self.tryAttachInput()
            self.trySendQuality()
        }
    }

    func dataChannel(_ dataChannel: RTCDataChannel, didReceiveMessageWith buffer: RTCDataBuffer) {
        handleChannelMessage(buffer, channelLabel: dataChannel.label)
    }
}
