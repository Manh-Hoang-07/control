# Giao thức RemoteDesk (Giai đoạn 0)

Tài liệu này là "hợp đồng" chung giữa Windows Host (`pc/host`), client điều
khiển trên PC/trình duyệt (`pc/viewer`), app iOS (`mobile/ios`) và server
signaling (`server/signaling`). Mọi thay đổi giao thức phải sửa ở đây trước.

## 1. Signaling (JSON qua WebSocket, đường dẫn `/ws`)

Server chỉ chuyển tiếp. **Server không biết mật khẩu đúng**: Host tự kiểm tra
mật khẩu và quyết định chấp nhận hay từ chối. Mỗi Host tạo một khóa riêng khi
chạy lần đầu; signaling lưu hash khóa gắn với ID trong file registry. Host lưu
khóa bằng Windows DPAPI. Viewer không nhận hoặc cần biết khóa này.

### Host

| Hướng | Message |
|---|---|
| Host → Server | `{"type":"register","key":"<per-host-private-key>"}` |
| Server → Host | `{"type":"registered","id":"...","iceServers":[...]}` hoặc `{"type":"error","reason":"id-in-use\|unauthorized-host\|registry-error\|rate-limited"}` |
| Server → Host | `{"type":"connect","session":"s_xxx","password":"...","ip":"...","iceServers":[...]}` |
| Host → Server | `{"type":"accept","session":"s_xxx"}` / `{"type":"reject","session":"s_xxx","reason":"bad-password"}` |
| Host ↔ Server | `{"type":"signal","session":"s_xxx","data":{...}}` |
| Host → Server | `{"type":"bye","session":"s_xxx"}` |
| Server → Host | `{"type":"peer-left","session":"s_xxx"}` |

### Viewer (PC, trình duyệt, iOS, Android)

| Hướng | Message |
|---|---|
| Viewer → Server | `{"type":"connect","id":"123456789","password":"..."}` |
| Server → Viewer | `{"type":"accepted","iceServers":[...]}` / `{"type":"rejected","reason":"offline\|bad-password\|busy\|rate-limited"}` |
| Viewer ↔ Server | `{"type":"signal","data":{...}}` |
| Viewer → Server | `{"type":"bye"}` |
| Server → Viewer | `{"type":"peer-left"}` |

### Nội dung `data` của `signal`

- SDP: `{"sdp":"v=0...","sdpType":"offer"|"answer"}`
- ICE: `{"candidate":"candidate:...","mid":"0"}`

**Host luôn tạo offer** (Host có video track và tạo các DataChannel).
Viewer trả answer. TURN REST credentials (nếu bật) được tạo theo từng yêu cầu
kết nối, có hạn dùng 24 giờ và gửi cùng cấu hình ICE cho cả Host lẫn Viewer.

Server cấp ID mới cho khóa Host lần đầu đăng ký; những lần sau cùng khóa sẽ nhận
lại ID đã cấp. Host không thể tự chọn hoặc chiếm ID của Host khác. Registry cần
được sao lưu cùng với server. Việc đăng ký Host được giới hạn theo IP; triển khai
Internet phải dùng WSS để bảo vệ khóa khi truyền.

## 2. Media

- Video: H.264, payload type 96, `packetization-mode=1`, chỉ Host gửi.
- RTP header extension `playout-delay` (min = max = 0) để bộ nhận hiển thị
  frame ngay, không đệm.
- Con trỏ chuột **không** nằm trong video; gửi riêng qua DataChannel.

## 3. DataChannel

| Label | Tạo bởi | Chế độ | Nội dung |
|---|---|---|---|
| `motion` | Host | unordered, `maxRetransmits=0` | `MouseAbs` (viewer→host), `CursorPos` (host→viewer) |
| `events` | Host | ordered, reliable | `MouseButton`, `MouseWheel`, `Key`, `Text`, `ReleaseAll` |
| `control` | Host | ordered, reliable | Text JSON (xem 3.3) và binary `CursorShape` |
| `files` | Host | ordered, reliable | Text JSON điều phối truyền file/clipboard và binary file chunks |

### 3.1. Header nhị phân (little-endian)

```
| type: u8 | reserved: u8 | seq: u16 | payload ... |
```

`seq` tăng dần theo từng loại kênh của bên gửi. Trên kênh `motion`, bên nhận
bỏ gói có `seq` cũ hơn gói đã xử lý (so sánh có xét tràn số 16 bit).

### 3.2. Các loại message

| type | Tên | Payload |
|---|---|---|
| `0x01` | MouseAbs | `x: u16, y: u16` — tọa độ chuẩn hóa 0..65535 trên màn hình đang chia sẻ |
| `0x03` | MouseButton | `button: u8` (0 trái, 1 phải, 2 giữa, 3 X1, 4 X2), `down: u8` |
| `0x04` | MouseWheel | `dx: i16, dy: i16` — đơn vị WHEEL_DELTA (120 = 1 nấc). `dy > 0` = cuộn lên |
| `0x05` | Key | `scancode: u16` (Set 1; phím mở rộng có tiền tố `0xE0`, ví dụ `0xE048` = mũi tên lên), `down: u8` |
| `0x06` | Text | Chuỗi UTF-8 (gõ từ bàn phím ảo, kể cả tiếng Việt) |
| `0x07` | ReleaseAll | (trống) — nhả toàn bộ phím và nút chuột đang giữ |
| `0x81` | CursorPos | `x: u16, y: u16` (chuẩn hóa), `visible: u8` |
| `0x82` | CursorShape | `w: u16, h: u16, hotX: u16, hotY: u16`, rồi `w*h*4` byte RGBA |

### 3.3. Message JSON trên kênh `control`

| Hướng | Message |
|---|---|
| Host → Viewer | `{"t":"display","w":1920,"h":1080}` — kích thước màn hình thật |
| Viewer → Host | `{"t":"ping","ts":123.4}` → Host trả `{"t":"pong","ts":123.4}` |
| Viewer → Host | `{"t":"keyframe"}` — yêu cầu keyframe |
| Viewer → Host | `{"t":"quality","level":3}` — mức 1 (mượt) .. 5 (nét); Host đổi bitrate, FPS, độ rộng. Phiên mới bắt đầu ở mức 3 |

### 3.4. File và clipboard trên kênh `files`

Kênh `files` truyền dữ liệu trực tiếp giữa hai peer qua WebRTC DataChannel; signaling
server chỉ thiết lập kết nối, không nhận nội dung file/clipboard. Mỗi phiên chỉ xử lý
một file tại một thời điểm. Kích thước tối đa là 64 GiB/file với Host, viewer Windows và app iOS (viewer web chỉ nhận tối đa 64 MiB vì gom file trong RAM); payload mỗi chunk tối đa
32 KiB. Bên nhận luôn phải xác nhận trước khi file được truyền; Host cũng yêu cầu người
dùng chọn file hoặc nơi lưu file. Trình duyệt tải file qua liên kết lưu/tải xuống và app
iOS yêu cầu chọn nơi xuất file.

Các message điều khiển là JSON UTF-8:

| Hướng | `t` | Trường thêm | Ý nghĩa |
|---|---|---|---|
| Viewer → Host | `request-file` | — | Yêu cầu Host chọn file gửi về |
| Viewer → Host | `upload-offer` | `id`, `name`, `size` | Đề nghị gửi file lên Host |
| Host → Viewer | `file-offer` | `id`, `name`, `size` | Host đã chọn file; chờ Viewer đồng ý |
| Receiver → Sender | `file-accept` / `file-reject` | `id`, tùy chọn `reason` | Đồng ý hoặc từ chối |
| Sender → Receiver | `file-complete` | `id` | Đã gửi đủ chunks |
| Receiver → Sender | `file-done` | `id` | Người nhận đã xác nhận lưu file |
| Hai chiều | `file-error` / `file-cancel` | `id`, tùy chọn `reason` | Báo lỗi hoặc hủy transfer |
| Viewer → Host | `clipboard-request` | — | Yêu cầu đọc clipboard dạng văn bản của Host |
| Viewer → Host | `clipboard-set` | `text` | Đề nghị thay clipboard Host bằng văn bản |
| Host → Viewer | `clipboard-text` | `text` | Nội dung clipboard Host |
| Host → Viewer | `clipboard-result` | `ok` | Kết quả cập nhật clipboard Host |
| Host → Viewer | `clipboard-denied` / `clipboard-error` | — | Từ chối hoặc không đọc được clipboard |

`id` là 32 ký tự hex thường. Binary chunk có định dạng:

```
| transfer id: 32 ASCII bytes | sequence: u32 little-endian | payload: 1..32768 bytes |
```

Sequence bắt đầu từ 0, tăng liên tục. File được công nhận hoàn tất khi tổng payload đúng
bằng `size` và receiver gửi `file-done` sau khi xác nhận lưu file. Clipboard chỉ hỗ trợ văn bản UTF-8 tối đa 64 KiB;
Host hiển thị xác nhận trước khi đọc hoặc thay clipboard. Trên iOS, người dùng chọn thao
tác sao chép clipboard nhận được trước khi nội dung được đặt vào clipboard hệ thống.
