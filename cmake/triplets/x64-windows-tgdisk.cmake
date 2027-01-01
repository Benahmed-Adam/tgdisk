set(VCPKG_TARGET_ARCHITECTURE x64)
set(VCPKG_CRT_LINKAGE static)
set(VCPKG_LIBRARY_LINKAGE static)
set(VCPKG_BUILD_TYPE release)

# vcpkg turns on LTO for TDLib on Windows: linking a single executable then takes over 5 minutes and 10 GB of memory.
# Without it, tdcore.lib would exceed the 4 GB limit of the format if debug information (/Z7) were kept.
if(PORT STREQUAL "tdlib")
  set(VCPKG_CMAKE_CONFIGURE_OPTIONS -DTD_ENABLE_LTO=OFF "-DCMAKE_CXX_FLAGS_RELEASE=/MT /O2 /Oi /Gy /DNDEBUG")
endif()
