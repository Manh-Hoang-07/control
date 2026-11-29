# Tài liệu đề xuất: Phần mềm điều khiển máy tính Windows từ điện thoại

**Phiên bản:** 1.1\
**Ngày:** 29/11/2026\
**Mục tiêu:** Điều khiển máy tính Windows từ điện thoại với thao tác phản
hồi tức thì, hình ảnh gần như thời gian thực, xem video trên máy tính
không giật.

**Thay đổi so với 1.0:**

- Chốt phạm vi: Windows Host; iOS làm trước, Android làm sau. Bỏ Mac/Linux.
- Thay NestJS bằng **Go** cho backend (signaling, API).
- Bổ sung **âm thanh** (bắt buộc khi xem video).
- Bổ sung mô hình **Windows Service + Agent** để điều khiển được UAC, màn
  hình khóa và màn hình đăng nhập.
- Bổ sung danh sách **tinh chỉnh WebRTC cho độ trễ cực thấp**.
- Con trỏ chuột vẽ phía điện thoại thay vì nhúng vào video.
- Thêm **Giai đoạn 0 (Spike)** và điểm quyết định WebRTC hay UDP riêng.
- Đặt mục tiêu hiệu năng cụ thể để đo.

------------------------------------------------------------------------

## 1. Phạm vi và mục tiêu

### 1.1. Phạm vi

| Hạng mục | Trong phạm vi | Ngoài phạm vi (giai đoạn này) |
|---|---|---|
| Máy được điều khiển | Windows 10/11 (x64), nhiều máy | macOS, Linux |
| Thiết bị điều khiển | iOS (trước), Android (sau) | Trình duyệt web, máy tính điều khiển máy tính |
| Nội dung | Màn hình, âm thanh, chuột, bàn phím, cảm ứng, nhiều màn hình | Truyền file, in từ xa, clipboard nâng cao |

### 1.2. Thứ tự ưu tiên

1. Thao tác phản hồi tức thì: chạm, vuốt, phím tới máy tính nhanh nhất có thể.
2. Hình ảnh gần thời gian thực, luôn ưu tiên frame mới nhất, không tích lũy độ trễ.
3. Xem video mượt: 60 FPS, có âm thanh đồng bộ.
4. Tự thích nghi với mạng và thiết bị.
5. Kết nối P2P khi được, TURN relay khi không.

### 1.3. Mục tiêu hiệu năng ban đầu

Đây là mục tiêu để đo, không phải cam kết. Sẽ điều chỉnh sau Giai đoạn 0.

| Chỉ số | LAN (Wi-Fi 5/6 tốt) | Internet P2P |
|---|---|---|
| Glass-to-glass (median) | ≤ 50 ms | RTT + ≤ 50 ms |
| Glass-to-glass (p95) | ≤ 80 ms | RTT + ≤ 90 ms |
| Input tới Host (median) | ≤ 10 ms | RTT/2 + ≤ 5 ms |
| Độ phân giải / FPS | 1080p60 | 1080p60 khi băng thông đủ, tự hạ khi thiếu |
| Phục hồi sau mất mạng ngắn | ≤ 1 s | ≤ 2 s |
| Thời gian từ bấm "Kết nối" tới thấy hình | ≤ 1 s | ≤ 2 s |
| CPU Host khi encode bằng GPU | ≤ 10% | ≤ 10% |

Giới hạn cần chấp nhận:

- Qua Internet, độ trễ không thể thấp hơn RTT vật lý giữa hai đầu.
- Video có DRM (Netflix, một số trình phát có HDCP) sẽ hiện màn hình đen khi
  capture. Đây là giới hạn của Windows.

## 2. Kiến trúc và lựa chọn công nghệ

Nguyên tắc chọn: thành phần nằm trên **đường truyền nóng** (capture, encode,
truyền, giải mã, input) phải native và kiểm soát được từng ms. Thành phần
ngoài đường truyền nóng (backend) chọn theo độ ổn định, thời gian thiết lập
kết nối và chi phí vận hành.

### 2.1. Bảng công nghệ

| Thành phần | Công nghệ chọn | Lý do |
|---|---|---|
| Windows Host | **C++20**, MSVC | DXGI, NVENC, AMF, oneVPL, libwebrtc đều là API C/C++; kiểm soát bộ nhớ GPU và luồng xử lý trực tiếp |
| Screen capture | **DXGI Desktop Duplication**; fallback Windows Graphics Capture | Độ trễ thấp nhất, frame nằm sẵn trên GPU |
| Chuyển màu | D3D11 Video Processor hoặc compute shader (BGRA → NV12) | Không đưa frame về CPU |
| Video encoder | **NVENC** trước, sau đó **Intel oneVPL (QSV)**, **AMD AMF** | Mã hóa phần cứng, nhận texture D3D11 trực tiếp |
| Codec | **H.264** (mặc định); HEVC giai đoạn sau | iOS và Android đều giải mã phần cứng H.264 ổn định |
| Âm thanh | **WASAPI loopback** → **Opus** | Thu tiếng hệ thống với độ trễ thấp, Opus là chuẩn của WebRTC |
| Truyền tải | **libwebrtc** (bản build từ source, cố định một milestone) | Có sẵn ICE, DTLS-SRTP, congestion control, NACK, FEC; cho phép gắn encoder riêng |
| Nhập liệu | `SendInput` (scancode, unicode, tọa độ tuyệt đối) | API chuẩn, hoạt động trên desktop hiện hành |
| Chạy nền | **Windows Service (SYSTEM)** + **Agent** trong session người dùng | Điều khiển được UAC, màn hình khóa, màn hình đăng nhập |
| iOS Client | **Swift**, UIKit cho màn hình video, SwiftUI cho các màn hình khác; WebRTC iOS build từ cùng milestone; VideoToolbox; Metal | Native hoàn toàn trên đường video |
| Android Client | **Kotlin**; libwebrtc Android; MediaCodec chế độ low-latency; `SurfaceView` | Native hoàn toàn trên đường video |
| Backend (API + Signaling) | **Go** (net/http, WebSocket) | Một binary, chịu hàng chục nghìn WebSocket với ít RAM, độ trễ xử lý thấp và ổn định, dễ triển khai |
| Cơ sở dữ liệu | **PostgreSQL** | Người dùng, thiết bị, ghép cặp, log bảo mật |
| Presence / phiên | **Redis** | TTL heartbeat, trạng thái phiên, Pub/Sub chuyển signaling giữa các instance |
| STUN / TURN | **coturn** | Ổn định, hiệu năng cao, hỗ trợ credential tạm thời (TURN REST API) |
| Định dạng điều khiển | Gói nhị phân cố định (tự định nghĩa) | Nhỏ nhất, parse nhanh nhất; signaling dùng JSON |

**Vì sao Go thay NestJS:** backend không nằm trên đường video, nên khác biệt
không nằm ở FPS mà ở (1) thời gian thiết lập kết nối, (2) số kết nối WebSocket
giữ đồng thời từ các máy Host luôn online, (3) độ ổn định khi chạy lâu. Go
xử lý cả ba tốt hơn Node.js với ít tài nguyên hơn, không có GC pause đáng kể
ở quy mô này, và triển khai chỉ là một file chạy. Rust nhanh hơn nữa nhưng
chậm phát triển hơn mà lợi ích thực tế ở tầng signaling không đáng kể.

### 2.2. Sơ đồ luồng dữ liệu

``` text
                    ┌────────────────────────────────────┐
                    │  Go Backend (API + Signaling, WSS) │
                    │  PostgreSQL · Redis · coturn       │
                    └───────────────┬────────────────────┘
                 SDP / ICE / token  │  (chỉ lúc thiết lập & giám sát)
               ┌────────────────────┴────────────────────┐
               │                                         │
   ┌───────────▼─────────────┐               ┌───────────▼───────────┐
   │ Windows Host            │               │ iOS / Android Client  │
   │                         │               │                       │
   │ Service (SYSTEM)        │               │                       │
   │   └─ Agent (session)    │               │                       │
   │                         │  Video RTP    │                       │
   │ DXGI → NV12 → NVENC ────┼──────────────►│ HW Decode → Render    │
   │                         │  Audio RTP    │                       │
   │ WASAPI → Opus ──────────┼──────────────►│ Audio out             │
   │                         │  Cursor (DC)  │                       │
   │ Cursor shape/pos ───────┼──────────────►│ Vẽ con trỏ cục bộ     │
   │                         │  Input (DC)   │                       │
   │ SendInput ◄─────────────┼───────────────┤ Touch / Key / Gesture │
   └─────────────────────────┘               └───────────────────────┘
          P2P nếu ICE thành công, ngược lại đi qua TURN relay
```

## 3. Windows Host

### 3.1. Mô hình tiến trình

- **Service** chạy dưới tài khoản SYSTEM, tự khởi động cùng Windows. Nhiệm
  vụ: giữ kết nối WSS tới backend, giám sát session (`WTSRegisterSessionNotification`),
  khởi chạy và khởi động lại Agent.
- **Agent** được Service khởi chạy trong session console đang hoạt động bằng
  token SYSTEM (`CreateProcessAsUser`). Agent làm toàn bộ đường nóng:
  capture, encode, WebRTC, input.
- Agent theo dõi desktop đang nhận input (`OpenInputDesktop` /
  `SetThreadDesktop`) để chuyển giữa desktop thường, Winlogon và Secure
  Desktop của UAC. Nhờ đó điều khiển được màn hình khóa, đăng nhập và hộp
  thoại UAC.
- Khi người dùng đổi session (đăng xuất, Fast User Switching, RDP), Service
  khởi động lại Agent trong session mới.

### 3.2. Pipeline capture → encode không qua CPU

``` text
AcquireNextFrame (ID3D11Texture2D, BGRA)
   → Video Processor / shader: BGRA → NV12 (+ scale nếu cần)
   → NVENC (texture đã đăng ký, nvEncEncodePicture)
   → bitstream H.264 → libwebrtc (EncodedImage)
```

Yêu cầu:

- Frame ở trên GPU suốt quá trình. Không `Map` texture về CPU.
- Dùng một ring nhỏ (2–3) texture NV12 để capture và encode chạy song song.
- Xử lý `DXGI_ERROR_ACCESS_LOST` (đổi desktop, đổi độ phân giải, game
  fullscreen exclusive) và `DXGI_ERROR_DEVICE_REMOVED` bằng cách tạo lại
  duplication/device, không làm rớt phiên.
- Khi màn hình tĩnh, DXGI không trả frame mới: gửi lại frame cuối ở tần số
  thấp (ví dụ 1–5 FPS) để luồng không bị coi là chết, và để intra-refresh
  hoàn tất.
- Per-monitor DPI aware v2. Mỗi màn hình có một duplication riêng.

### 3.3. Cấu hình encoder độ trễ thấp

Thiết kế giao diện `IVideoEncoder` chung, backend NVENC / QSV / AMF. Với NVENC:

| Tham số | Giá trị khởi đầu |
|---|---|
| Preset / tuning | P1–P3, `NV_ENC_TUNING_INFO_ULTRA_LOW_LATENCY` |
| B-frame | 0 |
| Lookahead | Tắt |
| Rate control | CBR, VBV buffer ≈ 1 frame (bitrate / fps) |
| GOP | Vô hạn + **intra-refresh** (tránh keyframe lớn gây giật) |
| Phục hồi | Khi nhận PLI/FIR: intra-refresh, IDR chỉ khi cần |
| Đổi bitrate/FPS | `nvEncReconfigureEncoder`, không ép IDR |
| Profile | H.264 High hoặc Constrained High, không B-frame |

Đo riêng thời gian chuyển màu, encode và chép bitstream trên từng dòng GPU.

### 3.4. Luôn dùng frame mới nhất

Bắt buộc. Capture ghi vào một **ô duy nhất (mailbox)**:

- Capture luôn ghi đè frame mới nhất vào ô.
- Encoder rảnh thì lấy frame trong ô; nếu đang bận thì frame cũ bị ghi đè, không xếp hàng.
- Không có hàng đợi FIFO giữa capture và encode.
- Nếu WebRTC báo nghẽn (bitrate ước lượng giảm, pacer dồn), giảm FPS/bitrate
  tại encoder thay vì đệm thêm.
- Bỏ frame chỉ ở ranh giới trước encode, không cắt gói RTP của frame đang gửi.
- Ghi lại thời gian frame chờ và số frame bị bỏ.

### 3.5. Âm thanh

- WASAPI loopback ở chế độ event-driven, buffer 10 ms.
- Opus 48 kHz stereo, frame 10 ms, 96–128 kbps (giảm khi mạng yếu).
- Tắt xử lý âm thanh của WebRTC phía gửi (AEC, NS, AGC) vì là âm thanh hệ thống.
- Gắn timestamp chung đồng hồ với video để đồng bộ phía nhận.
- Tùy chọn tắt tiếng máy tính khi đang điều khiển.

### 3.6. Con trỏ chuột

- Lấy hình dạng và vị trí con trỏ từ `DXGI_OUTDUPL_FRAME_INFO` /
  `GetFramePointerShape`. Video **không** chứa con trỏ.
- Gửi hình dạng (khi thay đổi) và vị trí qua DataChannel.
- Điện thoại vẽ con trỏ ngay theo ngón tay. Người dùng thấy con trỏ di chuyển
  không có độ trễ mạng, chỉ nội dung màn hình đi theo độ trễ video.

### 3.7. Nhập liệu

- Chuột: `SendInput` với `MOUSEEVENTF_ABSOLUTE | MOUSEEVENTF_VIRTUALDESK`,
  tọa độ quy đổi theo màn hình đang chọn.
- Bàn phím vật lý: dùng **scancode** (`KEYEVENTF_SCANCODE`) để không phụ thuộc
  layout bàn phím.
- Gõ văn bản từ bàn phím ảo điện thoại (kể cả tiếng Việt): `KEYEVENTF_UNICODE`.
- Ghi nhận phím và nút chuột đang giữ; **nhả tất cả** khi mất kết nối để tránh kẹt phím.
- Hỗ trợ Ctrl+Alt+Del qua `SendSAS` (cần Service chạy SYSTEM và chính sách cho phép).
- Kiểm tra giới hạn tọa độ, tần suất và loại sự kiện tại Host; không có lệnh
  nào ngoài input chuẩn.

## 4. Truyền tải

### 4.1. Tinh chỉnh WebRTC cho độ trễ cực thấp

WebRTC mặc định ưu tiên mượt cho gọi video. Phải chỉnh sang ưu tiên nhanh:

| Hạng mục | Thiết lập |
|---|---|
| Jitter buffer video | RTP header extension `playout-delay` min = max = 0; phía nhận đặt `jitterBufferTarget` thấp nhất |
| Jitter buffer âm thanh | Mức tối thiểu; chấp nhận đôi khi rè hơn là trễ |
| Bitrate khởi đầu | Đặt cao (ví dụ 8–15 Mbps trên LAN) qua `BitrateSettings`, tránh GCC tăng dần từ thấp |
| Min / max bitrate | Min đủ cho chữ đọc được, max theo mạng (LAN 30–50 Mbps) |
| Content hint | `detail` cho chế độ làm việc, `motion` cho chế độ xem video |
| Degradation preference | Chế độ làm việc: giữ độ phân giải. Chế độ video: giữ FPS |
| Mất gói | NACK + RTX bật; FlexFEC bật khi đi Internet có mất gói |
| Pacer | Cho phép burst lớn trên LAN để frame đi hết nhanh |
| Codec | Chỉ khai báo H.264 (và Opus) trong SDP, không thương lượng codec thừa |

### 4.2. DataChannel và định dạng gói

| Kênh | Chế độ | Nội dung |
|---|---|---|
| `motion` | unordered, `maxRetransmits = 0` | Di chuột, kéo, touch move, cursor position |
| `events` | ordered, reliable | Mouse down/up, click, key down/up, scroll, text |
| `control` | ordered, reliable | Đổi màn hình, chế độ chất lượng, hình dạng con trỏ, thống kê, ping đồng bộ đồng hồ |

Gói nhị phân:

``` text
| type: u8 | flags: u8 | seq: u16 | ts_ms: u32 | payload ... |
```

- Tọa độ chuột gửi dạng `u16` chuẩn hóa 0–65535 theo màn hình đang chọn.
- Kênh `motion`: chỉ gửi trạng thái mới nhất mỗi lần (gộp nhiều điểm trong
  một khung hiển thị); Host bỏ gói có `seq` cũ hơn gói đã xử lý.
- Kênh `events`: không bao giờ gộp hay bỏ mouse up, key up, touch end.

### 4.3. Kết nối P2P, STUN, TURN

1. Host luôn giữ WSS tới backend, nên nhận yêu cầu kết nối ngay.
2. Client yêu cầu kết nối; backend kiểm tra quyền, trả về TURN credential tạm
   thời cùng lúc để không tốn thêm một vòng.
3. Trao đổi SDP, dùng trickle ICE để bắt đầu kết nối trước khi gom xong candidate.
4. ICE ưu tiên đường trực tiếp (host/srflx), sau đó TURN UDP, cuối cùng TURN TLS 443.
5. Khi điện thoại đổi mạng (Wi-Fi ↔ 4G/5G): **ICE restart**, giữ nguyên phiên,
   không bắt người dùng kết nối lại.

TURN làm tăng băng thông máy chủ và có thể tăng độ trễ. Đặt TURN ở khu vực
gần người dùng (ví dụ Việt Nam / Singapore).

### 4.4. Phương án B: media qua UDP riêng

Nếu sau Giai đoạn 0, WebRTC đã tinh chỉnh vẫn chậm hơn mốc Moonlight/Sunshine
đáng kể (ví dụ trên 20 ms ở LAN), chuyển sang mô hình lai:

- Giữ ICE / STUN / TURN và DTLS để thông đường và trao khóa.
- Tự gửi video bằng RTP/UDP riêng, có FEC, gần như không jitter buffer,
  frame thiếu thì bỏ và yêu cầu intra-refresh.
- Tự viết điều khiển bitrate theo kiểu game streaming.

Đánh đổi: phải tự viết và kiểm thử phía Host, iOS và Android. Chỉ làm khi
số liệu đo cho thấy cần.

## 5. Ứng dụng điện thoại

### 5.1. iOS (làm trước)

- **Giải mã:** VideoToolbox (phần cứng), qua decoder của WebRTC iOS.
- **Hiển thị:** renderer Metal riêng (`CAMetalLayer`), không qua lớp trung gian.
  Trên iPhone ProMotion, đặt `CADisplayLink.preferredFrameRateRange` lên 120 Hz
  để frame mới hiện sớm nhất.
- **Âm thanh:** `AVAudioSession` chế độ playback, buffer thấp.
- **Vòng đời:** iOS không cho chạy nền lâu. Khi app vào nền thì tạm dừng video;
  khi quay lại thì ICE restart / kết nối lại nhanh bằng token còn hạn.
- **Bàn phím:** bàn phím ảo (hỗ trợ tiếng Việt qua unicode), thanh phím đặc biệt
  (Esc, Tab, Ctrl, Alt, Win, F1–F12, mũi tên), bàn phím vật lý Bluetooth qua
  `UIPress` / `GCKeyboard` gửi scancode.

### 5.2. Android (làm sau)

- **Giải mã:** MediaCodec phần cứng, bật `KEY_LOW_LATENCY` (Android 11+), cấu
  hình vendor low-latency khi có.
- **Hiển thị:** `SurfaceView` (không dùng `TextureView` vì thêm một bước compose).
- Dùng lại toàn bộ protocol, cử chỉ, logic adaptive và bộ test đã định nghĩa cho iOS.

### 5.3. Thao tác cảm ứng

Hai chế độ, người dùng chuyển nhanh:

| Cử chỉ | Chế độ touchpad (mặc định) | Chế độ chạm trực tiếp |
|---|---|---|
| Kéo 1 ngón | Di con trỏ (tương đối) | Di con trỏ tới điểm chạm |
| Chạm 1 ngón | Click trái | Click trái tại điểm chạm |
| Chạm 2 ngón | Click phải | Click phải |
| Kéo 2 ngón | Cuộn | Cuộn |
| Chạm giữ rồi kéo | Kéo thả | Kéo thả |
| Chụm 2 ngón | Phóng to khung nhìn trên điện thoại | Phóng to khung nhìn |

Phóng to xử lý trên điện thoại, không đổi độ phân giải máy tính.

### 5.4. Chuyển tọa độ

Khi không zoom, không crop:

``` text
desktopX = (touchX - videoLeft) / displayedWidth  * desktopWidth
desktopY = (touchY - videoTop)  / displayedHeight * desktopHeight
```

Khi có zoom/pan, letterbox hoặc xoay màn hình: dùng một ma trận transform
(view → video → desktop) và nghịch đảo để quy đổi. Kẹp kết quả trong vùng
màn hình hợp lệ trước khi gửi.

### 5.5. Nhiều màn hình

- Chọn màn hình cần xem; chuyển màn hình không cần kết nối lại.
- Tự cập nhật khi độ phân giải, hướng hoặc DPI thay đổi.

## 6. Thích nghi với mạng

### 6.1. Chỉ số theo dõi

RTT, packet loss, jitter, bitrate ước lượng (GCC), FPS từng khâu (capture,
encode, decode, render), thời gian encode, thời gian frame chờ, số frame bị
bỏ, độ trễ input tới Host.

### 6.2. Hai chế độ chất lượng

| Chế độ | Ưu tiên | Khi mạng yếu |
|---|---|---|
| **Làm việc** (mặc định) | Chữ sắc nét | Giữ độ phân giải, giảm FPS (60 → 30 → 15) |
| **Xem video / Mượt** | FPS ổn định | Giữ FPS, giảm độ phân giải (1080p → 900p → 720p) |
| **Tự động** | Phát hiện vùng chuyển động lớn để chuyển giữa hai chế độ | |

Chính sách chung:

- Mạng nghẽn kéo dài: ưu tiên input và frame mới nhất, không gửi dữ liệu cũ.
- Không dựa vào một chỉ số duy nhất; kết hợp thống kê WebRTC với số liệu nội bộ.
- Các ngưỡng cụ thể được hiệu chỉnh từ dữ liệu đo, không đặt cứng.

## 7. Backend (Go)

### 7.1. Thành phần

- **API + Signaling:** một service Go, không lưu trạng thái trong tiến trình,
  chạy nhiều instance sau load balancer.
- **PostgreSQL:** tài khoản, thiết bị, ghép cặp, quyền truy cập, log bảo mật.
- **Redis:** presence (TTL heartbeat), trạng thái phiên, Pub/Sub để chuyển
  message signaling khi Host và Client nối vào hai instance khác nhau.
- **coturn:** STUN/TURN, xác thực bằng credential tạm thời do API cấp.

### 7.2. Nhiệm vụ

- Đăng ký, đăng nhập (JWT ngắn hạn + refresh token).
- Đăng ký thiết bị Windows bằng cặp khóa do Host tự sinh.
- Ghép cặp bằng mã hoặc QR, có xác nhận trên máy tính.
- Theo dõi online/offline, tạo và kết thúc phiên, timeout.
- Chuyển tiếp SDP/ICE.
- Ghi log sự kiện bảo mật.

Không lưu mật khẩu Windows. Không có dữ liệu video/âm thanh đi qua backend.

## 8. Bảo mật

- Signaling qua HTTPS/WSS. Media và DataChannel mã hóa bằng DTLS-SRTP của WebRTC.
- **Chống MITM qua server:** Host ký DTLS fingerprint bằng khóa thiết bị; Client
  kiểm tra chữ ký bằng khóa công khai đã lưu khi ghép cặp. Server bị chiếm quyền
  cũng không chen vào được phiên.
- Ghép cặp có xác nhận trên máy tính; thu hồi thiết bị bất kỳ lúc nào.
- Tùy chọn mật khẩu truy cập không người trực (unattended) và 2FA cho tài khoản.
- Thông báo rõ trên Windows khi đang bị điều khiển, có nút ngắt ngay.
- Giới hạn số phiên, số lần đăng nhập sai, tần suất sự kiện input.
- Log bắt đầu/kết thúc phiên, thiết bị truy cập, IP.
- Kênh input chỉ nhận sự kiện chuột/bàn phím chuẩn, không có lệnh hệ thống.
- Bản cập nhật Host được ký số (code signing) và kiểm tra chữ ký trước khi cài.

## 9. Đo lường và benchmark

### 9.1. Cách đo

- **Glass-to-glass:** quay video tốc độ cao (240 FPS) cả màn hình máy tính và
  điện thoại đặt cạnh nhau, có đồng hồ ms trên máy tính; đếm chênh lệch.
- **Đo trong app:** dùng RTP extension `abs-capture-time` gắn thời điểm capture
  vào frame; đồng bộ đồng hồ hai đầu qua ping trên kênh `control`; hiển thị
  overlay độ trễ từng khâu.
- **Input-to-photon:** chạm trên điện thoại → nội dung thay đổi trên màn hình
  điện thoại (đo bằng camera tốc độ cao).

### 9.2. Kịch bản

1. Cùng máy Windows và điện thoại, cùng độ phân giải và FPS.
2. LAN Wi-Fi; Internet P2P; Internet qua TURN.
3. Mạng ổn định, mạng có jitter, mạng mất 1–5% gói (giả lập bằng clumsy/NetEm).
4. Làm việc văn phòng, cuộn trang web, xem video 60 FPS, game nhẹ.
5. So với **Moonlight/Sunshine**, **RustDesk**, **UltraViewer** trong cùng điều kiện.
6. Đo nhiều lần, báo cáo median và p95.

## 10. Lộ trình phát triển

### Giai đoạn 0: Spike (khoảng 2 tuần)

- Host C++: DXGI → NV12 → NVENC → libwebrtc, signaling tạm trong LAN.
- App iOS tối giản: nhận và hiển thị video.
- Đo glass-to-glass, so với Moonlight/Sunshine trên cùng máy.

**Điểm quyết định:** giữ WebRTC hay chuyển sang Phương án B (mục 4.4).

### Giai đoạn 1: Hình ảnh + điều khiển trên iOS (LAN)

- DataChannel, chuột, bàn phím, cảm ứng, hai chế độ thao tác.
- Con trỏ vẽ phía điện thoại.
- Mailbox frame mới nhất, intra-refresh.

**Kết quả:** điều khiển mượt trong mạng nội bộ.

### Giai đoạn 2: Âm thanh và nhiều màn hình

- WASAPI loopback, Opus, đồng bộ hình tiếng.
- Chọn màn hình, xử lý đổi độ phân giải/DPI.
- Chế độ Làm việc / Xem video.

**Kết quả:** xem video trên máy tính từ điện thoại có tiếng, mượt.

### Giai đoạn 3: Kết nối Internet

- Backend Go, PostgreSQL, Redis, coturn.
- Đăng ký thiết bị, ghép cặp, TURN credential tạm thời.
- ICE restart khi đổi mạng, reconnect.

**Kết quả:** kết nối được qua mọi loại mạng.

### Giai đoạn 4: Windows Service và tối ưu

- Service + Agent: màn hình khóa, đăng nhập, UAC, Ctrl+Alt+Del.
- Thêm QSV và AMF.
- Adaptive bitrate/FPS/resolution dựa trên số liệu đo.
- Kiểm thử trên nhiều GPU (NVIDIA, Intel, AMD) và nhiều iPhone.

**Kết quả:** dùng được như một sản phẩm remote desktop đầy đủ.

### Giai đoạn 5: Android

- App Kotlin dùng lại protocol, cử chỉ, logic adaptive.
- Kiểm thử trên nhiều dòng chip (Snapdragon, Exynos, MediaTek) vì độ trễ
  decoder khác nhau nhiều.

### Giai đoạn 6: Hoàn thiện

- Bảo mật nâng cao (2FA, unattended), log, auto-update có ký số.
- Kiểm thử chạy dài (nhiều giờ), xử lý lỗi driver, phát hành App Store / Google Play.

## 11. Rủi ro chính

| Rủi ro | Ảnh hưởng | Giảm thiểu |
|---|---|---|
| Build và tùy biến libwebrtc phức tạp | Chậm tiến độ | Cố định một milestone, script build tự động từ Giai đoạn 0 |
| WebRTC không đạt độ trễ mong muốn | Không đạt mục tiêu | Spike + Phương án B |
| Driver GPU khác nhau, lỗi DXGI | Mất hình, crash | Lớp phục hồi, fallback WGC, kiểm thử đa GPU |
| Decoder Android có độ trễ cao trên một số máy | Trễ không đều | Bật low-latency, danh sách thiết bị đã kiểm thử |
| Chi phí băng thông TURN | Chi phí vận hành | Tối đa P2P, giới hạn bitrate qua TURN |
| Video có DRM bị đen | Không xem được một số dịch vụ | Thông báo rõ cho người dùng |
| Duyệt App Store | Chậm phát hành | Tuân thủ hướng dẫn cho app remote desktop, mô tả rõ chức năng |

## 12. Kết luận

Kiến trúc chốt:

- **Windows Host:** C++20, Service + Agent.
- **Capture:** DXGI Desktop Duplication, không qua CPU.
- **Encode:** NVENC → QSV → AMF, H.264 cấu hình ultra-low-latency, intra-refresh.
- **Âm thanh:** WASAPI loopback + Opus.
- **Truyền tải:** libwebrtc tinh chỉnh độ trễ cực thấp; Phương án B là UDP riêng nếu cần.
- **iOS:** Swift, VideoToolbox, Metal. **Android:** Kotlin, MediaCodec low-latency, SurfaceView.
- **Backend:** Go + PostgreSQL + Redis + coturn.

Bốn nguyên tắc quan trọng nhất:

1. **Frame mới nhất luôn thắng:** không hàng đợi, không đệm thừa ở bất kỳ khâu nào.
2. **Input không bao giờ chờ video:** kênh điều khiển tách riêng, con trỏ vẽ cục bộ.
3. **Frame ở trên GPU từ đầu đến cuối:** capture, chuyển màu, encode, decode, render.
4. **Đo trước khi tối ưu:** mọi quyết định lớn (WebRTC hay UDP riêng, ngưỡng adaptive)
   dựa trên số liệu glass-to-glass thực tế.
