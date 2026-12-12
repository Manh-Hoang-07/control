import AVFoundation
import UIKit
import WebRTC

/// View nhận cảm ứng phủ toàn màn hình, chuyển tiếp cho SessionViewController.
final class TouchForwardingView: UIView {
    weak var handler: SessionViewController?

    override init(frame: CGRect) {
        super.init(frame: frame)
        isMultipleTouchEnabled = true
        backgroundColor = .clear
        isOpaque = false
    }

    required init?(coder: NSCoder) { fatalError("init(coder:) has not been implemented") }

    override func touchesBegan(_ touches: Set<UITouch>, with event: UIEvent?) { handler?.touchesDown(touches) }
    override func touchesMoved(_ touches: Set<UITouch>, with event: UIEvent?) { handler?.touchesMove(touches) }
    override func touchesEnded(_ touches: Set<UITouch>, with event: UIEvent?) { handler?.touchesUp(touches, cancelled: false) }
    override func touchesCancelled(_ touches: Set<UITouch>, with event: UIEvent?) { handler?.touchesUp(touches, cancelled: true) }
}

/// Chuyển frame sang RTCMTLVideoView với timestamp mới, tăng dần.
///
/// Host gửi playout-delay = 0 nên libwebrtc dùng chế độ low-latency và gán render time = 0 cho mọi frame,
/// tức RTCVideoFrame.timeStampNs luôn bằng 0. RTCMTLVideoView bỏ qua frame có timeStampNs trùng frame đã vẽ
/// (lastFrameTimeNs khởi tạo = 0), nên không vẽ frame nào: màn đen dù decode/render vẫn 30 fps.
/// Chrome không bị vì không dùng view này.
final class FreshTimestampRenderer: NSObject, RTCVideoRenderer {
    private let target: RTCVideoRenderer
    private let lock = NSLock()
    private var lastNs: Int64 = 0

    init(target: RTCVideoRenderer) {
        self.target = target
    }

    func setSize(_ size: CGSize) {
        target.setSize(size)
    }

    func renderFrame(_ frame: RTCVideoFrame?) {
        guard let frame else { return }
        lock.lock()
        var ns = Int64(CACurrentMediaTime() * 1_000_000_000)
        if ns <= lastNs { ns = lastNs + 1 }
        lastNs = ns
        lock.unlock()
        target.renderFrame(RTCVideoFrame(buffer: frame.buffer, rotation: frame.rotation, timeStampNs: ns))
    }
}

/// Màn hình điều khiển: video từ máy tính + cử chỉ cảm ứng + bàn phím.
///
/// Cử chỉ (giống web client):
/// - Touchpad (mặc định): kéo 1 ngón = di con trỏ; chạm = click trái; chạm 2 ngón = click phải;
///   kéo 2 ngón = cuộn; giữ rồi kéo = kéo thả; chụm 2 ngón = phóng to; chạm 3 ngón = bàn phím.
/// - Chạm trực tiếp: chạm vào đâu click vào đó; giữ = click phải.
final class SessionViewController: UIViewController {
    private struct Gesture {
        enum Kind { case one, two }
        enum TwoMode { case scroll, pinch }
        var kind: Kind
        var t0: CFTimeInterval
        var moved = false
        var maxTouches = 1
        var dragging = false
        var longFired = false
        var mode: TwoMode?
        var d0: CGFloat = 0
        var m0: CGPoint = .zero
        var lastMid: CGPoint = .zero
        var s0: CGFloat = 1
        var tx0: CGFloat = 0
        var ty0: CGFloat = 0
    }

    private static let tapTime: CFTimeInterval = 0.35
    private static let tapSlop: CGFloat = 10
    private static let sensitivity: CGFloat = 1.4
    private static let sentinelChar: Character = "\u{200B}"
    private static let sentinel = String(repeating: "\u{200B}", count: 16)

    private let config: SessionConfig
    private let onEnd: (String) -> Void
    private let session = PeerSession()

    private let canvas = UIView()
    private let videoView = RTCMTLVideoView(frame: .zero)
    private lazy var videoRenderer = FreshTimestampRenderer(target: videoView)
    private let cursorView = UIImageView()
    private let touchView = TouchForwardingView(frame: .zero)
    private let toolbar = UIStackView()
    private let statsLabel = UILabel()
    private let qualityPanel = UIView()
    private let qualityLabel = UILabel()
    private let qualitySlider = UISlider()
    private let statusLabel = UILabel()
    private let kbdField = UITextField()
    private let modeButton = UIButton(type: .system)
    private var stickyButtons: [UInt16: UIButton] = [:]
    private var statusTimer: Timer?
    private var pendingExportURL: URL?
    private var pendingExportTransferID: String?

    private var videoTrack: RTCVideoTrack?
    private var videoSize = CGSize(width: 16, height: 9)
    private var desktopWidth = 0
    private var touchpadMode = true
    private var zoom: (s: CGFloat, tx: CGFloat, ty: CGFloat) = (1, 0, 0)
    private var cursor: (x: Double, y: Double, visible: Bool) = (0.5, 0.5, true)
    private var cursorShape: CursorShape?
    private var lastLocalMove: CFTimeInterval = 0

    private var touches: [UITouch: (start: CGPoint, last: CGPoint)] = [:]
    private var gesture: Gesture?
    private var longPressTimer: Timer?
    private var wheelAcc: (x: Double, y: Double) = (0, 0)
    private var sticky = Set<UInt16>()
    private var prevText = ""
    private var ended = false

    init(config: SessionConfig, onEnd: @escaping (String) -> Void) {
        self.config = config
        self.onEnd = onEnd
        super.init(nibName: nil, bundle: nil)
        modalPresentationStyle = .fullScreen
    }

    required init?(coder: NSCoder) { fatalError("init(coder:) has not been implemented") }

    override var prefersStatusBarHidden: Bool { true }
    override var prefersHomeIndicatorAutoHidden: Bool { true }
    override var preferredScreenEdgesDeferringSystemGestures: UIRectEdge { .all }
    override var supportedInterfaceOrientations: UIInterfaceOrientationMask { .landscape }
    override var preferredInterfaceOrientationForPresentation: UIInterfaceOrientation { .landscapeRight }

    // MARK: - vòng đời

    override func viewDidLoad() {
        super.viewDidLoad()
        view.backgroundColor = .black

        canvas.layer.anchorPoint = .zero
        view.addSubview(canvas)
        videoView.videoContentMode = .scaleAspectFit
        videoView.delegate = self
        canvas.addSubview(videoView)
        cursorView.isHidden = true
        cursorView.layer.magnificationFilter = .nearest
        canvas.addSubview(cursorView)

        touchView.handler = self
        view.addSubview(touchView)

        setupStatus()
        setupToolbar()
        setupQualityPanel()
        setupKeyboard()

        NotificationCenter.default.addObserver(self, selector: #selector(appDidEnterBackground),
                                               name: UIApplication.didEnterBackgroundNotification, object: nil)
        session.delegate = self
        session.connect(config)
    }

    override func viewWillAppear(_ animated: Bool) {
        super.viewWillAppear(animated)
        UIApplication.shared.isIdleTimerDisabled = true
    }

    override func viewDidAppear(_ animated: Bool) {
        super.viewDidAppear(animated)
        setNeedsStatusBarAppearanceUpdate()
        setNeedsUpdateOfHomeIndicatorAutoHidden()
        setNeedsUpdateOfScreenEdgesDeferringSystemGestures()
    }

    override func viewWillDisappear(_ animated: Bool) {
        super.viewWillDisappear(animated)
        UIApplication.shared.isIdleTimerDisabled = false
    }

    override func viewDidLayoutSubviews() {
        super.viewDidLayoutSubviews()
        canvas.bounds = view.bounds
        canvas.layer.position = .zero
        touchView.frame = view.bounds
        // Dùng toàn bộ màn hình (bỏ qua safe area) để hình to nhất; thanh Home đã tự ẩn.
        videoView.frame = AVMakeRect(aspectRatio: videoSize, insideRect: view.bounds)
        applyZoom()
        placeCursor()
    }

    @objc private func appDidEnterBackground() {
        session.input.releaseAll()
    }

    private func end(_ reason: String) {
        guard !ended else { return }
        ended = true
        longPressTimer?.invalidate()
        if let videoTrack { videoTrack.remove(videoRenderer) }
        session.close()
        onEnd(reason)
    }

    // MARK: - giao diện

    private func setupStatus() {
        statusLabel.text = "Đang kết nối…"
        statusLabel.textColor = .lightGray
        statusLabel.font = .preferredFont(forTextStyle: .body)
        statusLabel.translatesAutoresizingMaskIntoConstraints = false
        view.addSubview(statusLabel)

        statsLabel.numberOfLines = 0
        statsLabel.font = .monospacedSystemFont(ofSize: 11, weight: .regular)
        statsLabel.textColor = UIColor(red: 0.72, green: 0.96, blue: 0.79, alpha: 1)
        statsLabel.backgroundColor = UIColor.black.withAlphaComponent(0.6)
        statsLabel.isHidden = true
        statsLabel.isUserInteractionEnabled = false
        statsLabel.translatesAutoresizingMaskIntoConstraints = false
        view.addSubview(statsLabel)

        NSLayoutConstraint.activate([
            statusLabel.centerXAnchor.constraint(equalTo: view.centerXAnchor),
            statusLabel.centerYAnchor.constraint(equalTo: view.centerYAnchor),
            statsLabel.leadingAnchor.constraint(equalTo: view.safeAreaLayoutGuide.leadingAnchor, constant: 8),
            statsLabel.topAnchor.constraint(equalTo: view.safeAreaLayoutGuide.topAnchor, constant: 8),
        ])
    }

    private func makeButton(_ title: String, _ action: Selector) -> UIButton {
        let b = UIButton(type: .system)
        b.setTitle(title, for: .normal)
        b.setTitleColor(.white, for: .normal)
        b.titleLabel?.font = .systemFont(ofSize: 15, weight: .medium)
        b.contentEdgeInsets = UIEdgeInsets(top: 6, left: 10, bottom: 6, right: 10)
        b.addTarget(self, action: action, for: .touchUpInside)
        return b
    }

    private func makeIconButton(_ symbol: String, _ action: Selector) -> UIButton {
        let b = UIButton(type: .system)
        setIcon(b, symbol)
        b.tintColor = .white
        b.addTarget(self, action: action, for: .touchUpInside)
        b.translatesAutoresizingMaskIntoConstraints = false
        NSLayoutConstraint.activate([
            b.widthAnchor.constraint(equalToConstant: 40),
            b.heightAnchor.constraint(equalToConstant: 40),
        ])
        return b
    }

    private func setIcon(_ button: UIButton, _ symbol: String) {
        let cfg = UIImage.SymbolConfiguration(pointSize: 17, weight: .medium)
        button.setImage(UIImage(systemName: symbol, withConfiguration: cfg), for: .normal)
    }

    /// Thanh công cụ dọc, bám mép phải màn hình để không che nội dung phía trên.
    private func setupToolbar() {
        let blur = UIVisualEffectView(effect: UIBlurEffect(style: .systemUltraThinMaterialDark))
        blur.layer.cornerRadius = 14
        blur.clipsToBounds = true
        blur.alpha = 0.85
        blur.translatesAutoresizingMaskIntoConstraints = false
        view.addSubview(blur)

        setIcon(modeButton, "cursorarrow.rays")
        modeButton.tintColor = .white
        modeButton.addTarget(self, action: #selector(toggleMode), for: .touchUpInside)
        modeButton.translatesAutoresizingMaskIntoConstraints = false
        NSLayoutConstraint.activate([
            modeButton.widthAnchor.constraint(equalToConstant: 40),
            modeButton.heightAnchor.constraint(equalToConstant: 40),
        ])

        toolbar.axis = .vertical
        toolbar.spacing = 2
        toolbar.translatesAutoresizingMaskIntoConstraints = false
        [modeButton,
         makeIconButton("keyboard", #selector(toggleKeyboard)),
         makeIconButton("1.magnifyingglass", #selector(resetZoom)),
         makeIconButton("slider.horizontal.3", #selector(toggleQualityPanel)),
         makeIconButton("chart.bar.xaxis", #selector(toggleStats)),
         makeIconButton("arrow.left.arrow.right", #selector(transferMenuTapped)),
         makeIconButton("xmark", #selector(disconnectTapped))].forEach { toolbar.addArrangedSubview($0) }
        blur.contentView.addSubview(toolbar)

        NSLayoutConstraint.activate([
            blur.trailingAnchor.constraint(equalTo: view.safeAreaLayoutGuide.trailingAnchor, constant: -6),
            blur.centerYAnchor.constraint(equalTo: view.centerYAnchor),
            toolbar.leadingAnchor.constraint(equalTo: blur.contentView.leadingAnchor, constant: 2),
            toolbar.trailingAnchor.constraint(equalTo: blur.contentView.trailingAnchor, constant: -2),
            toolbar.topAnchor.constraint(equalTo: blur.contentView.topAnchor, constant: 4),
            toolbar.bottomAnchor.constraint(equalTo: blur.contentView.bottomAnchor, constant: -4),
        ])
    }

    // MARK: - thanh kéo mượt / nét

    private static let qualityNames = ["Tiết kiệm nhất · 960p, 15 fps", "Mượt · 1280p, 24 fps",
                                       "Cân bằng · 1600p, 30 fps", "Nét · 1920p, 30 fps", "Cao nhất · 1920p, 60 fps"]

    private func setupQualityPanel() {
        qualityPanel.backgroundColor = UIColor(white: 0.1, alpha: 0.92)
        qualityPanel.layer.cornerRadius = 14
        qualityPanel.isHidden = true
        qualityPanel.translatesAutoresizingMaskIntoConstraints = false
        view.addSubview(qualityPanel)

        qualityLabel.textColor = .white
        qualityLabel.font = .systemFont(ofSize: 13, weight: .medium)
        qualityLabel.textAlignment = .center

        qualitySlider.minimumValue = 1
        qualitySlider.maximumValue = 5
        qualitySlider.value = Float(PeerSession.savedQuality)
        qualitySlider.addTarget(self, action: #selector(qualityMoved), for: .valueChanged)
        qualitySlider.addTarget(self, action: #selector(qualityReleased),
                                for: [.touchUpInside, .touchUpOutside, .touchCancel])
        updateQualityLabel()

        let low = UILabel()
        low.text = "Mượt"
        let high = UILabel()
        high.text = "Nét"
        [low, high].forEach {
            $0.textColor = .lightGray
            $0.font = .systemFont(ofSize: 12)
            $0.setContentCompressionResistancePriority(.required, for: .horizontal)
        }
        let row = UIStackView(arrangedSubviews: [low, qualitySlider, high])
        row.spacing = 10
        row.alignment = .center
        let column = UIStackView(arrangedSubviews: [qualityLabel, row])
        column.axis = .vertical
        column.spacing = 6
        column.translatesAutoresizingMaskIntoConstraints = false
        qualityPanel.addSubview(column)

        NSLayoutConstraint.activate([
            qualityPanel.centerXAnchor.constraint(equalTo: view.centerXAnchor),
            qualityPanel.bottomAnchor.constraint(equalTo: view.safeAreaLayoutGuide.bottomAnchor, constant: -12),
            qualityPanel.widthAnchor.constraint(equalToConstant: 340),
            column.leadingAnchor.constraint(equalTo: qualityPanel.leadingAnchor, constant: 14),
            column.trailingAnchor.constraint(equalTo: qualityPanel.trailingAnchor, constant: -14),
            column.topAnchor.constraint(equalTo: qualityPanel.topAnchor, constant: 10),
            column.bottomAnchor.constraint(equalTo: qualityPanel.bottomAnchor, constant: -10),
        ])
    }

    private var qualityLevel: Int { Int(qualitySlider.value.rounded()) }

    private func updateQualityLabel() {
        qualityLabel.text = Self.qualityNames[qualityLevel - 1]
    }

    @objc private func toggleQualityPanel() {
        qualityPanel.isHidden.toggle()
    }

    @objc private func qualityMoved() {
        updateQualityLabel()
    }

    // Chỉ gửi khi thả tay: mỗi lần đổi mức Host phải khởi tạo lại bộ mã hóa.
    @objc private func qualityReleased() {
        qualitySlider.value = Float(qualityLevel)
        updateQualityLabel()
        session.setQuality(qualityLevel)
    }

    private func setupKeyboard() {
        kbdField.autocorrectionType = .no
        kbdField.autocapitalizationType = .none
        kbdField.spellCheckingType = .no
        kbdField.smartQuotesType = .no
        kbdField.smartDashesType = .no
        kbdField.smartInsertDeleteType = .no
        kbdField.keyboardAppearance = .dark
        kbdField.returnKeyType = .default
        kbdField.delegate = self
        kbdField.alpha = 0.01
        kbdField.frame = CGRect(x: 0, y: -10, width: 1, height: 1)
        kbdField.addTarget(self, action: #selector(textChanged), for: .editingChanged)
        kbdField.inputAccessoryView = makeKeysBar()
        view.addSubview(kbdField)
        resetKeyboard()
    }

    private func makeKeysBar() -> UIView {
        let bar = UIScrollView(frame: CGRect(x: 0, y: 0, width: 320, height: 48))
        bar.backgroundColor = UIColor(white: 0.1, alpha: 0.95)
        bar.showsHorizontalScrollIndicator = false
        let stack = UIStackView()
        stack.axis = .horizontal
        stack.spacing = 6
        stack.translatesAutoresizingMaskIntoConstraints = false
        bar.addSubview(stack)
        NSLayoutConstraint.activate([
            stack.leadingAnchor.constraint(equalTo: bar.contentLayoutGuide.leadingAnchor, constant: 8),
            stack.trailingAnchor.constraint(equalTo: bar.contentLayoutGuide.trailingAnchor, constant: -8),
            stack.centerYAnchor.constraint(equalTo: bar.frameLayoutGuide.centerYAnchor),
            stack.heightAnchor.constraint(equalToConstant: 36),
        ])

        var keys: [(String, UInt16, Bool)] = [
            ("Esc", SC.esc, false), ("Tab", SC.tab, false),
            ("Ctrl", SC.ctrl, true), ("Alt", SC.alt, true), ("Shift", SC.shift, true), ("⊞", SC.win, false),
            ("←", SC.left, false), ("↑", SC.up, false), ("↓", SC.down, false), ("→", SC.right, false),
            ("Del", SC.delete, false), ("Home", SC.home, false), ("End", SC.end, false),
            ("PgUp", SC.pageUp, false), ("PgDn", SC.pageDown, false),
        ]
        for (i, sc) in SC.f.enumerated() { keys.append(("F\(i + 1)", sc, false)) }

        for (title, sc, isSticky) in keys {
            let b = UIButton(type: .system)
            b.setTitle(title, for: .normal)
            b.setTitleColor(.white, for: .normal)
            b.backgroundColor = UIColor(white: 0.22, alpha: 1)
            b.layer.cornerRadius = 7
            b.contentEdgeInsets = UIEdgeInsets(top: 4, left: 10, bottom: 4, right: 10)
            b.tag = Int(sc)
            b.addTarget(self, action: isSticky ? #selector(stickyTapped(_:)) : #selector(keyTapped(_:)), for: .touchUpInside)
            if isSticky { stickyButtons[sc] = b }
            stack.addArrangedSubview(b)
        }
        let cad = UIButton(type: .system)
        cad.setTitle("Ctrl+Alt+Del", for: .normal)
        cad.setTitleColor(.white, for: .normal)
        cad.backgroundColor = UIColor(white: 0.22, alpha: 1)
        cad.layer.cornerRadius = 7
        cad.contentEdgeInsets = UIEdgeInsets(top: 4, left: 10, bottom: 4, right: 10)
        cad.addTarget(self, action: #selector(ctrlAltDel), for: .touchUpInside)
        stack.addArrangedSubview(cad)
        let hide = makeButton("⌄", #selector(toggleKeyboard))
        stack.addArrangedSubview(hide)
        return bar
    }

    // MARK: - nút

    @objc private func toggleMode() {
        touchpadMode.toggle()
        setIcon(modeButton, touchpadMode ? "cursorarrow.rays" : "hand.point.up.left")
        showTransferStatus(touchpadMode ? "Chế độ Touchpad" : "Chế độ chạm trực tiếp")
        placeCursor()
    }

    @objc private func toggleKeyboard() {
        if kbdField.isFirstResponder {
            kbdField.resignFirstResponder()
        } else {
            resetKeyboard()
            kbdField.becomeFirstResponder()
        }
    }

    @objc private func resetZoom() {
        zoom = (1, 0, 0)
        applyZoom()
        placeCursor()
    }

    @objc private func toggleStats() {
        statsLabel.isHidden.toggle()
    }

    @objc private func transferMenuTapped() {
        let menu = UIAlertController(title: "Truyền dữ liệu", message: nil, preferredStyle: .actionSheet)
        menu.addAction(UIAlertAction(title: "Gửi file tới máy nhận", style: .default) { [weak self] _ in
            self?.presentUploadPicker()
        })
        menu.addAction(UIAlertAction(title: "Lấy file từ máy nhận", style: .default) { [weak self] _ in
            self?.session.requestHostFile()
        })
        menu.addAction(UIAlertAction(title: "Đọc clipboard máy nhận", style: .default) { [weak self] _ in
            self?.session.requestHostClipboard()
        })
        menu.addAction(UIAlertAction(title: "Gửi clipboard tới máy nhận", style: .default) { [weak self] _ in
            self?.sendLocalClipboard()
        })
        menu.addAction(UIAlertAction(title: "Gửi log chẩn đoán", style: .default) { [weak self] _ in
            self?.shareDiagnosticLog()
        })
        menu.addAction(UIAlertAction(title: "Đóng", style: .cancel))
        if let popover = menu.popoverPresentationController {
            popover.sourceView = view
            popover.sourceRect = CGRect(x: view.bounds.maxX - view.safeAreaInsets.right - 30, y: view.bounds.midY, width: 1, height: 1)
        }
        present(menu, animated: true)
    }

    private func shareDiagnosticLog() {
        DiagnosticLog.shared.write("Người dùng xuất log · videoView \(videoView.frame) · videoSize \(videoSize)"
                                   + " · track \(videoTrack != nil ? "có" : "chưa có")")
        let files = DiagnosticLog.shared.exportFiles()
        guard !files.isEmpty else {
            showTransferStatus("Chưa có log chẩn đoán")
            return
        }
        let share = UIActivityViewController(activityItems: files, applicationActivities: nil)
        if let popover = share.popoverPresentationController {
            popover.sourceView = view
            popover.sourceRect = CGRect(x: view.bounds.midX, y: view.safeAreaInsets.top + 24, width: 1, height: 1)
        }
        present(share, animated: true)
    }

    private func presentUploadPicker() {
        let picker = UIDocumentPickerViewController(documentTypes: ["public.item"], in: .import)
        picker.delegate = self
        picker.allowsMultipleSelection = false
        present(picker, animated: true)
    }

    private func sendLocalClipboard() {
        guard let text = UIPasteboard.general.string else {
            showTransferStatus("Clipboard máy này không có văn bản")
            return
        }
        session.sendClipboardText(text)
    }

    private func showTransferStatus(_ text: String) {
        statusLabel.text = text
        statusLabel.isHidden = false
        statusTimer?.invalidate()
        statusTimer = Timer.scheduledTimer(withTimeInterval: 3, repeats: false) { [weak self] _ in
            guard let self else { return }
            self.statusLabel.isHidden = self.videoTrack != nil
        }
    }

    @objc private func disconnectTapped() {
        end("Đã ngắt kết nối")
    }

    @objc private func keyTapped(_ sender: UIButton) {
        pressWithSticky(UInt16(sender.tag))
    }

    @objc private func stickyTapped(_ sender: UIButton) {
        let sc = UInt16(sender.tag)
        if sticky.contains(sc) { sticky.remove(sc) } else { sticky.insert(sc) }
        updateStickyButtons()
    }

    @objc private func ctrlAltDel() {
        let input = session.input
        [SC.ctrl, SC.alt, SC.delete].forEach { input.key($0, down: true) }
        [SC.delete, SC.alt, SC.ctrl].forEach { input.key($0, down: false) }
    }

    private func updateStickyButtons() {
        for (sc, b) in stickyButtons {
            b.backgroundColor = sticky.contains(sc) ? .systemBlue : UIColor(white: 0.22, alpha: 1)
        }
    }

    private func pressWithSticky(_ sc: UInt16) {
        let mods = Array(sticky)
        mods.forEach { session.input.key($0, down: true) }
        session.input.tapKey(sc)
        mods.reversed().forEach { session.input.key($0, down: false) }
        if !mods.isEmpty {
            sticky.removeAll()
            updateStickyButtons()
        }
    }

    // MARK: - hình học

    private func applyZoom() {
        let w = view.bounds.width, h = view.bounds.height
        zoom.s = min(max(zoom.s, 1), 5)
        zoom.tx = min(0, max(w - w * zoom.s, zoom.tx))
        zoom.ty = min(0, max(h - h * zoom.s, zoom.ty))
        canvas.transform = CGAffineTransform(a: zoom.s, b: 0, c: 0, d: zoom.s, tx: zoom.tx, ty: zoom.ty)
    }

    /// Tọa độ chạm -> tọa độ chuẩn hóa 0..1 trên màn hình máy tính (đã tính zoom).
    private func normalized(_ touch: UITouch) -> (x: Double, y: Double) {
        let p = touch.location(in: videoView)
        let b = videoView.bounds
        guard b.width > 0, b.height > 0 else { return (0.5, 0.5) }
        return (Double(min(max(p.x / b.width, 0), 1)), Double(min(max(p.y / b.height, 0), 1)))
    }

    private func placeCursor() {
        guard cursor.visible, let shape = cursorShape else {
            cursorView.isHidden = true
            return
        }
        let r = videoView.frame
        let srcWidth = CGFloat(desktopWidth > 0 ? desktopWidth : Int(videoSize.width))
        let k = max(0.6, r.width / max(srcWidth, 1))
        cursorView.frame = CGRect(x: r.minX + CGFloat(cursor.x) * r.width - CGFloat(shape.hotX) * k,
                                  y: r.minY + CGFloat(cursor.y) * r.height - CGFloat(shape.hotY) * k,
                                  width: CGFloat(shape.width) * k, height: CGFloat(shape.height) * k)
        cursorView.isHidden = false
    }

    private func followCursor() {
        guard zoom.s > 1.01 else { return }
        let r = videoView.frame
        let cx = (r.minX + CGFloat(cursor.x) * r.width) * zoom.s + zoom.tx
        let cy = (r.minY + CGFloat(cursor.y) * r.height) * zoom.s + zoom.ty
        let m: CGFloat = 48, w = view.bounds.width, h = view.bounds.height
        if cx < m { zoom.tx += m - cx }
        if cx > w - m { zoom.tx -= cx - (w - m) }
        if cy < m { zoom.ty += m - cy }
        if cy > h - m { zoom.ty -= cy - (h - m) }
        applyZoom()
    }

    private func flushWheel() {
        let wx = Int(wheelAcc.x), wy = Int(wheelAcc.y)
        guard wx != 0 || wy != 0 else { return }
        wheelAcc.x -= Double(wx)
        wheelAcc.y -= Double(wy)
        session.input.wheel(dx: wx, dy: wy)
    }

    // MARK: - cảm ứng

    fileprivate func touchesDown(_ set: Set<UITouch>) {
        for t in set {
            let p = t.location(in: view)
            touches[t] = (p, p)
        }
        let now = CACurrentMediaTime()
        if touches.count == 1, let t = set.first {
            gesture = Gesture(kind: .one, t0: now)
            longPressTimer?.invalidate()
            longPressTimer = Timer.scheduledTimer(withTimeInterval: 0.45, repeats: false) { [weak self] _ in
                self?.onLongPress()
            }
            if !touchpadMode {
                let p = normalized(t)
                cursor.x = p.x
                cursor.y = p.y
                lastLocalMove = now
                session.input.mouseAbs(x: p.x, y: p.y)
                placeCursor()
            }
        } else if touches.count == 2 {
            longPressTimer?.invalidate()
            if gesture?.dragging == true { session.input.mouseButton(.left, down: false) }
            let pts = touches.values.map { $0.last }
            let m = CGPoint(x: (pts[0].x + pts[1].x) / 2, y: (pts[0].y + pts[1].y) / 2)
            var g = Gesture(kind: .two, t0: gesture?.t0 ?? now)
            g.maxTouches = 2
            g.d0 = hypot(pts[0].x - pts[1].x, pts[0].y - pts[1].y)
            g.m0 = m
            g.lastMid = m
            g.s0 = zoom.s
            g.tx0 = zoom.tx
            g.ty0 = zoom.ty
            gesture = g
        } else if var g = gesture {
            g.maxTouches = max(g.maxTouches, touches.count)
            gesture = g
        }
    }

    fileprivate func touchesMove(_ set: Set<UITouch>) {
        let now = CACurrentMediaTime()
        for t in set {
            guard var entry = touches[t] else { continue }
            let prevPoint = entry.last
            entry.last = t.location(in: view)
            touches[t] = entry

            guard touches.count == 1, var g = gesture, g.kind == .one else { continue }
            if !g.moved, hypot(entry.last.x - entry.start.x, entry.last.y - entry.start.y) > Self.tapSlop {
                g.moved = true
                longPressTimer?.invalidate()
            }
            if touchpadMode {
                let r = videoView.frame
                let dx = entry.last.x - prevPoint.x, dy = entry.last.y - prevPoint.y
                let accel = 1 + min(hypot(dx, dy) / 12, 1.5)
                let sw = max(r.width * zoom.s, 1), sh = max(r.height * zoom.s, 1)
                cursor.x = min(max(cursor.x + Double(dx * Self.sensitivity * accel / sw), 0), 1)
                cursor.y = min(max(cursor.y + Double(dy * Self.sensitivity * accel / sh), 0), 1)
                lastLocalMove = now
                session.input.mouseAbs(x: cursor.x, y: cursor.y)
                placeCursor()
                followCursor()
            } else if g.moved {
                if !g.dragging {
                    g.dragging = true
                    session.input.mouseButton(.left, down: true)
                }
                let p = normalized(t)
                cursor.x = p.x
                cursor.y = p.y
                lastLocalMove = now
                session.input.mouseAbs(x: p.x, y: p.y)
                placeCursor()
            }
            gesture = g
        }

        guard touches.count >= 2, var g = gesture, g.kind == .two else { return }
        let pts = touches.values.prefix(2).map { $0.last }
        let m = CGPoint(x: (pts[0].x + pts[1].x) / 2, y: (pts[0].y + pts[1].y) / 2)
        let d = hypot(pts[0].x - pts[1].x, pts[0].y - pts[1].y)
        switch g.mode {
        case nil:
            if abs(d - g.d0) > 40 { g.mode = .pinch } else if hypot(m.x - g.m0.x, m.y - g.m0.y) > 12 { g.mode = .scroll }
            if g.mode != nil {
                g.moved = true
                g.d0 = d
                g.m0 = m
                g.s0 = zoom.s
                g.tx0 = zoom.tx
                g.ty0 = zoom.ty
            }
        case .scroll:
            wheelAcc.y += Double(m.y - g.lastMid.y) * 3
            wheelAcc.x += -Double(m.x - g.lastMid.x) * 3
            flushWheel()
        case .pinch:
            let s = min(max(g.s0 * d / max(g.d0, 1), 1), 5)
            let lx = (g.m0.x - g.tx0) / g.s0, ly = (g.m0.y - g.ty0) / g.s0
            zoom = (s, m.x - lx * s, m.y - ly * s)
            applyZoom()
        }
        g.lastMid = m
        gesture = g
    }

    fileprivate func touchesUp(_ set: Set<UITouch>, cancelled: Bool) {
        for t in set { touches.removeValue(forKey: t) }
        guard touches.isEmpty, let g = gesture else { return }
        longPressTimer?.invalidate()
        let dt = CACurrentMediaTime() - g.t0
        switch g.kind {
        case .one:
            if g.dragging {
                session.input.mouseButton(.left, down: false)
            } else if !g.moved, !g.longFired, !cancelled, dt < Self.tapTime {
                session.input.click(.left)
            }
        case .two:
            if !g.moved, dt < Self.tapTime {
                if g.maxTouches == 2 { session.input.click(.right) }
                if g.maxTouches == 3 { toggleKeyboard() }
            }
        }
        gesture = nil
        wheelAcc = (0, 0)
        setNeedsUpdateOfHomeIndicatorAutoHidden()
    }

    private func onLongPress() {
        guard var g = gesture, g.kind == .one, !g.moved else { return }
        g.longFired = true
        UIImpactFeedbackGenerator(style: .light).impactOccurred()
        if touchpadMode {
            g.dragging = true
            session.input.mouseButton(.left, down: true)
        } else {
            session.input.click(.right)
        }
        gesture = g
    }

    // MARK: - bàn phím vật lý (Bluetooth / Magic Keyboard)

    override func pressesBegan(_ presses: Set<UIPress>, with event: UIPressesEvent?) {
        if !handlePresses(presses, down: true) { super.pressesBegan(presses, with: event) }
    }

    override func pressesEnded(_ presses: Set<UIPress>, with event: UIPressesEvent?) {
        if !handlePresses(presses, down: false) { super.pressesEnded(presses, with: event) }
    }

    override func pressesCancelled(_ presses: Set<UIPress>, with event: UIPressesEvent?) {
        if !handlePresses(presses, down: false) { super.pressesCancelled(presses, with: event) }
    }

    private func handlePresses(_ presses: Set<UIPress>, down: Bool) -> Bool {
        var handled = false
        for p in presses {
            guard let key = p.key, let sc = KeyMap.scancode(hidUsage: key.keyCode.rawValue) else { continue }
            session.input.key(sc, down: down)
            handled = true
        }
        return handled
    }

    // MARK: - bàn phím ảo

    private func resetKeyboard() {
        kbdField.text = Self.sentinel
        prevText = Self.sentinel
    }

    /// So sánh nội dung trước/sau để suy ra phím xóa và ký tự mới. Xử lý được bộ gõ tiếng Việt
    /// (bộ gõ thay thế ký tự đã gõ, ví dụ "a" + "s" -> "á").
    @objc private func textChanged() {
        if kbdField.markedTextRange != nil { return }  // đang soạn ký tự, chờ xong
        let current = kbdField.text ?? ""
        let prev = Array(prevText), cur = Array(current)
        var i = 0
        while i < prev.count, i < cur.count, prev[i] == cur[i] { i += 1 }
        let removed = prev.count - i
        let added = String(cur[i...].filter { $0 != Self.sentinelChar })
        for _ in 0..<removed { session.input.tapKey(SC.backspace) }
        if !added.isEmpty { typeText(added) }
        prevText = current
        let sentinels = current.prefix { $0 == Self.sentinelChar }.count
        if sentinels < 4 || current.count > 256 { resetKeyboard() }
    }

    private func typeText(_ text: String) {
        var buffer = ""
        func flush() {
            if !buffer.isEmpty {
                session.input.text(buffer)
                buffer = ""
            }
        }
        for ch in text {
            if ch == "\n" || ch == "\r" {
                flush()
                pressWithSticky(SC.enter)
            } else if !sticky.isEmpty, let sc = KeyMap.scancode(for: ch) {
                flush()
                pressWithSticky(sc)
            } else {
                buffer.append(ch)
            }
        }
        flush()
    }
}

// MARK: - UITextFieldDelegate

extension SessionViewController: UITextFieldDelegate {
    func textFieldShouldReturn(_ textField: UITextField) -> Bool {
        pressWithSticky(SC.enter)
        return false
    }
}

// MARK: - RTCVideoViewDelegate

extension SessionViewController: RTCVideoViewDelegate {
    func videoView(_ videoView: RTCVideoRenderer, didChangeVideoSize size: CGSize) {
        DiagnosticLog.shared.write("RTCMTLVideoView didChangeVideoSize \(Int(size.width))x\(Int(size.height))")
        DispatchQueue.main.async {
            guard size.width > 0, size.height > 0 else { return }
            self.videoSize = size
            self.statusLabel.isHidden = true
            self.view.setNeedsLayout()
        }
    }
}

// MARK: - PeerSessionDelegate

extension SessionViewController: PeerSessionDelegate {
    func peerSession(_ session: PeerSession, didReceiveVideoTrack track: RTCVideoTrack) {
        videoTrack = track
        track.add(videoRenderer)
        DiagnosticLog.shared.write("Gắn video track vào RTCMTLVideoView · frame \(videoView.frame)")
    }

    func peerSessionDidConnect(_ session: PeerSession) {
        statusLabel.text = "Đang chờ hình…"
    }

    func peerSessionInputReady(_ session: PeerSession) {}

    func peerSession(_ session: PeerSession, didEndWith reason: String) {
        end(reason)
    }

    func peerSession(_ session: PeerSession, cursorX x: Double, y: Double, visible: Bool) {
        cursor.visible = visible
        // Không ghi đè vị trí con trỏ cục bộ khi người dùng đang kéo.
        if touches.isEmpty, CACurrentMediaTime() - lastLocalMove > 0.3 {
            cursor.x = x
            cursor.y = y
        }
        placeCursor()
    }

    func peerSession(_ session: PeerSession, cursorShape shape: CursorShape) {
        cursorShape = shape
        cursorView.image = shape.image
        placeCursor()
    }

    func peerSession(_ session: PeerSession, displayWidth width: Int, height: Int) {
        desktopWidth = width
        placeCursor()
    }

    func peerSession(_ session: PeerSession, stats text: String) {
        statsLabel.text = " " + text.replacingOccurrences(of: "\n", with: " \n ") + " "
    }

    func peerSession(_ session: PeerSession, fileOffer id: String, name: String, size: Int64) {
        let sizeText = String(format: "%.1f MiB", Double(size) / 1_048_576)
        let alert = UIAlertController(title: "Nhận file từ máy tính?",
                                      message: "\(name)\n\(sizeText)\nFile sẽ được lưu sau khi chọn nơi xuất.",
                                      preferredStyle: .alert)
        alert.addAction(UIAlertAction(title: "Từ chối", style: .cancel) { [weak session] _ in
            session?.rejectIncomingFileOffer(id: id)
        })
        alert.addAction(UIAlertAction(title: "Nhận", style: .default) { [weak session] _ in
            session?.acceptIncomingFileOffer(id: id)
        })
        present(alert, animated: true)
    }

    func peerSession(_ session: PeerSession, didReceiveFileAt url: URL, name: String, transferID: String) {
        showTransferStatus("Đã nhận \(name); chọn nơi lưu")
        pendingExportURL = url
        pendingExportTransferID = transferID
        let picker = UIDocumentPickerViewController(urls: [url], in: .exportToService)
        picker.delegate = self
        present(picker, animated: true)
    }

    func peerSession(_ session: PeerSession, transferStatus text: String) {
        showTransferStatus(text)
    }

    func peerSession(_ session: PeerSession, clipboardText text: String) {
        let alert = UIAlertController(title: "Clipboard từ máy nhận", message: text, preferredStyle: .alert)
        alert.addAction(UIAlertAction(title: "Đóng", style: .cancel))
        alert.addAction(UIAlertAction(title: "Chép vào clipboard", style: .default) { [weak self] _ in
            UIPasteboard.general.string = text
            self?.showTransferStatus("Đã chép clipboard từ máy nhận")
        })
        present(alert, animated: true)
    }

    func peerSession(_ session: PeerSession, clipboardResult ok: Bool) {
        showTransferStatus(ok ? "Đã cập nhật clipboard máy nhận" : "Máy nhận từ chối cập nhật clipboard")
    }
}

extension SessionViewController: UIDocumentPickerDelegate {
    func documentPicker(_ controller: UIDocumentPickerViewController, didPickDocumentsAt urls: [URL]) {
        if let exportURL = pendingExportURL {
            if let transferID = pendingExportTransferID {
                session.completeIncomingFileExport(id: transferID)
            }
            try? FileManager.default.removeItem(at: exportURL)
            pendingExportURL = nil
            pendingExportTransferID = nil
            return
        }
        guard let url = urls.first else { return }
        session.sendFile(at: url)
    }

    func documentPickerWasCancelled(_ controller: UIDocumentPickerViewController) {
        if let exportURL = pendingExportURL {
            if let transferID = pendingExportTransferID {
                session.cancelIncomingFileExport(id: transferID)
            }
            pendingExportURL = nil
            pendingExportTransferID = nil
            showTransferStatus("Đã hủy lưu file")
        }
    }
}
