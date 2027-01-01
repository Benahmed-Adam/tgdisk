cmake_minimum_required(VERSION 3.25)
project(tgdisk VERSION 0.3.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
add_compile_options(/W4 /utf-8 /MP)
add_compile_definitions(NOMINMAX WIN32_LEAN_AND_MEAN _CRT_SECURE_NO_WARNINGS)

find_package(blake3 CONFIG REQUIRED)
find_package(CLI11 CONFIG REQUIRED)
find_package(OpenSSL REQUIRED)
find_package(spdlog CONFIG REQUIRED)
find_package(Td CONFIG REQUIRED)
find_package(tomlplusplus CONFIG REQUIRED)
find_package(unofficial-sqlite3 CONFIG REQUIRED)

# Everything but the Telegram transport: tgdisk links it to TDLib, and the tests to a simulated TDLib.
add_library(tgdisk_core STATIC
  src/codec/block.cpp
  src/codec/cipher.cpp
  src/cache/frame_cache.cpp
  src/core/config.cpp
  src/core/file_system.cpp
  src/core/frames.cpp
  src/core/maintenance.cpp
  src/core/path.cpp
  src/core/transfer.cpp
  src/core/types.cpp
  src/core/uploader.cpp
  src/index/database.cpp
  src/index/index.cpp
  src/meta/journal.cpp
  src/platform/local_socket.cpp
  src/platform/platform.cpp
  src/transport/encrypted_store.cpp
  src/transport/local_store.cpp)
target_include_directories(tgdisk_core PUBLIC src)
target_link_libraries(tgdisk_core
  PUBLIC spdlog::spdlog
  PRIVATE BLAKE3::blake3 OpenSSL::Crypto tomlplusplus::tomlplusplus unofficial::sqlite3::sqlite3 crypt32 icu ws2_32)

add_executable(tgdisk apps/tgdisk/main.cpp src/transport/telegram_store.cpp)
target_link_libraries(tgdisk PRIVATE tgdisk_core CLI11::CLI11 Td::TdStatic)

# Daemon and disk. The WinFsp developer files are an option of its installer.
set(winfsp "$ENV{ProgramFiles\(x86\)}/WinFsp")
find_path(WINFSP_INCLUDE winfsp/winfsp.h HINTS "${winfsp}/inc" REQUIRED)
find_library(WINFSP_LIBRARY winfsp-x64 HINTS "${winfsp}/lib" REQUIRED)
add_library(tgdisk_vfs STATIC src/vfs/winfsp/mount.cpp)
target_include_directories(tgdisk_vfs SYSTEM PRIVATE "${WINFSP_INCLUDE}")
target_link_libraries(tgdisk_vfs PUBLIC tgdisk_core "${WINFSP_LIBRARY}" delayimp)
target_link_options(tgdisk_vfs INTERFACE /DELAYLOAD:winfsp-x64.dll)  # looked up in WinFsp's folder, not next to tgdiskd

add_executable(tgdiskd apps/tgdiskd/main.cpp src/transport/telegram_store.cpp)
target_link_libraries(tgdiskd PRIVATE tgdisk_vfs CLI11::CLI11 Td::TdStatic)
target_link_options(tgdiskd PRIVATE /SUBSYSTEM:WINDOWS /ENTRY:mainCRTStartup)  # no console window

# Icon next to the clock and its window.
add_executable(tgdiskw WIN32 apps/tgdiskw/main.cpp apps/tgdiskw/panel.cpp apps/tgdiskw/tgdiskw.rc apps/tgdiskw/tgdiskw.manifest)
target_compile_definitions(tgdiskw PRIVATE UNICODE)
target_link_libraries(tgdiskw PRIVATE tgdisk_core CLI11::CLI11 comctl32)
target_link_options(tgdiskw PRIVATE /ENTRY:mainCRTStartup)

enable_testing()
add_subdirectory(tests)

# The manifest switches arguments, paths and environment variables to UTF-8.
target_sources(tgdisk PRIVATE src/platform/utf8.manifest)
target_sources(tgdiskd PRIVATE src/platform/utf8.manifest)
target_sources(tgdiskw PRIVATE src/platform/utf8.manifest)
target_sources(tgdisk_tests PRIVATE src/platform/utf8.manifest)
target_sources(tgdisk_vfs_tests PRIVATE src/platform/utf8.manifest)
