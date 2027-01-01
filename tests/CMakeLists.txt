find_package(Catch2 3 CONFIG REQUIRED)

add_executable(tgdisk_tests
  unit/block_test.cpp
  unit/cipher_test.cpp
  unit/config_test.cpp
  unit/file_system_test.cpp
  unit/local_socket_test.cpp
  unit/panel_test.cpp
  unit/path_test.cpp
  unit/telegram_test.cpp
  unit/transfer_test.cpp
  unit/write_test.cpp
  ${PROJECT_SOURCE_DIR}/apps/tgdiskw/panel.cpp
  ${PROJECT_SOURCE_DIR}/src/transport/telegram_store.cpp)
target_link_libraries(tgdisk_tests PRIVATE tgdisk_core Catch2::Catch2WithMain Td::tdapi)
target_compile_definitions(tgdisk_tests PRIVATE TGDISK_FIXTURES="${CMAKE_CURRENT_SOURCE_DIR}/fixtures")

add_test(NAME unit COMMAND tgdisk_tests "~[256mib]~[crash-steps]~[crash-any]~[stall]")
add_test(NAME sudden_stop_steps COMMAND tgdisk_tests "[crash-steps]")
add_test(NAME sudden_stop_any COMMAND tgdisk_tests "[crash-any]")
add_test(NAME stalled_read COMMAND tgdisk_tests "[stall]")
add_test(NAME blocks_256mib COMMAND tgdisk_tests "[256mib]")
add_test(NAME cli COMMAND ${CMAKE_COMMAND} -DTGDISK=$<TARGET_FILE:tgdisk> -DWORK=${CMAKE_CURRENT_BINARY_DIR}/cli
                          -P ${CMAKE_CURRENT_SOURCE_DIR}/cli.cmake)

add_executable(tgdisk_vfs_tests vfs/disk_test.cpp)
target_include_directories(tgdisk_vfs_tests PRIVATE unit)
target_link_libraries(tgdisk_vfs_tests PRIVATE tgdisk_vfs Catch2::Catch2WithMain)
add_test(NAME disk COMMAND tgdisk_vfs_tests)
add_test(NAME daemon COMMAND ${CMAKE_COMMAND} -DTGDISK=$<TARGET_FILE:tgdisk> -DTGDISKW=$<TARGET_FILE:tgdiskw> -DWORK=${CMAKE_CURRENT_BINARY_DIR}/daemon
                            -P ${CMAKE_CURRENT_SOURCE_DIR}/vfs/daemon.cmake)
# The daemon refuses to run as administrator, which is the case on GitHub.
set_tests_properties(daemon PROPERTIES SKIP_REGULAR_EXPRESSION "without administrator rights")
# Both look for a free letter.
set_tests_properties(disk daemon PROPERTIES RESOURCE_LOCK letter)
