// gesher-base: <stdatomic.h>. In C++ before C++23, clang's <stdatomic.h>
// defines macros (atomic_load, atomic_store, ...) that break libc++
// headers declaring functions with those names when they are parsed
// after it: <atomic> itself, and <memory>'s shared_ptr atomic free
// functions (std::atomic_load(shared_ptr), ...). cutils/trace.h
// includes <stdatomic.h> early, so any later <atomic>/<memory> include
// hits the macros (probe run 62: icu_jni's ATrace TU). Including both
// headers first parses them before the macros exist; the macros stay
// available for C11-style _Atomic users such as trace.h.
#pragma once

#if defined(__cplusplus) && defined(__APPLE__)
#include <atomic>
#include <memory>
#endif

#include_next <stdatomic.h>
