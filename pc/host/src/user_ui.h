// Hộp thoại và clipboard của người đang ngồi tại máy.
//
// Host chạy bằng SYSTEM không được tự mở hộp chọn file (từ đó mở được chương trình bất kỳ với
// quyền SYSTEM), nên các hàm này chạy lại chính Host bằng quyền người dùng (--ui-helper) và nhận
// kết quả qua pipe. Host chạy tay bằng quyền người dùng thì làm trực tiếp.
#pragma once

#include <cstddef>
#include <filesystem>
#include <optional>
#include <string>

namespace rd {

constexpr size_t kMaxClipboardBytes = 64 * 1024;

std::optional<std::filesystem::path> pickFile(bool save, const std::wstring& suggestedName = {});
bool confirmDialog(const std::wstring& title, const std::wstring& text);
std::optional<std::string> readClipboard();
bool writeClipboard(const std::string& utf8);

// Điểm vào của tiến trình phụ: remotedesk-host.exe --ui-helper <thao tác>. Trả về mã thoát.
int runUiHelper(const std::wstring& operation);

}  // namespace rd
