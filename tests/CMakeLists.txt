find_package(Catch2 3 CONFIG REQUIRED)

add_executable(tgfs_tests
  unit/block_test.cpp
  unit/config_test.cpp
  unit/file_system_test.cpp
  unit/local_socket_test.cpp
  unit/path_test.cpp
  unit/telegram_test.cpp
  unit/transfer_test.cpp
  ${PROJECT_SOURCE_DIR}/src/transport/telegram_store.cpp)
target_link_libraries(tgfs_tests PRIVATE tgfs_core Catch2::Catch2WithMain Td::tdapi)
target_compile_definitions(tgfs_tests PRIVATE TGFS_FIXTURES="${CMAKE_CURRENT_SOURCE_DIR}/fixtures")

add_test(NAME unit COMMAND tgfs_tests "~[256mio]")
add_test(NAME blocs_256mio COMMAND tgfs_tests "[256mio]")
add_test(NAME cli COMMAND ${CMAKE_COMMAND} -DTGFS=$<TARGET_FILE:tgfs> -DWORK=${CMAKE_CURRENT_BINARY_DIR}/cli
                          -P ${CMAKE_CURRENT_SOURCE_DIR}/cli.cmake)

add_executable(tgfs_vfs_tests vfs/disk_test.cpp)
target_include_directories(tgfs_vfs_tests PRIVATE unit)
target_link_libraries(tgfs_vfs_tests PRIVATE tgfs_vfs Catch2::Catch2WithMain)
add_test(NAME disque COMMAND tgfs_vfs_tests)
add_test(NAME demon COMMAND ${CMAKE_COMMAND} -DTGFS=$<TARGET_FILE:tgfs> -DWORK=${CMAKE_CURRENT_BINARY_DIR}/demon
                            -P ${CMAKE_CURRENT_SOURCE_DIR}/vfs/daemon.cmake)
# Le démon refuse de tourner en administrateur, ce qui est le cas chez GitHub.
set_tests_properties(demon PROPERTIES SKIP_REGULAR_EXPRESSION "sans droits d'administrateur")
# Les deux cherchent une lettre libre.
set_tests_properties(disque demon PROPERTIES RESOURCE_LOCK lettre)
