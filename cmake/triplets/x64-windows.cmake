# x64-windows, except that OpenSSL is linked statically: icpservice.dll then carries its TLS
# code itself, so programs and packages ship no libssl/libcrypto DLLs (Phase 5, task 1).
set(VCPKG_TARGET_ARCHITECTURE x64)
set(VCPKG_CRT_LINKAGE dynamic)
set(VCPKG_LIBRARY_LINKAGE dynamic)
if(PORT STREQUAL "openssl")
  set(VCPKG_LIBRARY_LINKAGE static)
endif()
