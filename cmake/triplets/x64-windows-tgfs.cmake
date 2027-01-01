set(VCPKG_TARGET_ARCHITECTURE x64)
set(VCPKG_CRT_LINKAGE static)
set(VCPKG_LIBRARY_LINKAGE static)
set(VCPKG_BUILD_TYPE release)

# vcpkg active la LTO de TDLib sous Windows : lier un seul exécutable prend alors plus de 5 minutes et 10 Go de mémoire.
# Sans elle, tdcore.lib dépasserait la limite de 4 Go du format si l'on gardait les informations de débogage (/Z7).
if(PORT STREQUAL "tdlib")
  set(VCPKG_CMAKE_CONFIGURE_OPTIONS -DTD_ENABLE_LTO=OFF "-DCMAKE_CXX_FLAGS_RELEASE=/MT /O2 /Oi /Gy /DNDEBUG")
endif()
