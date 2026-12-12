cmake_minimum_required(VERSION 3.25)

# vcpkg: truyền -DCMAKE_TOOLCHAIN_FILE, hoặc đặt biến môi trường VCPKG_ROOT.
# Phiên bản thư viện được cố định bởi "builtin-baseline" trong vcpkg.json.
if(NOT DEFINED CMAKE_TOOLCHAIN_FILE AND DEFINED ENV{VCPKG_ROOT})
  set(CMAKE_TOOLCHAIN_FILE "$ENV{VCPKG_ROOT}/scripts/buildsystems/vcpkg.cmake" CACHE STRING "")
endif()

# Link tĩnh toàn bộ: máy cài Host không cần Visual C++ Redistributable hay DLL nào thêm.
set(VCPKG_TARGET_TRIPLET "x64-windows-static" CACHE STRING "")
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

project(RemoteDeskHost VERSION 0.1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

find_package(LibDataChannel CONFIG REQUIRED)
find_package(nlohmann_json CONFIG REQUIRED)

add_executable(remotedesk-host
  src/main.cpp
  ../assets/app.rc
  src/config.cpp
  src/capture.cpp
  src/capture_wgc.cpp
  src/converter.cpp
  src/encoder.cpp
  src/pipeline.cpp
  src/input.cpp
  src/session.cpp
  src/link_gui.cpp
  src/system_context.cpp
  src/user_ui.cpp
  src/service.cpp
)

target_compile_definitions(remotedesk-host PRIVATE
  WIN32_LEAN_AND_MEAN NOMINMAX UNICODE _UNICODE _WIN32_WINNT=0x0A00)
target_compile_options(remotedesk-host PRIVATE /utf-8 /W4 /permissive- /Zc:__cplusplus /bigobj)

if(TARGET LibDataChannel::LibDataChannelStatic)
  set(RD_DATACHANNEL LibDataChannel::LibDataChannelStatic)
else()
  set(RD_DATACHANNEL LibDataChannel::LibDataChannel)
endif()

target_link_libraries(remotedesk-host PRIVATE
  ${RD_DATACHANNEL}
  nlohmann_json::nlohmann_json
  d3d11 dxgi
  mfplat mfuuid mf
  ole32 oleaut32 winmm user32 gdi32 windowsapp crypt32 comdlg32 shell32
  advapi32 userenv wtsapi32 shell32)

add_executable(remotedesk-service
  src/service_main.cpp
  src/service.cpp
)
target_compile_definitions(remotedesk-service PRIVATE
  WIN32_LEAN_AND_MEAN NOMINMAX UNICODE _UNICODE _WIN32_WINNT=0x0A00)
target_compile_options(remotedesk-service PRIVATE /utf-8 /W4 /permissive- /Zc:__cplusplus)
target_link_libraries(remotedesk-service PRIVATE advapi32 userenv wtsapi32 ole32 shell32)
