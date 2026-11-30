// The walk over an AF_UNIX SOCK_SEQPACKET end's queued bytes (N44,
// winsock.cc's SeqpacketQueueHoldsReset) that finds the peer's reset marker
// behind records. Queued bytes may end inside a record (the peer died in the
// send, or its close gave up on a record tail): every case places them so
// that they end exactly at an inaccessible page, so a read past them faults.
#include <windows.h>

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

#include "../../compat/posix/src/socket_internal.h"

namespace {

// winsock.cc's record header (32 bytes).
struct Header {
  uint32_t magic = 0x51534747, version_size = 1u | (32u << 16);
  int32_t pid = 1;
  uint32_t uid = 0, gid = 0, descriptors = 0, payload = 0, kind = 0;
};
static_assert(sizeof(Header) == 32, "record header layout");

int failures = 0, checks = 0;
void Check(const char* what, bool ok) {
  ++checks;
  std::printf("  %-70s %s\n", what, ok ? "ok" : "FAIL");
  if (!ok) ++failures;
}

void Record(std::vector<char>* queue, uint32_t payload, uint32_t kind = 0) {
  Header header;
  header.payload = payload;
  header.kind = kind;
  const size_t at = queue->size();
  queue->resize(at + sizeof(header));
  std::memcpy(queue->data() + at, &header, sizeof(header));
  queue->insert(queue->end(), payload, 'x');
}

// The queue's first `n` bytes, ending at a PAGE_NOACCESS page.
bool HoldsReset(const std::vector<char>& queue, size_t n) {
  SYSTEM_INFO info;
  GetSystemInfo(&info);
  const size_t page = info.dwPageSize;
  const size_t pages = (n + page - 1) / page + 1;
  char* base = static_cast<char*>(VirtualAlloc(nullptr, (pages + 1) * page, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
  if (base == nullptr) return false;
  DWORD old = 0;
  VirtualProtect(base + pages * page, page, PAGE_NOACCESS, &old);
  char* at = base + pages * page - n;
  if (n != 0) std::memcpy(at, queue.data(), n);
  const bool found = gesher::ws::SeqpacketQueueHoldsReset(at, n);
  VirtualFree(base, 0, MEM_RELEASE);
  return found;
}

}  // namespace

int main() {
  std::printf("seqpacket queue walk:\n");
  std::vector<char> queue;
  Record(&queue, 10);
  Record(&queue, 0);
  Record(&queue, 300);
  const size_t records = queue.size();
  Record(&queue, 0, 2);  // the reset marker
  Check("a marker behind three records is found", HoldsReset(queue, queue.size()));
  Check("records alone hold none", !HoldsReset(queue, records));
  Check("nothing queued holds none", !HoldsReset(queue, 0));
  Check("a partial header holds none", !HoldsReset(queue, 20));

  // The last record is cut short: its header promises more than is queued.
  std::vector<char> cut;
  Record(&cut, 10);
  Record(&cut, 100000);
  for (size_t keep : {cut.size() - 1, size_t{42} + 32 + 5, size_t{42} + 32, size_t{42} + 31}) {
    char what[96];
    std::snprintf(what, sizeof(what), "a record cut at %zu of %zu queued bytes: no read past them", keep, cut.size());
    Check(what, !HoldsReset(cut, keep));
  }
  // A payload length that would carry the walk far past the queue.
  std::vector<char> overshoot;
  Record(&overshoot, 5);
  reinterpret_cast<Header*>(overshoot.data())->payload = 400000;
  Check("a header claiming 400000 payload bytes over 37 queued", !HoldsReset(overshoot, overshoot.size()));
  Record(&overshoot, 0, 2);
  Check("and a marker after it is not taken from inside that record", !HoldsReset(overshoot, overshoot.size()));
  std::vector<char> invalid(64, 'z');
  Check("bytes that are not a record hold none", !HoldsReset(invalid, invalid.size()));

  std::printf("seqpacket queue walk: %d checks, %d failures\n", checks, failures);
  return failures == 0 ? 0 : 1;
}
