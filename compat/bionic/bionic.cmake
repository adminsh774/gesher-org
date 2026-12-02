# gesher: the bionic shim, the libc/libm/libdl/liblog/pthread symbols an
# Android x86-64 .so imports, for the ELF loader (compat/elf). Phase 6.
include(${CMAKE_CURRENT_LIST_DIR}/binary128_parse.cmake)

if(NOT GESHER_PLATFORM STREQUAL "darwin")
  # Darwin: icuuc/base/log get their Darwin builds in Phase 2 slice B6.
  add_library(gesher_bionic_unicode STATIC
    ${CMAKE_CURRENT_LIST_DIR}/unicode_bionic.cc
    ${CMAKE_CURRENT_LIST_DIR}/unicode_width.cc)
  target_link_libraries(gesher_bionic_unicode PRIVATE icuuc base log gesher_posix)
  target_compile_options(gesher_bionic_unicode PRIVATE -Wall -Wextra -Werror)
endif()

# Portable sources: logic over gesher_posix, built on every platform.
set(_gesher_bionic_common
  ${CMAKE_CURRENT_LIST_DIR}/art_shim.cc
  ${CMAKE_CURRENT_LIST_DIR}/art_symbol_layer.cc
  ${CMAKE_CURRENT_LIST_DIR}/dns_wire.cc
  ${CMAKE_CURRENT_LIST_DIR}/locale_bionic.cc
  ${CMAKE_CURRENT_LIST_DIR}/resource_limits_bionic.cc
  ${CMAKE_CURRENT_LIST_DIR}/search_bionic.cc
  ${CMAKE_CURRENT_LIST_DIR}/socket_bionic.cc
  ${CMAKE_CURRENT_LIST_DIR}/syscall_bionic.cc
  ${CMAKE_CURRENT_LIST_DIR}/time_bionic.cc
  ${CMAKE_CURRENT_LIST_DIR}/zlib_bionic.cc)
# Win32-backend sources; Darwin counterparts land in Phase 2 slices B2-B5
# (process over fork/exec, pthread/signal over gesher_posix, ptrace over
# ptrace_state, shim/extra/posix/stdio small-surface files, zip_library
# over the Darwin ziparchive build in B6).
set(_gesher_bionic_win32
  ${CMAKE_CURRENT_LIST_DIR}/cxx_bionic.cc
  ${CMAKE_CURRENT_LIST_DIR}/extra_bionic.cc
  ${CMAKE_CURRENT_LIST_DIR}/extra_sys_bionic.cc
  ${CMAKE_CURRENT_LIST_DIR}/posix_bionic.cc
  ${CMAKE_CURRENT_LIST_DIR}/process_bionic.cc
  ${CMAKE_CURRENT_LIST_DIR}/pthread_bionic.cc
  ${CMAKE_CURRENT_LIST_DIR}/ptrace_bionic.cc
  ${CMAKE_CURRENT_LIST_DIR}/shim.cc
  ${CMAKE_CURRENT_LIST_DIR}/signal_bionic.cc
  ${CMAKE_CURRENT_LIST_DIR}/stdio_bionic.cc
  ${CMAKE_CURRENT_LIST_DIR}/zip_library.cc)
set(_gesher_bionic_darwin
  ${CMAKE_CURRENT_LIST_DIR}/darwin/process_bionic_darwin.cc
  ${CMAKE_CURRENT_LIST_DIR}/darwin/pthread_bionic_darwin.cc
  ${CMAKE_CURRENT_LIST_DIR}/darwin/signal_bionic_darwin.cc
  ${CMAKE_CURRENT_LIST_DIR}/darwin/ptrace_bionic_darwin.cc
  ${CMAKE_CURRENT_LIST_DIR}/darwin/shim_darwin.cc
  ${CMAKE_CURRENT_LIST_DIR}/darwin/extra_bionic_darwin.cc
  ${CMAKE_CURRENT_LIST_DIR}/darwin/posix_bionic_darwin.cc
  ${CMAKE_CURRENT_LIST_DIR}/darwin/stdio_bionic_darwin.cc
  ${CMAKE_CURRENT_LIST_DIR}/darwin/cxx_bionic_darwin.cc)

if(GESHER_PLATFORM STREQUAL "darwin")
  add_library(gesher_bionic STATIC ${_gesher_bionic_common} ${_gesher_bionic_darwin})
else()
  add_library(gesher_bionic STATIC ${_gesher_bionic_common} ${_gesher_bionic_win32})
endif()
target_include_directories(gesher_bionic PUBLIC ${CMAKE_CURRENT_LIST_DIR}/include)
target_include_directories(gesher_bionic PRIVATE ${CMAKE_CURRENT_LIST_DIR})
if(GESHER_PLATFORM STREQUAL "darwin")
  # gesher_elf (arm64 loader, Phase 4) and the AOSP libraries (Phase 2 B6)
  # are not linked yet; the shim compiles against gesher_posix alone.
  target_link_libraries(gesher_bionic PUBLIC gesher_posix)
  target_link_libraries(gesher_bionic PRIVATE gesher_bionic_binary128)
else()
  target_link_libraries(gesher_bionic PUBLIC gesher_elf gesher_exec_spawn log synchronization bcrypt ws2_32)
  # libz.so for app libraries: zlib_bionic.cc over external/zlib (third_party.cmake).
  target_link_libraries(gesher_bionic PRIVATE z gesher_bionic_unicode gesher_bionic_binary128)
  # Libraries stored in an APK ("base.apk!/lib/x86_64/libfoo.so", zip_library.cc):
  # found in the zip with libziparchive (cmake/aosp/system.cmake), as bionic does.
  target_link_libraries(gesher_bionic PRIVATE ziparchive)
endif()
target_compile_options(gesher_bionic PRIVATE -Wall -Wextra -Werror)
# regcomp/regexec over std::regex, which reports a bad pattern by throwing.
set_source_files_properties(${CMAKE_CURRENT_LIST_DIR}/syscall_bionic.cc PROPERTIES
  COMPILE_OPTIONS "-fexceptions")
# Wide formatting and stream metadata translate allocator failures to errno.
# Catch them before returning across the guest's C ABI.
set_source_files_properties(${CMAKE_CURRENT_LIST_DIR}/stdio_bionic.cc PROPERTIES
  COMPILE_OPTIONS "-fexceptions")
