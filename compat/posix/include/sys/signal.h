// gesher-base: <sys/signal.h> forwards to Gesher's <signal.h>, so a host
// header including <sys/signal.h> cannot pull in the host's signal numbers
// or layouts past the shadow <signal.h>.
#pragma once

#include <signal.h>
