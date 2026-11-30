# Kế hoạch triển khai RemoteDesk qua Internet

## Mục tiêu và trải nghiệm

Người điều khiển đăng nhập bằng **email/mật khẩu tài khoản**, sau đó chọn các
Host đã ghép với tài khoản. Mỗi Host tự tạo khóa riêng và signaling server cấp ID;
việc ghép dùng mã một lần có hạn 10 phút. Host chưa ghép vẫn giữ đường tương thích
ID/mật khẩu cũ trong giai đoạn chuyển đổi.

Signaling server quản lý tài khoản/quyền thiết bị và chuyển SDP/ICE. Video và input
đi WebRTC trực tiếp khi có thể; khi NAT/firewall không cho P2P thì dùng TURN. Host
không cần mở cổng inbound trên router gia đình.

## Có bắt buộc thuê VPS không?

Không. Cần một điểm signaling mà cả hai máy truy cập được, nhưng điểm đó có thể
là máy ở nhà/NAS nếu có public IP và cấu hình router/HTTPS phù hợp. Nếu ISP dùng
CGNAT hoặc NAT khó, tự host ở nhà có thể không truy cập được từ Internet.

- **Không VPS, chỉ P2P:** tự host signaling ở nhà, cấu hình port forwarding và
  DDNS, dùng WSS với chứng chỉ hợp lệ. Không mở cổng trên máy Host để truyền
  video; WebRTC cố gắng kết nối trực tiếp. Kết nối có thể thất bại với một số
  NAT/firewall vì không có TURN relay.
- **Không cấu hình router:** dùng overlay VPN như Tailscale/ZeroTier cho hai máy.
  Đây không còn là truy cập Internet công khai chỉ bằng ID; cả hai máy phải tham
  gia overlay và dịch vụ điều phối bên thứ ba vẫn được sử dụng.
- **Muốn hoạt động ổn định qua nhiều loại mạng:** cần signaling công khai và
  TURN dự phòng. Có thể tự host cả hai ở nhà nếu public IP/port forwarding khả
  thi; VPS là phương án dễ quản lý hơn, không phải yêu cầu bắt buộc.

## Trạng thái hiện tại và giới hạn

- Host tự sinh khóa riêng lần đầu, bảo vệ khóa bằng Windows DPAPI và gửi khóa qua
  signaling để đăng ký ID. Server chỉ lưu SHA-256 của khóa trong
  `data/hosts.json`; registry phải được sao lưu/phục hồi cùng server.
- Server hỗ trợ email/mật khẩu, bearer session, danh sách Host theo tài khoản và
  mã ghép Host dùng một lần; account store nằm ở `data/accounts.json`. Host mới
  hỗ trợ ghép bằng `--pair-code` và bỏ yêu cầu mật khẩu riêng khi tài khoản được
  xác thực. Ứng dụng web/iOS đăng nhập và chọn thiết bị.
- Account login và ghép máy yêu cầu HTTPS/WSS. Server kiểm tra chủ sở hữu trước
  khi gửi quyền kết nối tới Host; signaling server và reverse proxy vẫn thuộc
  ranh giới tin cậy.
- Server cấp ID mới cho khóa Host lần đầu và giới hạn số lần đăng ký theo IP.
  Vì không có mã mời/tài khoản, cần WSS và theo dõi dung lượng registry nếu mở
  server công khai; người ngoài có thể đăng ký Host mới nhưng không thể chọn hay
  chiếm ID đã được cấp cho Host khác.
- Signaling có thể chạy sau reverse proxy TLS, nhưng server hiện không tự cấp
  chứng chỉ công khai.
- Signaling đã hỗ trợ cấp coturn REST credential có hạn dùng 24 giờ bằng
  `REMOTEDESK_TURN_SECRET`; cần cấu hình coturn và kiểm thử thực tế trước khi dùng.
- Chưa có cơ chế gia hạn TURN credential trong phiên đang chạy; phiên dài hơn
  24 giờ cần kiểm thử hoặc phải có giới hạn thời lượng/gia hạn trước khi phát hành.
- TURN username/password tĩnh (`-turn-user`/`-turn-pass`) vẫn có cho thử nghiệm,
  nhưng không dùng cách đó khi triển khai Internet.
- Chưa có Android native, audio, thích nghi bitrate, xác minh email/khôi phục mật
  khẩu, chia sẻ thiết bị, hoặc kiểm thử end-to-end account qua Internet.

## Giai đoạn 1 — Chuẩn bị endpoint và WSS

### Cài nhanh trên VPS Ubuntu

Repo có script `deploy/vps/install-ubuntu.sh` để cài signaling, web client và
coturn trên Ubuntu amd64/arm64. Script tự nhận Nginx hoặc Caddy đang hoạt động:
với Nginx, nó thêm virtual host cho subdomain và lấy chứng chỉ Let's Encrypt;
với Caddy, nó thêm site vào cấu hình hiện có; chỉ cài Caddy mới khi 80/443 chưa
bị dịch vụ khác chiếm. Trước khi chạy:

1. Tạo DNS A record `remote.monmon.io.vn` trỏ **trực tiếp** tới IPv4 VPS; không
   bật proxy CDN cho subdomain này vì coturn cần địa chỉ VPS thật. Nếu có AAAA
   record thì nó cũng phải trỏ đúng VPS.
2. Tải script từ repo, đọc nội dung rồi chạy bằng root:

   ```bash
   curl -fsSLo install-remotedesk-vps.sh \
     https://raw.githubusercontent.com/Manh-Hoang-07/control/main/deploy/vps/install-ubuntu.sh
   less install-remotedesk-vps.sh
   sudo bash install-remotedesk-vps.sh remote.monmon.io.vn
   ```

3. TCP 80/443 tiếp tục do Nginx dùng chung theo hostname; mở thêm ở firewall
   nhà cung cấp VPS UDP/TCP 3478 và UDP 49160-49200 cho TURN. Script không tự
   đổi firewall để tránh khóa quyền SSH.
4. Kiểm tra `https://remote.monmon.io.vn/healthz` trả `ok`, rồi xem trạng thái
   bằng `systemctl status remotedesk-signaling remotedesk-turn nginx`.

Script tự lấy mã nguồn từ nhánh `main`, cài Go đúng phiên bản trong `go.mod`,
build signaling, tạo khóa TURN ngẫu nhiên và cài các dịch vụ systemd. Mã nguồn,
binary, web client và Go được cài ở `/var/opt/remotedesk`. Với Nginx, cấu hình
mới được đặt riêng tại `/etc/nginx/conf.d/remotedesk.conf`, chuyển HTTPS/WSS về
`127.0.0.1:8080` và không thay virtual host hiện hữu. Registry Host nằm ở
`/var/lib/remotedesk/hosts.json`; tài khoản và ghép thiết bị được lưu trong
`/var/lib/remotedesk/accounts.json`. Hai file JSON này được bảo vệ bằng quyền
file của service, PostgreSQL không cần thiết và installer không cài/sửa DB.
Secret TURN nằm trong `/etc/remotedesk/` và không được đưa lên GitHub. Nếu gặp
cấu hình Nginx/Caddy/Coturn không tương thích, script dừng thay vì tự ghi đè.

Lưu ý: thay đổi tài khoản/ghép Host hiện có trong mã nguồn nhưng chưa được triển
khai hoặc kiểm thử end-to-end trên VPS. Chưa có xác minh email, khôi phục mật khẩu,
thu hồi thiết bị qua UI hay chia sẻ Host; chưa nên coi đây là dịch vụ public nhiều
người dùng cho đến khi hoàn tất kiểm thử và bổ sung các quy trình này.

1. Chọn điểm signaling có thể truy cập công khai: VPS, máy chủ/NAS tại nhà có
   public IP, hoặc dịch vụ hạ tầng phù hợp. Nếu tự host tại nhà, kiểm tra CGNAT
   và cấu hình port forwarding. Trỏ tên miền, ví dụ `remote.example.com`, tới
   endpoint đó.
2. Chạy signaling trên loopback, ví dụ `127.0.0.1:8080`, không mở trực tiếp cổng
   này ra Internet.
3. Đặt Caddy hoặc reverse proxy tương đương trước signaling để tự cấp/gia hạn
   chứng chỉ TLS và chuyển tiếp WebSocket. Ví dụ Caddy:

   ```caddy
   remote.example.com {
       reverse_proxy 127.0.0.1:8080
   }
   ```

   Khi Caddy và signaling cùng máy, chạy signaling với
   `-trusted-proxy "127.0.0.1/32,::1/128"` để rate limit dùng IP client thật.
   Chỉ khai báo CIDR của proxy do bạn quản lý; không tin header forwarded từ
   Internet trực tiếp.

4. Chỉ mở TCP 80/443 cho web client và WSS. Dùng
   `wss://remote.example.com/ws` trên Host và app iOS; trình duyệt truy cập
   `https://remote.example.com`.
5. Đặt đường dẫn registry bền vững, ví dụ `-host-registry data/hosts.json`;
   giới hạn quyền đọc/ghi file và sao lưu định kỳ. Host tự đăng ký bằng khóa
   riêng được bảo vệ bởi DPAPI, không cần provision token chung.
6. Kiểm tra chứng chỉ được gia hạn, Origin không bị nới lỏng, endpoint `/healthz`
   không làm lộ thông tin nhạy cảm. Host chỉ kết nối outbound tới signaling.

Ví dụ chạy signaling với registry nằm trên đĩa:

```powershell
.\signaling.exe -addr 127.0.0.1:8080 `
    -host-registry data\hosts.json `
    -trusted-proxy "127.0.0.1/32,::1/128"
```

**Điều kiện hoàn tất:** trình duyệt và iOS kết nối được qua WSS; Host tự đăng ký
lần đầu và nhận ID từ server; khóa riêng nhận lại đúng ID sau khi signaling khởi
động lại; registry còn nguyên.

## Giai đoạn 2 — Triển khai và kiểm thử TURN

1. Triển khai coturn trên VPS riêng hoặc cùng vùng mạng; cấu hình giới hạn băng
   thông, relay ports và giám sát mức sử dụng. Bật `use-auth-secret` và đặt
   `static-auth-secret` trong coturn.
2. Mở các cổng TURN cần thiết theo cấu hình triển khai: thường là UDP/TCP 3478,
   dải UDP relay đã giới hạn, và TLS 5349 hoặc TLS 443 nếu cần đi qua mạng chặn
   UDP.
3. Đặt cùng secret coturn trong biến môi trường `REMOTEDESK_TURN_SECRET` của
   signaling; bật TURN bằng `-turn turn:turn.example.com:3478?transport=udp`
   (hoặc URL TLS phù hợp). Không đồng thời dùng `-turn-user`/`-turn-pass`.
   Secret này phải trùng `static-auth-secret` trong coturn; không truyền secret
   dài hạn như một command-line argument:

   ```powershell
   $env:REMOTEDESK_TURN_SECRET = "<coturn-static-auth-secret>"
   .\signaling.exe -addr 127.0.0.1:8080 `
       -trusted-proxy "127.0.0.1/32,::1/128" `
       -turn "turn:turn.example.com:3478?transport=udp"
   ```

4. Signaling tạo TURN REST credential có hạn dùng 24 giờ cho mỗi yêu cầu kết
   nối và gửi ICE config tương ứng cho Host lẫn Viewer. Secret coturn dài hạn
   không được gửi tới client.
5. Kiểm thử theo ba đường: P2P LAN, P2P Internet và TURN relay trong mạng chặn
   UDP hoặc NAT đối xứng. Theo dõi chi phí băng thông TURN.

**Điều kiện hoàn tất:** phiên vẫn kết nối được khi P2P thất bại; credential hết
hạn không dùng lại được; thống kê phân biệt P2P và relay.

## Giai đoạn 3 — Gia cố trước khi mở rộng sử dụng

- Bổ sung quy trình quản trị thu hồi/đổi khóa Host và chống lạm dụng đăng ký mới
  (quota, giám sát, hoặc mã mời tùy mô hình triển khai). Hiện registry khóa ID
  vào hash của khóa Host nhưng chưa có giao diện thu hồi.
- Thêm timeout cho yêu cầu kết nối chưa được Host chấp nhận, giới hạn tổng số
  kết nối/phiên và dọn trạng thái cũ; có cảnh báo khi queue gửi bị đầy.
- Quy định thời lượng phiên hoặc bổ sung quy trình gia hạn TURN credential để
  phiên dài ngày không mất relay khi credential hết hạn.
- Bảo vệ secret trên Windows bằng cơ chế lưu trữ phù hợp tài khoản/service; tránh
  đặt secret trong command line hoặc file cấu hình đọc được bởi mọi người dùng.
- Bổ sung xác minh email, đổi/khôi phục mật khẩu và thu hồi mọi phiên tài khoản;
  hiện session mất hiệu lực khi signaling khởi động lại và chưa có khôi phục.
- Thêm log vận hành tối thiểu (thời điểm, kết quả, Host ID đã che một phần), giới
  hạn truy cập log, xoay vòng log và quy trình ứng phó khi token/chứng chỉ bị lộ.
- Cân nhắc reverse proxy/WAF và giới hạn kết nối; cấu hình rate limit đúng khi
  server đứng sau proxy, không tin `X-Forwarded-For` từ nguồn không tin cậy.

## Giai đoạn 4 — Kiểm thử và phát hành

Kiểm thử tối thiểu trên Windows 10/11, iOS Safari/app, Chrome/Edge desktop và
điện thoại Android qua trình duyệt:

- Đăng ký/đăng nhập, token hết hạn/đăng xuất, mã ghép đúng/sai/hết hạn/dùng lại,
  quyền chủ tài khoản, Host online/offline/bận, reconnect và signaling restart.
- Mạng Wi-Fi gia đình, mạng di động, VPN, NAT khó, UDP bị chặn, mất gói và
  chuyển mạng khi phiên đang mở.
- Chuột, kéo-thả, cuộn, phím sticky, gõ tiếng Việt, khóa màn hình/đổi độ phân
  giải; xác nhận mọi phím/nút được nhả khi ngắt kết nối.
- Kiểm tra tải CPU/GPU, độ trễ, bitrate, dung lượng TURN và thời gian hoạt động
  dài; đặt giới hạn sử dụng/chi phí trước khi mời người dùng.
- Chạy test giao thức chung giữa Go, C++ Host, JavaScript viewer và Swift client;
  build iOS trên macOS CI và ký artifact phát hành.

## Sơ đồ luồng dự kiến

```text
Viewer -- HTTPS/WSS --> Reverse proxy TLS --> Signaling
                                             |
Host ----------- WSS outbound ---------------+
  \________ WebRTC P2P (DTLS-SRTP) _________/
  \________ TURN relay khi P2P thất bại ____/
```

Chỉ nên mở dịch vụ cho người dùng ngoài nhóm thử nghiệm sau khi hoàn tất các
điều kiện WSS, TURN credential ngắn hạn, kiểm thử các đường mạng và quy trình
thu hồi secret. Không nên coi việc bật TLS đơn lẻ là đủ để đưa dịch vụ ra
Internet.
