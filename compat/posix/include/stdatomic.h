// gesher-base: <stdatomic.h>. In C++ before C++23, clang's <stdatomic.h>
// defines macros that break libc++'s <atomic> when <atomic> comes second
// (cutils/trace.h includes <stdatomic.h>, then other headers include
// <atomic>). Including <atomic> first is the order clang accepts.
#pragma once

#if defined(__cplusplus) && defined(__APPLE__)
#include <atomic>
#endif

#include_next <stdatomic.h>
