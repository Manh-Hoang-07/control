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
| Signaling server (Go) | Có email/mật khẩu, phiên bearer, danh sách thiết bị theo chủ tài khoản, mã ghép Host dùng một lần, quyền kết nối và TURN REST credential |
| Windows Host | Chạy được: DXGI Desktop Duplication, tự chuyển sang Windows Graphics Capture rồi GDI BitBlt khi backend trước không dùng được; GDI mặc định dùng DIB, đường ghi thẳng vào texture D3D chỉ chạy trong phép đo A/B; chuyển màu và mã hóa H.264 trên GPU (NVIDIA/Intel/AMD qua Media Foundation); WebRTC với playout-delay = 0; nhận chuột/phím/chữ |
| PC điều khiển PC | Web client đăng nhập tài khoản, chọn Host đã ghép trên Chrome/Edge |
| Điện thoại điều khiển PC | Web client trên Safari/Chrome và app iOS native dùng tài khoản, chọn Host đã ghép |

Luồng input Host hiện đưa sự kiện qua một worker riêng, theo dõi input desktop và gộp các gói di
chuyển chuột đang chờ để tránh hàng đợi cũ. Hành vi này đã build nhưng chưa được xác nhận end-to-end
trên màn hình khóa/đăng nhập.

**Đã kiểm thử trên máy phát triển** (laptop NVIDIA RTX A1000 + Intel UHD): Host chụp 1920×1200
qua Windows Graphics Capture, mã hóa bằng NVIDIA H.264 Encoder MFT, truyền P2P tới Chrome;
jitter buffer phía nhận ≈ 0,3 ms, giải mã ≈ 0,5 ms/frame.
`--diag` so sánh đường GDI DIB với đường ghi trực tiếp vào texture D3D trên desktop người dùng;
DXGI trả về `DXGI_ERROR_UNSUPPORTED` trên máy này. Trong lần đo gần nhất, cả hai đạt khoảng
30 FPS; lần A/B gần nhất ghi p95 là 33,36 ms (DIB) và 33,49 ms (D3D trực tiếp), gần như tương
đương trong phép thử ngắn. Chưa có bằng chứng đường D3D giảm độ trễ ổn định, nên Host vẫn mặc định
dùng DIB.
Chưa xác nhận A/B dưới SYSTEM/Winlogon hoặc so sánh CPU/RAM.
**Kiểm thử capture-only dưới SYSTEM (baseline trước tối ưu lịch frame):** khi màn hình khóa nền được
giữ khoảng 20 giây, GDI ghi 546 frame từ desktop `Default` (~26,5 FPS), pixel mẫu khác đen. Lúc mở
khóa, desktop `Winlogon` hiện 3 frame trong khoảng 0,22 giây; cần kiểm tra riêng màn hình nhập thông
tin Windows lâu hơn. Bản mới sửa lịch frame và chuyển desktop ngay khi BitBlt bị Access Denied; chưa
đo lại dưới SYSTEM.
`--diag-lock-screen` ghi thống kê pixel mẫu theo desktop; ở đường GDI trực tiếp, việc đọc pixel
kiểm thử dùng staging texture và chỉ bật trong chế độ chẩn đoán.
**Chưa kiểm thử:** điều khiển chuột/phím trên desktop khóa/đăng nhập, `SendSAS`, app iOS (cần build
trên GitHub Actions), kết nối qua Internet.

## Đăng nhập và ghép máy

1. Mở web client hoặc app iOS qua HTTPS, tạo tài khoản/đăng nhập. Mật khẩu tài khoản
   phải dài ít nhất 12 ký tự.
2. Chọn **Ghép máy Host mới** để tạo mã dùng một lần (hết hạn sau 10 phút).
3. Trên máy Windows cần điều khiển, chạy `RemoteDeskHost-Setup.exe` bằng quyền
   Administrator, nhập URL WSS và mã vừa tạo. Bộ cài đăng ký Windows Service
   chạy tự động cùng máy, rồi khởi chạy Host ẩn trong phiên người dùng đang đăng nhập:

   ```powershell
   RemoteDeskHost-Setup.exe
   ```

4. Host đăng ký và hiện trong danh sách tài khoản. Chọn máy để kết nối; không cần
   nhập ID/mật khẩu riêng cho máy đã ghép.

Bộ cài được tạo tại `dist/RemoteDeskHost-Setup.exe` khi build Windows và được đính
kèm trong artifact `remotedesk-host-windows-x64` của GitHub Actions. Đây là bản chưa
ký số nên Windows có thể cảnh báo SmartScreen. Service chạy dưới LocalSystem và
khởi chạy Host cũng bằng SYSTEM trong phiên console, để xem và điều khiển được màn hình
khóa, đăng nhập và UAC (chưa kiểm thử end-to-end). Hộp thoại chọn file và clipboard chạy
trong tiến trình phụ mang quyền người dùng, và bị từ chối khi máy đang khóa.
Service tự khởi động lại Host nếu tiến trình thoát; khi tiếp quản, nó dừng Host cũ trong thư mục cài RemoteDesk
ở cùng phiên để tránh đăng ký trùng ID. Cài đặt cần quyền Administrator; gỡ bộ cài sẽ dừng và xóa Service.
Khi cài lại Host đã ghép, có thể để trống mã ghép. Identity được lưu cho cả máy tại
`%ProgramData%\RemoteDesk\secure` (chỉ SYSTEM và Administrators đọc được, mã hóa bằng
DPAPI phạm vi máy); lần chạy đầu sau khi nâng cấp, identity cũ trong
`%LOCALAPPDATA%\RemoteDesk` được chuyển sang đó nên ID không đổi.
Nếu Host chưa xuất hiện online, kiểm tra trạng thái bằng
`Get-Service RemoteDeskHost` và xem log tại `%ProgramData%\RemoteDesk\service.log`
(cần quyền Administrator) cùng `%ProgramData%\RemoteDesk\host.log` (mở trực tiếp theo
đường dẫn; thư mục không cho người dùng thường liệt kê).

Giữ nguyên `%ProgramData%\RemoteDesk\secure` khi cập nhật Host để giữ identity/ID. Mã ghép
chỉ dùng một lần và phải được nhập trên máy Windows dự định ghép. Account store
được lưu tại `/var/lib/remotedesk/accounts.json` khi cài VPS bằng installer; sao
lưu file này cùng `hosts.json`.

**Lưu ý:** account login và ghép máy bắt buộc HTTPS/WSS. Không dùng HTTP/WS công khai.
Host chưa ghép vẫn giữ đường tương thích ID/mật khẩu cũ cho các client cũ; ứng dụng
mới chỉ hiển thị và kết nối các Host thuộc tài khoản. Nếu VPS chưa có phiên bản mới,
cần triển khai server trước khi sử dụng luồng này.

## Chạy thử trong mạng LAN (legacy)

### 1. Signaling server

Host tự tạo khóa riêng lần đầu chạy; signaling server cấp ID và lưu hash khóa trong
registry. Khóa được bảo vệ bằng Windows DPAPI theo tài khoản Windows hiện tại.
Giữ lại registry để ID tiếp tục hoạt động sau khi server khởi động lại.

```powershell
cd server\signaling
go build -o signaling.exe .
.\signaling.exe -addr :8080 -web ..\..\pc\viewer -host-registry data\hosts.json -account-store data\accounts.json
```

Account API cần HTTPS trực tiếp hoặc reverse proxy TLS tin cậy; lệnh trên chỉ phù hợp
kiểm thử server/Host legacy trong LAN, không bật account login qua HTTP. Client legacy
cũ mới dùng được luồng ID/mật khẩu trên cấu hình này.
Lần đầu chạy, chỉ mở cổng cho mạng Private.
Không xóa hoặc công khai `server\signaling\data\hosts.json`; file này giữ liên
kết giữa ID và khóa riêng của từng Host.

### 2. Windows Host (trên máy cần điều khiển)

Build (cần Visual Studio Build Tools C++, CMake, vcpkg):

```powershell
cmake -S pc\host -B pc\host\build -A x64 -DCMAKE_TOOLCHAIN_FILE=D:/Source/vcpkg/scripts/buildsystems/vcpkg.cmake
cmake --build pc\host\build --config Release
```

Chạy Host chưa ghép (legacy) bằng terminal của bạn:

```powershell
pc\host\build\Release\remotedesk-host.exe --server ws://192.168.0.102:8080/ws
```

Host chưa ghép in ra **ID máy** và mật khẩu legacy. Để chuyển sang tài khoản,
tạo mã ghép trong client và chạy Host mới với `--pair-code` như hướng dẫn bên trên.
Lần đầu chạy, Host tự đăng ký và server cấp ID.
Muốn giữ ID khi cập nhật EXE, chạy dưới cùng tài khoản Windows và giữ nguyên dữ
liệu trong `%LOCALAPPDATA%\RemoteDesk`. Cài trên máy hoặc tài khoản Windows khác
sẽ tạo identity/ID mới.
Các tùy chọn khác: `--fps 60`, `--bitrate 12000` (kbps), `--max-width 1920`, `--output N`, `--list`,
`--diag`. Phép thử `--diag-lock-screen` chạy GDI capture-only trong 60 giây; để kiểm tra desktop khóa,
chạy elevated dưới SYSTEM tương tác với desktop console.
Log ghi tại `%LOCALAPPDATA%\RemoteDesk\host.log`.

File `remotedesk-host.exe` link tĩnh: máy khác chỉ cần copy file này, **không** cần cài Visual Studio,
Go hay thư viện nào.

### 3. Điều khiển

Mở web client hoặc app iOS qua HTTPS, đăng nhập tài khoản và chọn Host đang online.
Host chưa ghép không xuất hiện trong danh sách tài khoản.

Thao tác trên điện thoại:

| Cử chỉ | Touchpad (mặc định) | Chạm trực tiếp |
|---|---|---|
| Kéo 1 ngón | Di con trỏ | Kéo thả tại điểm chạm |
| Chạm 1 ngón | Click trái | Click trái tại điểm chạm |
| Chạm 2 ngón | Click phải | Click phải |
| Kéo 2 ngón | Cuộn | Cuộn |
| Giữ rồi kéo | Kéo thả | Giữ = click phải |
| Chụm 2 ngón | Phóng to khung nhìn | Phóng to khung nhìn |

### Mượt hay nét

Web, app Windows (**Phiên → Mượt / Nét…**) và app iOS có thanh kéo 5 mức, đổi được ngay trong phiên
và được nhớ cho lần sau. Mạng yếu thì kéo về phía **Mượt**.

| Mức | Rộng tối đa | FPS | Bitrate |
|---|---|---|---|
| 1 | 960 | 15 | 0,5 Mbps |
| 2 | 1280 | 24 | 1,2 Mbps |
| 3 (mặc định) | 1600 | 30 | 3 Mbps |
| 4 | 1920 | 30 | 6 Mbps |
| 5 | theo tham số Host (mặc định 1920, 60 fps, 12 Mbps) | | |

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

- Host được quản lý bởi Windows Service và chạy ẩn bằng SYSTEM trong phiên console. Điều khiển màn
  hình khóa, hộp thoại UAC và màn hình đăng nhập đã triển khai nhưng chưa xác nhận trên máy thật;
  Ctrl+Alt+Del từ xa chưa hoạt động; xem [kế hoạch Host màn hình khóa](docs/ke_hoach_lock_screen.md).
- Chưa có âm thanh (Giai đoạn 2), chưa triển khai/kiểm thử TURN. Signaling đã hỗ trợ cấp TURN REST
  credential ngắn hạn khi được cấu hình; xem [kế hoạch Internet](docs/ke_hoach_internet.md).
- Bitrate cố định, chưa tự thích nghi theo mạng.
- Kết nối signaling trong LAN dùng `ws://` (không mã hóa), chỉ phù hợp mạng tin cậy. Media và điều khiển
  luôn được mã hóa DTLS-SRTP. Khi đưa ra Internet phải dùng `wss://` với chứng chỉ thật; xem
  [kế hoạch triển khai Internet](docs/ke_hoach_internet.md).
- Video có DRM (Netflix…) sẽ bị đen.

### 3. Viewer Windows (điều khiển Windows từ Windows)

App native `pc/viewer-native` (C++): đăng nhập tài khoản, chọn máy, xem video giải mã bằng GPU,
gửi chuột/phím (kể cả phím Win, Alt+Tab), truyền file lớn tới 64 GiB ghi thẳng ra đĩa (kéo-thả được),
clipboard văn bản. Build giống Host:

```powershell
cmake -S pc\viewer-native -B pc\viewer-native\build -A x64 -DCMAKE_TOOLCHAIN_FILE=D:/Source/vcpkg/scripts/buildsystems/vcpkg.cmake
cmake --build pc\viewer-native\build --config Release
```

Bộ cài: `pc\viewer-native\installer\RemoteDeskViewer.iss` (Inno Setup) → `dist\RemoteDeskViewer-Setup.exe`.
Phím tắt trong phiên: `Ctrl+Alt+Enter` toàn màn hình, `Ctrl+Alt+F12` bật/tắt gửi phím hệ thống.
Log: `%LOCALAPPDATA%\RemoteDesk\viewer.log`. Chưa kiểm thử end-to-end giữa hai máy thật.
