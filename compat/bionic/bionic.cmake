# gesher: the bionic shim, the libc/libm/libdl/liblog/pthread symbols an
# Android x86-64 .so imports, for the ELF loader (compat/elf). Phase 6.
include(${CMAKE_CURRENT_LIST_DIR}/binary128_parse.cmake)

add_library(gesher_bionic_unicode STATIC
  ${CMAKE_CURRENT_LIST_DIR}/unicode_bionic.cc
  ${CMAKE_CURRENT_LIST_DIR}/unicode_width.cc)
target_link_libraries(gesher_bionic_unicode PRIVATE icuuc base log gesher_posix)
target_compile_options(gesher_bionic_unicode PRIVATE -Wall -Wextra -Werror)

add_library(gesher_bionic STATIC
  ${CMAKE_CURRENT_LIST_DIR}/art_shim.cc
  ${CMAKE_CURRENT_LIST_DIR}/art_symbol_layer.cc
  ${CMAKE_CURRENT_LIST_DIR}/cxx_bionic.cc
  ${CMAKE_CURRENT_LIST_DIR}/dns_wire.cc
  ${CMAKE_CURRENT_LIST_DIR}/extra_bionic.cc
  ${CMAKE_CURRENT_LIST_DIR}/extra_sys_bionic.cc
  ${CMAKE_CURRENT_LIST_DIR}/locale_bionic.cc
  ${CMAKE_CURRENT_LIST_DIR}/posix_bionic.cc
  ${CMAKE_CURRENT_LIST_DIR}/process_bionic.cc
  ${CMAKE_CURRENT_LIST_DIR}/pthread_bionic.cc
  ${CMAKE_CURRENT_LIST_DIR}/ptrace_bionic.cc
  ${CMAKE_CURRENT_LIST_DIR}/resource_limits_bionic.cc
  ${CMAKE_CURRENT_LIST_DIR}/search_bionic.cc
  ${CMAKE_CURRENT_LIST_DIR}/shim.cc
  ${CMAKE_CURRENT_LIST_DIR}/signal_bionic.cc
  ${CMAKE_CURRENT_LIST_DIR}/socket_bionic.cc
  ${CMAKE_CURRENT_LIST_DIR}/stdio_bionic.cc
  ${CMAKE_CURRENT_LIST_DIR}/syscall_bionic.cc
  ${CMAKE_CURRENT_LIST_DIR}/time_bionic.cc
  ${CMAKE_CURRENT_LIST_DIR}/zip_library.cc
  ${CMAKE_CURRENT_LIST_DIR}/zlib_bionic.cc)
target_include_directories(gesher_bionic PUBLIC ${CMAKE_CURRENT_LIST_DIR}/include)
target_include_directories(gesher_bionic PRIVATE ${CMAKE_CURRENT_LIST_DIR})
target_link_libraries(gesher_bionic PUBLIC gesher_elf gesher_exec_spawn log synchronization bcrypt ws2_32)
# libz.so for app libraries: zlib_bionic.cc over external/zlib (third_party.cmake).
target_link_libraries(gesher_bionic PRIVATE z gesher_bionic_unicode gesher_bionic_binary128)
# Libraries stored in an APK ("base.apk!/lib/x86_64/libfoo.so", zip_library.cc):
# found in the zip with libziparchive (cmake/aosp/system.cmake), as bionic does.
target_link_libraries(gesher_bionic PRIVATE ziparchive)
target_compile_options(gesher_bionic PRIVATE -Wall -Wextra -Werror)
# regcomp/regexec over std::regex, which reports a bad pattern by throwing.
set_source_files_properties(${CMAKE_CURRENT_LIST_DIR}/syscall_bionic.cc PROPERTIES
  COMPILE_OPTIONS "-fexceptions")
# Wide formatting and stream metadata translate allocator failures to errno.
# Catch them before returning across the guest's C ABI.
set_source_files_properties(${CMAKE_CURRENT_LIST_DIR}/stdio_bionic.cc PROPERTIES
  COMPILE_OPTIONS "-fexceptions")
