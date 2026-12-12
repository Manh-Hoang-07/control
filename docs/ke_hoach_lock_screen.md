# Kế hoạch: điều khiển máy tính kể cả khi khóa màn hình (Host dạng Service)

**Phiên bản:** 1.0 · **Ngày:** 30/11/2026
**Mục tiêu:** điều khiển máy Windows từ điện thoại hoặc máy khác kể cả khi máy ở màn hình
khóa hoặc màn hình đăng nhập, độ trễ cực thấp.
**Ngoài phạm vi:** âm thanh, Mac/Linux, vân tay/nhận diện mặt, Wake-on-LAN.
Yêu cầu chi tiết của bên Windows: [yeu-cau-host-lock-screen.md](yeu-cau-host-lock-screen.md).

------------------------------------------------------------------------

## 1. Kết luận

- **Làm được.** UltraViewer, AnyDesk, TeamViewer, RustDesk đều dùng cùng một kỹ thuật:
  một Windows Service chạy bằng SYSTEM, khởi chạy một tiến trình chụp/điều khiển trong
  phiên console và bám theo desktop đang nhận input (desktop thường, Winlogon, UAC).
- **Không phải đập đi xây lại toàn bộ.** Khoảng 70% code hiện có dùng lại được (mã hóa,
  chuyển màu, WebRTC, giao thức, viewer, app iOS, signaling). Cần **tách lại cấu trúc Host**
  và thêm các phần mới. `main.cpp` (33 KB, đang gộp signaling, chuyển file, clipboard) nên
  được viết lại thành nhiều module.
- **Rủi ro lớn nhất:** cách chụp màn hình đăng nhập. Windows Graphics Capture **không chụp được**
  màn hình đăng nhập/UAC; DXGI Desktop Duplication trên laptop dev hiện báo không hỗ trợ. Đã bổ sung
  GDI `BitBlt` dự phòng; `--diag` xác nhận WGC và GDI tạo được frame trên desktop người dùng hiện tại.
  Điều đó chưa xác nhận GDI chạy được dưới SYSTEM hoặc chụp được desktop Winlogon; vẫn phải kiểm chứng
  ở Giai đoạn 0.
  Thử nghiệm capture-only dưới SYSTEM xác nhận màn hình khóa nền: trong khoảng 20 giây khóa, GDI ở
  desktop `Default` ghi 546 frame và 1.289.865/1.292.928 pixel mẫu khác đen (khoảng 26,5 FPS).
  Khi bắt đầu mở khóa, desktop `Winlogon` hiện 3 frame trong khoảng 0,22 giây, trong đó 4.736/7.104
  pixel mẫu khác đen; cần thử giữ màn hình nhập thông tin Windows lâu hơn để đánh giá riêng desktop này.
  Lỗi 5 xuất hiện quanh lúc chuyển desktop, sau đó capture tiếp tục trên desktop mới.

## 2. Giới hạn cần chấp nhận

| Tình huống | Kết quả |
|---|---|
| Vừa boot, ở màn hình đăng nhập; màn hình khóa (Win+L); UAC | Làm được (cần xác nhận ở Giai đoạn 0) |
| Gõ mật khẩu hoặc PIN Windows bằng phím | Làm được. Windows tự kiểm tra, sai thì từ chối |
| Vân tay, nhận diện mặt, thẻ thông minh | Không làm từ xa được |
| BitLocker hỏi PIN trước khi Windows chạy; BIOS | Không thể |
| Máy tắt, ngủ, ngủ đông | Không thể |
| Máy không gắn màn hình (case để trong phòng) | **Làm được nhưng cần xử lý riêng:** chụp GDI nếu Windows vẫn tạo desktop, hoặc dùng driver màn hình ảo (IDD); xem mục 4.1b. Cách nào chạy phụ thuộc card đồ họa và driver, phải thử trên máy thật |
| Đang có phiên RDP chiếm màn hình | Không chụp được trong phiên RDP |
| Đổi người dùng, đăng xuất rồi đăng nhập | Kết nối rớt 1–3 giây rồi tự nối lại |
| Windows 10/11 Home và Pro | Như nhau (không dùng RDP) |

## 3. Kiến trúc: cũ và mới

**Cũ:** một file `remotedesk-host.exe` chạy trong phiên người dùng, làm tất cả: signaling,
kiểm tra mật khẩu, chụp, mã hóa, WebRTC, nhập liệu, chuyển file.

**Kiến trúc đích:** ba tiến trình, tách mặt phẳng điều khiển và mặt phẳng dữ liệu.

```
 Manager.exe  ──named pipe (ACL)──►  remotedesk-service.exe   (SYSTEM, tự chạy lúc boot)
 (người dùng)                         │  • giữ kết nối signaling (WSS), ID, khóa, mật khẩu
                                      │  • kiểm tra mật khẩu, quản lý phiên, nhật ký
                                      │  • theo dõi phiên Windows, SendSAS
                                      │  khởi chạy + giám sát   ▲ pipe nội bộ (JSON)
                                      ▼                         │
                              remotedesk-agent.exe  (SYSTEM, trong phiên console)
                                • bám theo desktop: Default / Winlogon / UAC
                                • chụp → chuyển màu → mã hóa (GPU) → WebRTC
                                • nhận chuột/phím và SendInput
```

Tại sao tách như vậy:
- **Máy luôn online** dù Agent đang khởi động lại khi đổi phiên: Service giữ signaling.
- **Agent không bao giờ thấy khóa Host hay mật khẩu.** Service xác thực xong mới báo cho
  Agent "mở phiên cho viewer này". Giảm hậu quả nếu Agent bị lỗi hoặc bị khai thác.
- **Manager chỉ nói chuyện với Service**, không đụng vào luồng video.
- Signaling SDP/ICE được Service chuyển tiếp giữa server và Agent qua pipe nội bộ.

**Tình trạng triển khai hiện tại:** bộ cài Windows đã chuyển sang per-machine và đăng ký
`remotedesk-service.exe` chạy dưới LocalSystem. Service theo dõi phiên console đang hoạt
động, khởi chạy `remotedesk-host.exe` ẩn **bằng SYSTEM** trong phiên đó và tự khởi động lại
nếu nó thoát. Đây là bước đi rút gọn: signaling và WebRTC vẫn nằm trong Host, chưa có
Manager, named pipe hay tách Service/Agent. Identity chuyển sang DPAPI phạm vi máy trong
`%ProgramData%\RemoteDesk\secure`; hộp thoại file và clipboard chạy trong tiến trình phụ
mang quyền người dùng. Điều khiển desktop Winlogon, UAC và màn hình đăng nhập **chưa được
xác nhận trên máy thật**; `SendSAS` chưa làm.

## 4. Thay đổi so với hiện tại

### 4.1. Windows Host

| Hạng mục | Hiện tại | Sau thay đổi |
|---|---|---|
| Tiến trình | Host chạy thủ công trong phiên người dùng | Hiện tại: Service LocalSystem giám sát và khởi chạy Host ẩn dưới token người dùng; đích cuối: Service + Agent (+ Manager), Agent chạy SYSTEM trong phiên console |
| Khởi động | Người dùng tự chạy | Service tự chạy lúc boot; Host được khởi chạy khi có phiên console tương tác và được khởi động lại nếu thoát |
| Desktop | Chỉ desktop thường | Bám theo input desktop (`OpenInputDesktop` + `SetThreadDesktop`), kiểm tra khoảng 200 ms |
| Chụp màn hình | DXGI → WGC → GDI | Desktop thường: DXGI → WGC. Màn hình khóa/UAC: DXGI dưới SYSTEM → GDI `BitBlt` qua DIB. Đường ghi trực tiếp vào texture D3D đang được A/B kiểm tra, chưa bật mặc định |
| Nhập liệu | `SendInput` từ thread của WebRTC | Thread nhập liệu riêng, gắn đúng desktop; ở màn hình khóa đổi Text sang scancode; Ctrl+Alt+Del qua Service gọi `SendSAS` |
| Khóa Host (identity) | DPAPI theo người dùng, `%LOCALAPPDATA%` | Bản Service hiện tại giữ nguyên DPAPI theo người dùng để không làm mất identity khi nâng cấp; chuyển sang DPAPI phạm vi máy là công việc riêng, cần migration |
| Mật khẩu | Ngẫu nhiên mỗi lần chạy, in ra console | Lưu bền (mã hóa theo máy), do Manager xem/đặt/tạo mới; đặt lại làm mật khẩu cũ mất hiệu lực và ngắt phiên đang mở |
| Chuyển file, clipboard | Hộp thoại `GetOpenFileName`/`MessageBox` trên Host | **Tắt** khi không có người dùng tại máy (màn hình khóa/đăng nhập). Dùng được khi có người dùng ở desktop thường |
| Đổi phiên Windows | Không xử lý | Service nhận sự kiện đổi phiên, khởi động lại Agent đúng phiên console |
| Mất kết nối do đổi phiên | Không có | Viewer tự nối lại bằng token ngắn hạn do Service cấp (không phải nhập lại mật khẩu) |
| Nhật ký | File log | Windows Event Log (bắt đầu/kết thúc phiên, IP). Không ghi mật khẩu hay nội dung gõ |

### 4.1b. Máy không gắn màn hình (headless)

Khi rút cáp màn hình, card đồ họa không còn đầu ra, nên DXGI và WGC thường không có gì để chụp.
Các phần mềm như UltraViewer vẫn xem được vì có cách riêng. Ta có hai hướng:

1. **Chụp GDI (`BitBlt`):** nếu Windows vẫn tạo desktop khi không có màn hình (thường ở độ phân giải
   thấp như 1024x768), chụp bằng GDI vẫn thấy được. Đây cũng là đường dự phòng cho màn hình khóa nên
   gần như không tốn thêm công. Nhược điểm: độ phân giải thấp, độ trễ cao hơn.
2. **Driver màn hình ảo (IDD, Indirect Display Driver):** tạo một màn hình ảo để Windows có desktop độ
   phân giải đầy đủ, DXGI/WGC hoạt động như bình thường. Tốn công hơn: phải đóng gói driver, **ký driver**
   (cần chứng chỉ phù hợp), cài bằng bộ cài, và xử lý xung đột với driver khác.

Cần kiểm thử thật trên máy không gắn màn hình, thử cả hai card (Intel, NVIDIA). Giải pháp rẻ để thử
trước: cắm "dummy plug" HDMI/DisplayPort.
Đề xuất: làm GDI trước (Giai đoạn 3); thêm IDD ở giai đoạn sau nếu kiểm thử cho thấy GDI không đủ.

### 4.2. Manager (mới)
- Ứng dụng riêng, mở từ thư mục cài đặt, không cần icon khay.
- Hiển thị ngay ID, trạng thái (đang chạy / đang kết nối signaling / sẵn sàng / lỗi kèm hướng dẫn)
  và mật khẩu; có nút sao chép và nút sinh mật khẩu mới.
- Người dùng thường được xem và sinh lại mật khẩu trong Manager, theo cách dùng đơn giản như
  UltraViewer. Dừng Host vẫn cần quyền quản trị (UAC).
- Pipe phân quyền tương ứng: cho phép người dùng thường đọc và sinh lại mật khẩu; thao tác quản trị
  như dừng Host vẫn yêu cầu quyền quản trị.
- Công nghệ: Win32 gốc.

### 4.3. Signaling server (Go)
Gần như giữ nguyên:
- ID ổn định theo khóa Host đã có sẵn.
- Thêm trạng thái Host gửi lên: `starting` / `login-screen` / `user-session`, để viewer hiện
  "Máy đang ở màn hình khóa" thay vì chỉ "online".
- Thêm token nối lại ngắn hạn (do Service cấp, khoảng 60 giây) để viewer tự nối lại sau khi
  đổi phiên.
- Kiểm tra lại việc ghi registry JSON có an toàn khi ghi đồng thời; cân nhắc SQLite nếu nhiều máy.
- Củng cố (không chặn MVP): server hiện thấy mật khẩu viewer nhập khi chuyển tiếp tới Host.
  Về lâu dài đổi sang xác thực không để lộ mật khẩu (PAKE).

### 4.4. Viewer web và app iOS
- Thêm: tự nối lại khi rớt do đổi phiên, hiển thị trạng thái "đang ở màn hình khóa".
- Nút Ctrl+Alt+Del đã có sẵn, chỉ đổi phía Host để gọi `SendSAS` qua Service.
- Ẩn các nút chuyển file/clipboard khi Host báo không khả dụng.
- Không đổi giao thức video và điều khiển.

### 4.5. Bộ cài và phát hành
- MSI (WiX): cài Service, Agent, Manager vào `Program Files`; đặt Service tự khởi động và tự khởi động
  lại khi lỗi; tạo thư mục dữ liệu với ACL đúng.
- Gỡ cài đặt: dừng và xóa Service, hỏi có xóa identity (ID và mật khẩu) hay không.
- Ký số Authenticode khi có chứng chỉ. Chưa có chứng chỉ không ngăn việc build, chạy hoặc kiểm thử;
  có thể dùng bản chưa ký trong giai đoạn phát triển, nhưng Windows có thể hiện cảnh báo SmartScreen
  hoặc Defender và người cài cần xác nhận thêm. Cần ký trước khi phát hành rộng rãi; nên gửi mẫu cho
  Microsoft nếu bị nhận diện nhầm.
- Không mở cổng nhận kết nối (Host chỉ kết nối ra ngoài).
- GitHub Actions: thêm job build MSI; ký khi chứng chỉ sẵn sàng.

## 5. Độ trễ cực thấp: giữ gì, thêm gì

Giữ nguyên các nguyên tắc hiện có: chụp và mã hóa trên GPU, mailbox giữ frame mới nhất, H.264
low-latency không B-frame, jitter buffer phía nhận gần 0, con trỏ vẽ phía client, kênh motion
không đợi gửi lại.

Thêm:
- **Màn hình khóa dùng GDI** giữ lịch khoảng 30 FPS để không tăng độ trễ. `--diag` A/B hiện cho kết
  quả gần tương đương giữa DIB và texture D3D trực tiếp trên desktop thường; D3D trực tiếp có max
  cao hơn nên chưa bật mặc định. Chỉ đổi backend nếu A/B dưới SYSTEM/Winlogon chứng minh p95/max
  không tăng.
- Pool texture encoder giảm giới hạn từ 8 xuống 4 để giảm bộ nhớ và số frame có thể đang bay; mailbox
  vẫn giữ frame mới nhất, không xếp hàng frame cũ. Log Video ghi số lần pool đầy để phát hiện nếu
  encoder không theo kịp. Cần xác nhận FPS và số lần pool đầy trong phiên điều khiển thực tế.
- Chưa có số đo CPU/RAM đối chứng với UltraViewer. Không hạ FPS; cần benchmark trên cùng máy, độ
  phân giải và tải trước khi tuyên bố tiết kiệm hơn.
- GDI dùng lịch frame cố định 33 ms để thời gian chụp không cộng dồn vào chu kỳ. Khi `BitBlt` trả
  Access Denied, thử đổi input desktop ngay thay vì chờ chu kỳ dò 200 ms; cần đo lại FPS và thời gian
  hồi phục trên máy thật sau thay đổi.
- Đặt mức ưu tiên thread (MMCSS cho capture/encode), `timeBeginPeriod(1)` đã có.
- Ghi dấu thời gian từng khâu (capture, chuyển màu, encode, gửi) và hiển thị trong thống kê để đo
  độ trễ từ màn hình Host tới màn hình điện thoại thay vì ước lượng.
- Chuyển desktop (khóa/mở khóa/UAC) phải khôi phục hình trong dưới 1 giây.

Đo trước khi cam kết số. Mục tiêu đề xuất: LAN dưới 60 ms ở desktop thường; màn hình khóa dưới
100 ms. Con số chính thức đặt sau Giai đoạn 0.

## 6. Các giai đoạn

| GĐ | Nội dung | Thời gian (ước lượng, 1 người) | Kết quả |
|---|---|---|---|
| **0** | **Spike:** dùng PsExec chạy phép thử capture-only `--diag-lock-screen` dưới SYSTEM trong 60 giây; khóa/mở máy để xác nhận GDI chuyển sang desktop Winlogon. Sau đó mới thử Agent, gõ mật khẩu bằng scancode và `SendSAS`; thử chụp khi không gắn màn hình (rút cáp) | 3–5 ngày | Đã có Service nền và Host ẩn trong phiên người dùng; phần kiểm chứng Winlogon/input và xác nhận trên máy thứ hai vẫn còn |
| 1 | Tách `main.cpp`; hoàn thiện Service + Agent + pipe nội bộ; chuyển signaling vào Service | 1–1,5 tuần | Điều khiển được như hiện tại qua Service; nền tảng giám sát tiến trình đã có, nhưng các phần còn lại chưa triển khai |
| 2 | Lưu khóa và mật khẩu theo máy; Manager Win32 hiển thị mật khẩu cho người dùng thường, có nút sinh mật khẩu mới; ngắt phiên khi đổi mật khẩu | 1 tuần | Mật khẩu bền, quản lý bằng Manager |
| 3 | Bám desktop, chụp GDI/DXGI cho màn hình khóa, nhập liệu scancode, `SendSAS`, xử lý đổi phiên, viewer tự nối lại | 1–1,5 tuần | **Điều khiển được ở màn hình khóa/đăng nhập** |
| 4 | Chặn chuyển file/clipboard khi không có người dùng; Event Log; giới hạn thử mật khẩu | 3–4 ngày | Chính sách bảo mật hoàn chỉnh |
| 5 | MSI, gỡ cài sạch, job CI; ký số khi có chứng chỉ | 1 tuần | Bộ cài kiểm thử dùng được; bản phát hành rộng rãi cần ký số |
| 6 | Kiểm thử đầy đủ và đo độ trễ (mục 7) | 1 tuần | Báo cáo kiểm thử |

Tổng khoảng **5–7 tuần**. Nếu Giai đoạn 0 cho thấy DXGI dưới SYSTEM chạy được, Giai đoạn 3 ngắn hơn.

Phép thử `--diag-lock-screen` chỉ chụp cục bộ, không kết nối signaling và không gửi input; log nằm ở
`C:\Windows\Temp\RemoteDesk-lockscreen-diag.log`. Chạy bản build dưới SYSTEM tương tác với desktop
console bằng PsExec; nhấn Win+L trong lúc phép thử 60 giây đang chạy, sau đó mở khóa và đọc log bằng
UTF-8. Bản mới ghi thêm số pixel mẫu không đen theo từng desktop để phát hiện trường hợp frame toàn đen.

## 7. Kiểm thử và nghiệm thu

Bao gồm toàn bộ tiêu chí trong tài liệu yêu cầu Windows, thêm các kịch bản:

1. Boot xong, chưa đăng nhập: Host online, xem được màn hình đăng nhập, gõ mật khẩu Windows đúng
   vào được, sai bị từ chối.
2. Win+L khóa máy: xem được, mở khóa bằng PIN/mật khẩu.
3. Hộp thoại UAC: nhìn thấy và bấm được.
4. Sleep rồi wake; đăng xuất rồi đăng nhập; đổi người dùng: phiên tự phục hồi.
5. Sai mật khẩu Host: không tạo phiên; đặt lại mật khẩu: mật khẩu cũ vô hiệu, ID giữ nguyên.
6. Khởi động lại máy: ID và mật khẩu còn nguyên.
7. Máy có 2 card (NVIDIA + Intel), máy chỉ có Intel, máy có UltraViewer/AnyDesk cài sẵn.
8. Người dùng thường xem và sinh lại được mật khẩu trong Manager; dữ liệu thô trong `%ProgramData%`
   không được đọc trực tiếp. Kiểm tra cảnh báo khi chạy bộ cài chưa ký; kiểm tra Defender trên bản đã ký
   trước khi phát hành rộng rãi.
9. Gỡ cài đặt: không còn Service hay tiến trình chạy nền.
10. Đo độ trễ (median và p95) ở desktop thường và màn hình khóa, trên LAN và qua Internet.

## 8. Rủi ro

| Rủi ro | Giảm thiểu |
|---|---|
| DXGI không chạy trên máy dev, GDI chậm | Giai đoạn 0 kiểm chứng sớm; GDI giới hạn FPS; đo thực tế |
| Chuyển desktop liên tục làm treo hoặc mất hình | Máy trạng thái rõ ràng cho từng desktop; thử nhiều lần khóa/mở khóa |
| Một số màn hình đăng nhập không nhận Unicode | Dùng scancode ở màn hình khóa |
| Group Policy hoặc phần mềm bảo mật chặn Service | Kiểm thử trên 2+ máy; hướng dẫn xử lý trong Manager |
| Antivirus báo nhầm | Ký số, gửi mẫu cho Microsoft |
| Người dùng thường trên máy có thể xem hoặc sinh lại mật khẩu Host | Mã hóa theo máy; chỉ Service được đọc dữ liệu thô; mật khẩu tối thiểu 12 ký tự; giới hạn thử sai và ghi log |
| Truy cập không người trực vào màn hình đăng nhập là mục tiêu giá trị cao | Giới hạn thử, log, nên có bước duyệt hoặc 2FA ở giai đoạn sau |

## 9. Quyết định đã chốt

1. **Agent:** chỉ khởi chạy khi có viewer kết nối; không cần giữ Agent chạy khi chưa có phiên.
2. **Mật khẩu:** Manager hiển thị ngay cho người dùng thường và có nút sinh mật khẩu mới, theo cách
   dùng như UltraViewer.
3. **Manager:** dùng Win32 gốc.
4. **Chứng chỉ ký số:** hiện chưa có. Không ảnh hưởng việc build/chạy/kiểm thử bản chưa ký; cần chứng
   chỉ để ký trước khi phát hành rộng rãi vì bản chưa ký có thể bị Windows cảnh báo.
5. **Máy thử thứ hai:** để sau. Giai đoạn 0 có thể bắt đầu trên máy hiện có, nhưng chưa thể xác nhận
   tương thích trên ít nhất hai máy cho tới khi có máy thử thứ hai.
