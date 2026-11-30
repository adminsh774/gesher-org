// gesher-base: what an edge-triggered or exclusive epoll registration of a
// pipe, FIFO or socket compares between two looks at it (epoll_progress.cc,
// epoll.cc). Linux reports such a registration again when its file is woken,
// not while it stays ready: new data, a new connection, or room after a
// write came up short.
#pragma once

#include <cstdint>

namespace gesher {

struct EdgeProgress {
  // kNone: no counters (other files): only a readiness bit that rises is new.
  // kFailed: the counters could not be read consistently: report it as new.
  enum Kind { kNone, kSampled, kFailed } kind = kNone;
  uint64_t consumed = 0;  // bytes read (connections accepted) in this process
  uint64_t queued = 0;    // bytes waiting to be read now
  uint64_t output = 0;    // writes that came up short (EAGAIN or partial)
  // consumed + queued grows exactly by what arrives (pipes, FIFOs, stream
  // sockets). Otherwise (datagrams, records, listeners, netlink) any read is
  // treated as a possible new event while the file stays readable, and a
  // file that stays readable is reported again after 250 ms (epoll.cc's
  // kInexactRepeatUs): an arrival may change neither count there.
  bool exact = false;
  uint64_t sampled_us = 0;  // when sampled (MonotonicMicros)
};

// Never takes an epoll lock; takes the descriptor guard and pipe admission.
void SampleEdgeProgress(int fd, EdgeProgress* progress);

}  // namespace gesher
