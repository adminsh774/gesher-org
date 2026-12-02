# binderd: the broker that plays the binder driver for gesher-base's
# /dev/binder (docs/decisions/0015-services-binder-ipc.md). The broker core
# is platform-neutral; the Win32 and Darwin platform layers sit behind
# binderd_platform.h. The driver's ABI comes from bionic's uapi header,
# searched after gesher-base's <linux/*.h>.
set(_binderd_uapi "${AOSP_DIR}/bionic/libc/kernel/uapi")
if(APPLE)
  add_executable(binderd ${CMAKE_SOURCE_DIR}/compat/binder/binderd.cc
    ${CMAKE_SOURCE_DIR}/compat/binder/binderd_darwin.cc)
  # binderd.cc starts the job-death watch (gesher_start_job_death_watch,
  # compat/posix/src/darwin/process_darwin.cc). Explicit link,
  # belt-and-braces over the directory-wide link_libraries(gesher_posix)
  # in compat/posix/posix.cmake.
  target_link_libraries(binderd PRIVATE gesher_posix)
else()
  add_executable(binderd ${CMAKE_SOURCE_DIR}/compat/binder/binderd.cc
    ${CMAKE_SOURCE_DIR}/compat/binder/binderd_win32.cc
    ${CMAKE_SOURCE_DIR}/compat/framework/app_container.cc)
  # The descriptor broker's tokens (ADR 0088) come from BCryptGenRandom; the
  # sandboxed pipe's security descriptor (ADR 0090) from app_container.cc.
  target_link_libraries(binderd PRIVATE bcrypt advapi32 ole32)
endif()
target_compile_options(binderd PRIVATE -Wall -Wextra -Werror "SHELL:-idirafter ${_binderd_uapi}")
