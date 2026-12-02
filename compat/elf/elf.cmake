# gesher: the ELF loader for x86-64 and arm64-v8a Android .so files.
# On Windows, arm64 objects run through the Dynarmic translator
# (arm64_runtime.cc is the front end to gesher_arm64.dll, compat/arm64;
# ADR 0047, docs/arm64.md) and x86-64 %fs accesses are rewritten
# (fs_rewrite.cc + x86_decode.cc). On macOS arm64 the guest architecture
# is the host's: arm64 objects execute natively, x86-64 objects are
# refused, and neither the translator nor the rewrite is built.
if(APPLE)
  add_library(gesher_elf STATIC
    ${CMAKE_CURRENT_LIST_DIR}/elf_loader.cc
    ${CMAKE_CURRENT_LIST_DIR}/tls.cc)
  target_include_directories(gesher_elf PUBLIC ${CMAKE_CURRENT_LIST_DIR}/include)
  target_include_directories(gesher_elf PRIVATE ${CMAKE_CURRENT_LIST_DIR})
  target_compile_options(gesher_elf PRIVATE -Wall -Wextra -Werror)
  target_link_libraries(gesher_elf PUBLIC gesher_posix)
  # gesher-exec, the launcher for ELF executables (compat/elf/exec).
  add_executable(gesher-exec
    ${CMAKE_CURRENT_LIST_DIR}/exec/gesher_exec_darwin.cc)
  target_include_directories(gesher-exec PRIVATE ${CMAKE_CURRENT_LIST_DIR})
  target_compile_options(gesher-exec PRIVATE -Wall -Wextra -Werror)
  target_link_libraries(gesher-exec PRIVATE gesher_bionic gesher_elf)
else()
  add_library(gesher_elf STATIC
    ${CMAKE_CURRENT_LIST_DIR}/elf_loader.cc
    ${CMAKE_CURRENT_LIST_DIR}/fs_rewrite.cc
    ${CMAKE_CURRENT_LIST_DIR}/tls.cc
    ${CMAKE_CURRENT_LIST_DIR}/x86_decode.cc
    ${CMAKE_CURRENT_LIST_DIR}/../arm64/arm64_runtime.cc
    ${CMAKE_CURRENT_LIST_DIR}/../arm64/arm64_vdso.cc
    ${CMAKE_CURRENT_LIST_DIR}/../arm64/dynarmic_bridge.cc)
  target_include_directories(gesher_elf PUBLIC ${CMAKE_CURRENT_LIST_DIR}/include
    ${CMAKE_CURRENT_LIST_DIR}/../arm64/include)
  target_include_directories(gesher_elf PRIVATE ${CMAKE_CURRENT_LIST_DIR})
  target_compile_options(gesher_elf PRIVATE -Wall -Wextra -Werror)
  # gesher-exec.exe, the launcher for ELF executables (compat/elf/exec).
  include(${CMAKE_CURRENT_LIST_DIR}/exec/exec.cmake)
endif()
