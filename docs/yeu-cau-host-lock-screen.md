# Yêu cầu đánh giá: RemoteDesk Host chạy trước khi đăng nhập Windows

## Mục tiêu

Đánh giá khả năng bổ sung chế độ truy cập máy Windows từ xa khi máy vừa bật,
chưa có người đăng nhập, hoặc đang ở màn hình khóa. Trải nghiệm mong muốn tương
tự các phần mềm hỗ trợ từ xa có thành phần chạy nền: người điều khiển kết nối
bằng ID và mật khẩu RemoteDesk, xem màn hình đăng nhập, rồi nhập thông tin đăng
nhập Windows của máy Host để mở khóa nếu có quyền.

Đây là yêu cầu mới. Host hiện tại chỉ chạy trong phiên người dùng Windows; chưa
hỗ trợ màn hình đăng nhập/khóa.

## Luồng sử dụng mong muốn

1. Chủ máy cài RemoteDesk Host bằng bộ cài Windows và chấp thuận quyền cần thiết.
2. Host tự khởi động cùng Windows, kể cả khi chưa có người dùng đăng nhập.
3. Người dùng mở `Manager.exe` từ thư mục cài đặt khi cần xem hoặc thay đổi thông
   tin. Không cần icon ở khay hệ thống.
4. Manager hiển thị ID Host, trạng thái kết nối và mật khẩu truy cập; cho phép
   sao chép thông tin, tự đặt mật khẩu hoặc tạo mật khẩu mới.
5. Người điều khiển kết nối qua signaling RemoteDesk bằng ID và mật khẩu Host.
6. Nếu máy đang ở màn hình đăng nhập/khóa, người điều khiển nhìn thấy màn hình và
   có thể nhập thông tin đăng nhập Windows hợp lệ. RemoteDesk không được bỏ qua
   đăng nhập Windows.
7. Mật khẩu Host được giữ qua lần khởi động lại và chỉ thay đổi khi chủ máy đặt
   lại. Đặt lại mật khẩu phải làm mật khẩu cũ mất hiệu lực.

## Yêu cầu chức năng

- Bộ cài cài Host, Manager và cấu hình tự khởi động; hỗ trợ gỡ cài đặt sạch.
- Host có thể chạy trước khi người dùng đăng nhập; Manager là ứng dụng riêng,
  mở trực tiếp từ thư mục cài đặt, không bắt buộc dùng system tray.
- Manager cho phép xem/ẩn, sao chép, tự đặt và đặt lại mật khẩu Host.
- ID Host ổn định qua khởi động lại và cập nhật, trừ khi chủ máy chủ động gỡ
  identity hoặc đăng ký lại.
- Người điều khiển chỉ truy cập được khi xác thực đúng ID và mật khẩu Host.
- Hỗ trợ hiển thị và điều khiển màn hình đăng nhập/khóa; việc nhập mật khẩu
  Windows do người điều khiển thực hiện trên màn hình, RemoteDesk không thu thập
  hoặc lưu mật khẩu Windows.
- Có trạng thái rõ ràng: đang chạy, đang kết nối signaling, sẵn sàng, lỗi và
  hướng dẫn khắc phục.
- Tương thích dự kiến: Windows 10/11 x64. Cần xác nhận cụ thể phiên bản và edition
  được hỗ trợ.

## Yêu cầu bảo mật và vận hành

- Cài đặt cần quyền quản trị và phải được chủ máy xác nhận.
- Mật khẩu Host lưu cục bộ phải được bảo vệ bằng cơ chế phù hợp của Windows; không
  ghi mật khẩu vào log, file cấu hình rõ, URL hoặc registry server.
- Mật khẩu Host phải tách biệt với mật khẩu tài khoản Windows.
- Dùng signaling qua TLS/WSS; không mở cổng điều khiển trực tiếp không cần thiết
  trên máy Host.
- Manager phải cho chủ máy biết Host đang chạy và cung cấp thao tác dừng, đặt lại
  mật khẩu, gỡ cài đặt.
- Cần đánh giá quyền tối thiểu, cập nhật an toàn, chữ ký bộ cài, kiểm soát phiên
  truy cập và lưu dấu sự kiện phù hợp.
- Không được làm suy yếu cơ chế đăng nhập Windows, UAC hoặc chính sách bảo mật
  của máy.

## Tiêu chí nghiệm thu đề xuất

1. Sau khi cài và khởi động lại, Host xuất hiện online trước khi người dùng đăng
   nhập Windows.
2. Từ máy điều khiển, tài khoản được ủy quyền xem được màn hình đăng nhập/khóa và
   nhập được thông tin Windows hợp lệ; sai mật khẩu Windows vẫn bị Windows từ
   chối.
3. Sai mật khẩu Host không tạo phiên điều khiển.
4. Manager mở được từ thư mục cài đặt, không cần icon khay; hiển thị đúng ID,
   trạng thái và mật khẩu Host.
5. Sau khi đặt lại mật khẩu Host, mật khẩu cũ không thể mở phiên mới; ID vẫn giữ
   nguyên.
6. Khởi động lại máy không làm mất ID hoặc mật khẩu Host đã lưu.
7. Gỡ cài đặt dừng thành phần chạy nền và có quy trình rõ ràng cho identity/dữ
   liệu còn lại.

## Nội dung đề nghị BE/đội Windows đánh giá

- Có thể hỗ trợ màn hình đăng nhập/khóa trên các phiên bản Windows mục tiêu
  không? Nêu rõ giới hạn theo Windows edition, UAC, fast user switching, RDP,
  sleep/wake và nhiều phiên người dùng.
- Cần tách thành phần nào chạy nền và thành phần nào chạy trong phiên desktop?
  Xác định rõ khả năng thực tế khi chưa đăng nhập, đã khóa, đăng xuất và sau khi
  người dùng đăng nhập.
- Signaling hiện tại có cần thay đổi để duy trì cùng ID, xác thực mật khẩu và
  quản lý phiên khi Host chạy từ lúc khởi động không?
- Cần bổ sung biện pháp nào để bảo vệ credential, IPC giữa Manager và Host, cập
  nhật, gỡ cài đặt, quyền quản trị và khôi phục khi Host lỗi?
- Đề xuất phạm vi MVP, các rủi ro, tiêu chí kiểm thử và các tính năng không thể
  cam kết hỗ trợ.

## Thông tin hệ thống hiện có

- Signaling/Web client dự kiến: `https://remote.monmon.io.vn` và
  `wss://remote.monmon.io.vn/ws`.
- VPS đã có Nginx và coturn; signaling hiện lưu registry ID/khóa Host trong file
  JSON, chưa dùng PostgreSQL.
- Host hiện tại là ứng dụng Windows chạy trong phiên người dùng, in ID và mật
  khẩu ra console; identity Host được bảo vệ theo tài khoản Windows hiện tại.
