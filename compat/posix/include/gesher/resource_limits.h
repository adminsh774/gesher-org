// gesher-base: resource limits and the usage of reaped children (roadmap N38,
// docs/resource-limits.md).
//
// The limits table and the children's usage live once per process, in the
// executable's copy of gesher-base (process.cc exports them); every module
// that links gesher-base statically reads and changes that one copy.
#pragma once

#include <stdint.h>
#include <sys/resource.h>

namespace gesher {

// rlim_cur of `resource` (RLIM_INFINITY when unknown); a lock-free read meant
// for the paths that enforce a limit on every call.
rlim_t CurrentLimit(int resource);

// The CRT descriptor table's size: RLIMIT_NOFILE's hard limit.
constexpr int kDescriptorTableSize = 8192;

// The lowest descriptor >= `from` and < `limit` that no open file uses, or
// -1 when every one of them is in use (Linux's EMFILE).
int LowestFreeDescriptor(int from, int limit);

// Usage of the children this process has reaped (waited for): CPU times in
// 100 ns units, the largest child's peak working set in KiB and the sum of
// their page faults, as Linux's RUSAGE_CHILDREN.
struct ChildUsage {
  uint64_t user_100ns;
  uint64_t kernel_100ns;
  uint64_t maxrss_kib;
  uint64_t minflt;
};

// Adds the usage of the exited child `process` (a Windows process handle with
// PROCESS_QUERY_LIMITED_INFORMATION) when it is reaped. false when Windows
// could not report its times (nothing is added then).
bool RecordReapedChild(void* process);
ChildUsage ReapedChildUsage();

}  // namespace gesher
