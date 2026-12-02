// gesher-base: <alloca.h>.
#pragma once

#if defined(__APPLE__)
// Darwin has no <malloc.h>; the system <alloca.h> declares alloca.
#include_next <alloca.h>
#else
#include <malloc.h>
#endif
