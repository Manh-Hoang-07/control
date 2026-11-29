# RemoteDesk

Điều khiển máy tính Windows từ điện thoại (iOS, Android) hoặc từ máy tính khác, qua WebRTC,
ưu tiên độ trễ cực thấp. Kế hoạch tổng thể: [docs/ke_hoach.md](docs/ke_hoach.md).
Giao thức chung: [docs/protocol.md](docs/protocol.md).

## Cấu trúc

```
RemoteDesk/
├── pc/
│   ├── host/        Windows Host (C++20): chụp màn hình, mã hóa H.264 bằng GPU, WebRTC, nhận điều khiển
│   └── viewer/      Client điều khiển chạy trên trình duyệt (PC + điện thoại)
├── mobile/
│   ├── ios/         App iOS native (Swift + WebRTC), build trên GitHub Actions
│   └── android/     App Android native (Giai đoạn 5)
├── server/
│   └── signaling/   Signaling server (Go), đồng thời phục vụ web client
├── docs/            Kế hoạch, giao thức
└── .github/workflows/  CI: build iOS (macOS), Host + server (Windows/Linux)
```

## Đã có ở Giai đoạn 0

| Thành phần | Trạng thái |
|---|---|
| Signaling server (Go) | Chạy được: tự đăng ký từng Host bằng khóa riêng, lưu registry bền vững, chuyển tiếp SDP/ICE, có thể cấp TURN REST credential ngắn hạn |
| Windows Host | Chạy được: DXGI Desktop Duplication, tự chuyển sang Windows Graphics Capture khi DXGI không dùng được; chuyển màu và mã hóa H.264 hoàn toàn trên GPU (NVIDIA/Intel/AMD qua Media Foundation); WebRTC với playout-delay = 0; nhận chuột/phím/chữ |
| PC điều khiển PC | Dùng web client trên Chrome/Edge (chuột, bàn phím, Keyboard Lock khi toàn màn hình) |
| Điện thoại điều khiển PC | Web client trên Safari/Chrome (chạy ngay) và app iOS native (build qua GitHub Actions) |

**Đã kiểm thử trên máy phát triển** (laptop NVIDIA RTX A1000 + Intel UHD): Host chụp 1920×1200
qua Windows Graphics Capture, mã hóa bằng NVIDIA H.264 Encoder MFT, truyền P2P tới Chrome;
jitter buffer phía nhận ≈ 0,3 ms, giải mã ≈ 0,5 ms/frame.
**Chưa kiểm thử:** gửi chuột/phím thật, app iOS (cần build trên GitHub Actions), kết nối qua Internet.

## Chạy thử trong mạng LAN

### 1. Signaling server

Host tự tạo một khóa riêng lần đầu chạy; signaling server cấp ID và lưu hash
khóa trong registry. Khóa được bảo vệ bằng Windows DPAPI theo tài khoản Windows
hiện tại. Người điều khiển vẫn chỉ cần nhập ID và mật khẩu. Giữ lại file registry
và sao lưu định kỳ để ID tiếp tục hoạt động sau khi server khởi động lại.

```powershell
cd server\signaling
go build -o signaling.exe .
.\signaling.exe -addr :8080 -web ..\..\pc\viewer -host-registry data\hosts.json
```

Server in ra các địa chỉ để mở trên PC/điện thoại, ví dụ `http://192.168.0.102:8080`.
Lần đầu chạy, cho phép Windows Firewall mở cổng 8080 cho mạng Private.
Không xóa hoặc công khai `server\signaling\data\hosts.json`; file này giữ liên
kết giữa ID và khóa riêng của từng Host.

### 2. Windows Host (trên máy cần điều khiển)

Build (cần Visual Studio Build Tools C++, CMake, vcpkg):

```powershell
cmake -S pc\host -B pc\host\build -A x64 -DCMAKE_TOOLCHAIN_FILE=D:/Source/vcpkg/scripts/buildsystems/vcpkg.cmake
cmake --build pc\host\build --config Release
```

Chạy (mở bằng Explorer hoặc terminal của bạn, **không** chạy từ tiến trình nền bị giới hạn quyền):

```powershell
pc\host\build\Release\remotedesk-host.exe --server ws://192.168.0.102:8080/ws
```

Host in ra **ID máy** và **mật khẩu** (mật khẩu đổi mỗi lần chạy, hoặc đặt cố định bằng `--password`).
Chỉ cần gửi file EXE cho máy mới: lần đầu chạy, Host tự đăng ký và server cấp ID.
Muốn giữ ID khi cập nhật EXE, chạy dưới cùng tài khoản Windows và giữ nguyên dữ
liệu trong `%LOCALAPPDATA%\RemoteDesk`. Cài trên máy hoặc tài khoản Windows khác
sẽ tạo identity/ID mới.
Các tùy chọn khác: `--fps 60`, `--bitrate 12000` (kbps), `--max-width 1920`, `--output N`, `--list`, `--diag`.
Log ghi tại `%LOCALAPPDATA%\RemoteDesk\host.log`.

File `remotedesk-host.exe` link tĩnh: máy khác chỉ cần copy file này, **không** cần cài Visual Studio,
Go hay thư viện nào.

### 3. Điều khiển

- **Từ PC khác hoặc điện thoại (trình duyệt):** mở `http://<ip-server>:8080`, nhập ID và mật khẩu.
- **Từ app iOS:** nhập Signaling URL `ws://<ip-server>:8080/ws`, ID, mật khẩu.

Thao tác trên điện thoại:

| Cử chỉ | Touchpad (mặc định) | Chạm trực tiếp |
|---|---|---|
| Kéo 1 ngón | Di con trỏ | Kéo thả tại điểm chạm |
| Chạm 1 ngón | Click trái | Click trái tại điểm chạm |
| Chạm 2 ngón | Click phải | Click phải |
| Kéo 2 ngón | Cuộn | Cuộn |
| Giữ rồi kéo | Kéo thả | Giữ = click phải |
| Chụm 2 ngón | Phóng to khung nhìn | Phóng to khung nhìn |

### Truyền file và clipboard

Trong phiên điều khiển, web client có các nút gửi/lấy file và gửi/đọc clipboard; app iOS
có menu `⇄` trên thanh công cụ. Mỗi lần chỉ truyền một file, tối đa 64 MiB. Máy nhận phải
xác nhận file và chọn nơi lưu; Host phải chọn file khi gửi hoặc nơi lưu khi nhận. Clipboard
chỉ truyền văn bản tối đa 64 KiB và Host xác nhận trước khi đọc/thay nội dung clipboard.
File đi trực tiếp qua DataChannel WebRTC đã mã hóa, không qua signaling server. Trên web,
sau khi nhận file hãy bấm liên kết tải xuống; iOS sẽ mở hộp thoại chọn nơi xuất file.

## App iOS qua GitHub Actions

Workflow `.github/workflows/ios.yml` chạy trên macOS: sinh Xcode project bằng XcodeGen, build và
xuất **IPA chưa ký** (artifact `RemoteDesk-ios-unsigned`).

Để cài lên iPhone thật cần ký số:

- **Cách nhanh để thử:** cài IPA chưa ký bằng Sideloadly/AltStore với Apple ID cá nhân
  (hết hạn sau 7 ngày).
- **Cách chính thức:** tài khoản Apple Developer (99 USD/năm), thêm chứng chỉ và provisioning
  profile vào GitHub Secrets, rồi bật bước ký và upload TestFlight trong workflow.

## Giới hạn hiện tại (Giai đoạn 0)

- Host chạy như ứng dụng thường, chưa phải Windows Service: chưa điều khiển được màn hình khóa,
  hộp thoại UAC, màn hình đăng nhập (Giai đoạn 4).
- Chưa có âm thanh (Giai đoạn 2), chưa triển khai/kiểm thử TURN. Signaling đã hỗ trợ cấp TURN REST
  credential ngắn hạn khi được cấu hình; xem [kế hoạch Internet](docs/ke_hoach_internet.md).
- Bitrate cố định, chưa tự thích nghi theo mạng.
- Kết nối signaling trong LAN dùng `ws://` (không mã hóa), chỉ phù hợp mạng tin cậy. Media và điều khiển
  luôn được mã hóa DTLS-SRTP. Khi đưa ra Internet phải dùng `wss://` với chứng chỉ thật; xem
  [kế hoạch triển khai Internet](docs/ke_hoach_internet.md).
- Video có DRM (Netflix…) sẽ bị đen.
