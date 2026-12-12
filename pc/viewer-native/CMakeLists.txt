cmake_minimum_required(VERSION 3.25)

# vcpkg: truyền -DCMAKE_TOOLCHAIN_FILE, hoặc đặt biến môi trường VCPKG_ROOT.
if(NOT DEFINED CMAKE_TOOLCHAIN_FILE AND DEFINED ENV{VCPKG_ROOT})
  set(CMAKE_TOOLCHAIN_FILE "$ENV{VCPKG_ROOT}/scripts/buildsystems/vcpkg.cmake" CACHE STRING "")
endif()

# Link tĩnh toàn bộ: máy cài không cần Visual C++ Redistributable.
set(VCPKG_TARGET_TRIPLET "x64-windows-static" CACHE STRING "")
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

project(RemoteDeskViewer VERSION 0.1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

find_package(LibDataChannel CONFIG REQUIRED)
find_package(nlohmann_json CONFIG REQUIRED)

add_executable(remotedesk-viewer WIN32
  src/main.cpp
  ../assets/app.rc
  src/api.cpp
  src/session.cpp
  src/decoder.cpp
  src/renderer.cpp
  src/transfer.cpp
  src/viewer.manifest
)

# protocol.h dùng chung với Host.
target_include_directories(remotedesk-viewer PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../host/src)

target_compile_definitions(remotedesk-viewer PRIVATE
  WIN32_LEAN_AND_MEAN NOMINMAX UNICODE _UNICODE _WIN32_WINNT=0x0A00)
target_compile_options(remotedesk-viewer PRIVATE /utf-8 /W4 /permissive- /Zc:__cplusplus /bigobj)

if(TARGET LibDataChannel::LibDataChannelStatic)
  set(RD_DATACHANNEL LibDataChannel::LibDataChannelStatic)
else()
  set(RD_DATACHANNEL LibDataChannel::LibDataChannel)
endif()

target_link_libraries(remotedesk-viewer PRIVATE
  ${RD_DATACHANNEL}
  nlohmann_json::nlohmann_json
  d3d11 dxgi dxguid
  mfplat mfuuid mf strmiids
  winhttp crypt32 comctl32 comdlg32 shell32 shlwapi ole32 oleaut32
  user32 gdi32 advapi32 winmm)
