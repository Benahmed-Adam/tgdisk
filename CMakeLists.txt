cmake_minimum_required(VERSION 3.25)
project(tgfs VERSION 0.1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
add_compile_options(/W4 /utf-8 /MP)
add_compile_definitions(NOMINMAX WIN32_LEAN_AND_MEAN _CRT_SECURE_NO_WARNINGS)

find_package(blake3 CONFIG REQUIRED)
find_package(CLI11 CONFIG REQUIRED)
find_package(spdlog CONFIG REQUIRED)
find_package(Td CONFIG REQUIRED)
find_package(tomlplusplus CONFIG REQUIRED)
find_package(unofficial-sqlite3 CONFIG REQUIRED)

# Tout sauf le transport Telegram : tgfs le lie à TDLib, et les tests à un TDLib simulé.
add_library(tgfs_core STATIC
  src/codec/block.cpp
  src/cache/frame_cache.cpp
  src/core/config.cpp
  src/core/file_system.cpp
  src/core/frames.cpp
  src/core/path.cpp
  src/core/transfer.cpp
  src/core/types.cpp
  src/index/database.cpp
  src/index/index.cpp
  src/meta/journal.cpp
  src/platform/local_socket.cpp
  src/platform/platform.cpp
  src/transport/local_store.cpp)
target_include_directories(tgfs_core PUBLIC src)
target_link_libraries(tgfs_core
  PUBLIC spdlog::spdlog
  PRIVATE BLAKE3::blake3 tomlplusplus::tomlplusplus unofficial::sqlite3::sqlite3 icu ws2_32)

add_executable(tgfs apps/tgfs/main.cpp src/transport/telegram_store.cpp)
target_link_libraries(tgfs PRIVATE tgfs_core CLI11::CLI11 Td::TdStatic)

# Démon et disque. Les fichiers pour développeurs de WinFsp se cochent dans son installateur.
set(winfsp "$ENV{ProgramFiles\(x86\)}/WinFsp")
find_path(WINFSP_INCLUDE winfsp/winfsp.h HINTS "${winfsp}/inc" REQUIRED)
find_library(WINFSP_LIBRARY winfsp-x64 HINTS "${winfsp}/lib" REQUIRED)
add_library(tgfs_vfs STATIC src/vfs/winfsp/mount.cpp)
target_include_directories(tgfs_vfs SYSTEM PRIVATE "${WINFSP_INCLUDE}")
target_link_libraries(tgfs_vfs PUBLIC tgfs_core "${WINFSP_LIBRARY}" delayimp)
target_link_options(tgfs_vfs INTERFACE /DELAYLOAD:winfsp-x64.dll)  # cherchée dans le dossier de WinFsp, pas à côté de tgfsd

add_executable(tgfsd apps/tgfsd/main.cpp src/transport/telegram_store.cpp)
target_link_libraries(tgfsd PRIVATE tgfs_vfs CLI11::CLI11 Td::TdStatic)
target_link_options(tgfsd PRIVATE /SUBSYSTEM:WINDOWS /ENTRY:mainCRTStartup)  # pas de fenêtre de console

enable_testing()
add_subdirectory(tests)

# Le manifeste passe arguments, chemins et variables d'environnement en UTF-8.
target_sources(tgfs PRIVATE src/platform/utf8.manifest)
target_sources(tgfsd PRIVATE src/platform/utf8.manifest)
target_sources(tgfs_tests PRIVATE src/platform/utf8.manifest)
target_sources(tgfs_vfs_tests PRIVATE src/platform/utf8.manifest)
