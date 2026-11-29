@echo off
rem Chạy Host trỏ tới signaling server trên chính máy này (thử nghiệm trong LAN).
rem Sửa --server thành địa chỉ máy chủ thật khi triển khai.
chcp 65001 >nul
"%~dp0build\Release\remotedesk-host.exe" --server ws://localhost:8080/ws %*
pause
