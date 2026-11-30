// Linux pipe(7) contracts for concurrent writers, through the production
// descriptor layer (roadmap #56 N30): writes of at most PIPE_BUF bytes are
// never interleaved with other writers' bytes, from threads and from separate
// processes sharing one open file description, blocking or not; a
// nonblocking write of at most PIPE_BUF bytes is all or nothing; end of file
// waits for every write end (dups and ends inherited by other processes), and
// EPIPE for every read end; O_NONBLOCK belongs to the open file description;
// F_SETPIPE_SZ/F_GETPIPE_SZ, FIONREAD and POLLOUT agree with the pipe.
// FIFOs (ADR 0097) get the same concurrent-writer contract across processes.
// Every wait is bounded; timing only decides how much backpressure builds up.
#include "exec_spawn.h"
#include "../../compat/posix/src/ofd_internal.h"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <io.h>
#include <poll.h>
#include <pthread.h>
#include <string>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <vector>

#ifndef F_SETPIPE_SZ
#define F_SETPIPE_SZ 1031
#endif
#ifndef F_GETPIPE_SZ
#define F_GETPIPE_SZ 1032
#endif

namespace {
int checks, failures;
void Check(const char* name, bool ok) {
  ++checks;
  if (!ok) {
    ++failures;
    std::printf("FAIL pipe writers: %s errno=%d win32=%lu\n", name, errno, GetLastError());
    std::fflush(stdout);
  }
}
void Phase(const char* name) {
  std::printf("PIPE_WRITERS_PHASE %s\n", name);
  std::fflush(stdout);
}
void SleepMs(int ms) {
  timespec delay{ms / 1000, (ms % 1000) * 1000000L};
  nanosleep(&delay, nullptr);
}

constexpr unsigned kPipeBuf = 4096;
constexpr int kChildFd = 37;

// A record: the writer's number, its sequence number, then bytes derived
// from both, so a record with another writer's bytes in it is detected.
unsigned char Fill(unsigned writer, uint32_t sequence, size_t i) {
  return static_cast<unsigned char>((writer * 131u + sequence * 7u + i * 13u) & 0xff);
}
void MakeRecord(unsigned writer, uint32_t sequence, unsigned char* out, size_t size) {
  for (size_t i = 0; i != size; ++i) out[i] = Fill(writer, sequence, i);
  out[0] = static_cast<unsigned char>(writer);
  if (size >= 5) std::memcpy(out + 1, &sequence, 4);
}
// Splits the stream into records of `size`: each intact, each writer's in
// order and complete.
bool VerifyStream(const std::vector<unsigned char>& stream, size_t size, unsigned writers,
                  uint32_t per_writer, const char* name) {
  if (stream.size() != size * writers * per_writer) {
    std::printf("PIPE_WRITERS_STREAM %s bytes=%zu expected=%zu\n", name, stream.size(),
                size * writers * per_writer);
    return false;
  }
  std::vector<uint32_t> next(writers + 1, 0);
  for (size_t at = 0; at < stream.size(); at += size) {
    const unsigned char* record = stream.data() + at;
    const unsigned writer = record[0];
    if (writer == 0 || writer > writers) {
      std::printf("PIPE_WRITERS_STREAM %s bad writer %u at %zu\n", name, writer, at);
      return false;
    }
    uint32_t sequence = 0;
    if (size >= 5) std::memcpy(&sequence, record + 1, 4);
    else sequence = next[writer];
    if (sequence != next[writer]) {
      std::printf("PIPE_WRITERS_STREAM %s writer %u sequence %u expected %u at %zu\n", name, writer,
                  sequence, next[writer], at);
      return false;
    }
    for (size_t i = size >= 5 ? 5 : 1; i != size; ++i) {
      if (record[i] != Fill(writer, sequence, i)) {
        std::printf("PIPE_WRITERS_STREAM %s interleaved record writer=%u sequence=%u offset=%zu at=%zu\n",
                    name, writer, sequence, i, at);
        return false;
      }
    }
    ++next[writer];
  }
  for (unsigned w = 1; w <= writers; ++w)
    if (next[w] != per_writer) return false;
  return true;
}

// Writes `count` records of `size` bytes as writer `writer` to `fd`. With a
// nonblocking description, EAGAIN waits in poll for POLLOUT. A write of at
// most PIPE_BUF bytes must move all of it or nothing.
int WriteRecords(int fd, unsigned writer, uint32_t count, size_t size) {
  std::vector<unsigned char> record(size);
  for (uint32_t sequence = 0; sequence != count; ++sequence) {
    MakeRecord(writer, sequence, record.data(), size);
    size_t done = 0;
    int stalls = 0;
    while (done < size) {
      const ssize_t n = write(fd, record.data() + done, size - done);
      if (n > 0) {
        if (size <= kPipeBuf && static_cast<size_t>(n) != size) return 10;  // split record
        done += static_cast<size_t>(n);
        stalls = 0;
        continue;
      }
      if (n == 0) return 11;
      if (errno != EAGAIN) return 12;
      if (size <= kPipeBuf && done != 0) return 13;
      if (++stalls > 20000) return 14;  // about 20 s without room
      pollfd ready{fd, POLLOUT, 0};
      if (poll(&ready, 1, 1) < 0) return 15;
    }
  }
  return 0;
}

// Reads until end of file (or `limit` bytes), in odd sizes that split
// records across reads; a nonblocking reader waits in poll.
std::vector<unsigned char> ReadAll(int fd, size_t limit, int initial_delay_ms, bool* timed_out) {
  std::vector<unsigned char> stream;
  if (initial_delay_ms) SleepMs(initial_delay_ms);  // let the writers meet a full pipe
  static const size_t kSizes[] = {1, 4095, 7, 8193, 4096, 333, 65536, 4097};
  std::vector<unsigned char> buffer(65536);
  unsigned turn = 0;
  int idle = 0;
  *timed_out = false;
  while (stream.size() < limit) {
    const size_t want = std::min(kSizes[turn++ % 8], limit - stream.size());
    const ssize_t n = read(fd, buffer.data(), want);
    if (n > 0) {
      stream.insert(stream.end(), buffer.begin(), buffer.begin() + n);
      idle = 0;
      continue;
    }
    if (n == 0) break;
    if (errno != EAGAIN || ++idle > 20000) { *timed_out = errno == EAGAIN; break; }
    pollfd ready{fd, POLLIN, 0};
    poll(&ready, 1, 1);
  }
  return stream;
}

struct ThreadWriter {
  int fd;
  unsigned writer;
  uint32_t count;
  size_t size;
  int result = -1;
  bool close_after = true;
};
void* RunThreadWriter(void* raw) {
  auto* state = static_cast<ThreadWriter*>(raw);
  state->result = WriteRecords(state->fd, state->writer, state->count, state->size);
  if (state->close_after) close(state->fd);
  return nullptr;
}

// Writer threads, each with its own dup of the write end (one shared open
// file description); the original closes at once, so end of file comes only
// after the last dup closes.
void ThreadWriters(size_t size, bool nonblocking, unsigned writers, uint32_t per_writer) {
  char name[96];
  std::snprintf(name, sizeof(name), "threads size=%zu %s", size, nonblocking ? "nonblocking" : "blocking");
  Phase(name);
  int ends[2];
  if (pipe2(ends, O_CLOEXEC | (nonblocking ? O_NONBLOCK : 0)) != 0) { Check("thread writers pipe", false); return; }
  std::vector<ThreadWriter> states(writers);
  std::vector<pthread_t> threads(writers);
  std::vector<bool> started(writers, false);
  for (unsigned i = 0; i != writers; ++i) {
    states[i] = {dup(ends[1]), i + 1, per_writer, size};
    started[i] = states[i].fd >= 0 && pthread_create(&threads[i], nullptr, RunThreadWriter, &states[i]) == 0;
    Check("start a writer thread with its own dup", started[i]);
  }
  close(ends[1]);
  bool timed_out = false;
  const std::vector<unsigned char> stream = ReadAll(ends[0], SIZE_MAX, 50, &timed_out);
  bool written = true;
  for (unsigned i = 0; i != writers; ++i) {
    if (!started[i]) continue;
    pthread_join(threads[i], nullptr);
    if (states[i].result != 0) {
      std::printf("PIPE_WRITERS_THREAD %s writer=%u result=%d\n", name, i + 1, states[i].result);
      written = false;
    }
  }
  Check("every writer thread wrote whole records", written && !timed_out);
  Check("records from writer threads are never interleaved", VerifyStream(stream, size, writers, per_writer, name));
  close(ends[0]);
}

// Separate processes sharing one open file description inherited as fd 37.
gesher::exec::Launch Target(const std::wstring& path, const std::wstring& mode) {
  gesher::exec::Launch result;
  result.application = path;
  gesher::exec::AppendQuoted(&result.command_line, path);
  result.command_line += L' ';
  result.command_line += mode;
  result.kind = "exe";
  return result;
}
std::wstring Self() {
  wchar_t image[32768];
  const DWORD length = GetModuleFileNameW(nullptr, image, 32768);
  return std::wstring(image, length);
}
bool WaitChild(PROCESS_INFORMATION* child, DWORD timeout_ms = 30000) {
  if (child->hThread) CloseHandle(child->hThread);
  DWORD status = 127;
  const bool done = WaitForSingleObject(child->hProcess, timeout_ms) == WAIT_OBJECT_0;
  if (done) GetExitCodeProcess(child->hProcess, &status);
  else { TerminateProcess(child->hProcess, 127); WaitForSingleObject(child->hProcess, 2000); }
  if (!done || status != 0)
    std::printf("PIPE_WRITERS_CHILD pid=%lu completed=%d status=%lu\n", child->dwProcessId, done, status);
  CloseHandle(child->hProcess);
  *child = {};
  return done && status == 0;
}
bool SpawnWithFd(const std::wstring& mode, int fd, PROCESS_INFORMATION* child) {
  auto snapshot = gesher::CaptureDescriptor(fd);
  if (!snapshot) return false;
  std::vector<gesher::exec::ChildFd> files{{kChildFd, snapshot->handle, snapshot}};
  return gesher::exec::SpawnWithFds(Target(Self(), mode), nullptr, L"", files, child) == 0;
}

int ChildWriter(unsigned writer, uint32_t count, size_t size, int expect_nonblocking) {
  const int flags = fcntl(kChildFd, F_GETFL);
  if (flags < 0 || (flags & O_ACCMODE) != O_WRONLY) return 2;
  if (((flags & O_NONBLOCK) != 0) != (expect_nonblocking != 0)) return 3;
  return WriteRecords(kChildFd, writer, count, size);
}

void ProcessWriters(size_t size, bool nonblocking, unsigned processes, uint32_t per_writer,
                    bool parent_thread_too) {
  char name[112];
  std::snprintf(name, sizeof(name), "processes size=%zu %s%s", size, nonblocking ? "nonblocking" : "blocking",
                parent_thread_too ? " with a parent thread" : "");
  Phase(name);
  int ends[2];
  if (pipe2(ends, O_CLOEXEC | (nonblocking ? O_NONBLOCK : 0)) != 0) { Check("process writers pipe", false); return; }
  std::vector<PROCESS_INFORMATION> children(processes);
  std::vector<bool> spawned(processes, false);
  for (unsigned i = 0; i != processes; ++i) {
    wchar_t mode[96];
    std::swprintf(mode, 96, L"--writer %u %u %zu %d", i + 1, per_writer, size, nonblocking ? 1 : 0);
    spawned[i] = SpawnWithFd(mode, ends[1], &children[i]);
    Check("spawn a writer process sharing the write end", spawned[i]);
  }
  ThreadWriter local{-1, processes + 1, per_writer, size};
  pthread_t thread{};
  bool local_started = false;
  if (parent_thread_too) {
    local.fd = dup(ends[1]);
    local_started = local.fd >= 0 && pthread_create(&thread, nullptr, RunThreadWriter, &local) == 0;
    Check("start the parent's writer thread", local_started);
  }
  // The children hold the only other write ends: end of file waits for them.
  close(ends[1]);
  bool timed_out = false;
  const std::vector<unsigned char> stream = ReadAll(ends[0], SIZE_MAX, 50, &timed_out);
  bool exited = true;
  for (unsigned i = 0; i != processes; ++i)
    if (spawned[i] && !WaitChild(&children[i])) exited = false;
  if (local_started) {
    pthread_join(thread, nullptr);
    if (local.result != 0) exited = false;
  }
  Check("every writer process wrote whole records and exited", exited && !timed_out);
  const unsigned writers = processes + (parent_thread_too ? 1 : 0);
  Check("records from writer processes are never interleaved",
        VerifyStream(stream, size, writers, per_writer, name));
  close(ends[0]);
}

// Large blocking writes from several threads: not atomic, but each write
// completes in full and every byte arrives.
struct LargeWriter { int fd; unsigned char marker; size_t size; ssize_t result = -1; };
void* RunLargeWriter(void* raw) {
  auto* state = static_cast<LargeWriter*>(raw);
  std::vector<unsigned char> bytes(state->size, state->marker);
  state->result = write(state->fd, bytes.data(), bytes.size());
  return nullptr;
}
void LargeWrites() {
  Phase("large blocking writes complete");
  int ends[2];
  if (pipe(ends) != 0) { Check("large writes pipe", false); return; }
  constexpr size_t kSize = 3 * 65536 + 17;
  LargeWriter states[3] = {{ends[1], 'x', kSize}, {ends[1], 'y', kSize}, {ends[1], 'z', kSize}};
  pthread_t threads[3];
  bool started[3];
  for (int i = 0; i != 3; ++i) started[i] = pthread_create(&threads[i], nullptr, RunLargeWriter, &states[i]) == 0;
  bool timed_out = false;
  const std::vector<unsigned char> stream = ReadAll(ends[0], 3 * kSize, 20, &timed_out);
  bool complete = true;
  for (int i = 0; i != 3; ++i) {
    if (started[i]) pthread_join(threads[i], nullptr);
    complete = complete && started[i] && states[i].result == static_cast<ssize_t>(kSize);
  }
  Check("each blocking write larger than the pipe returns its full count", complete);
  size_t counts[3] = {0, 0, 0};
  for (unsigned char c : stream) {
    if (c >= 'x' && c <= 'z') ++counts[c - 'x'];
  }
  Check("every byte of every large write arrives",
        stream.size() == 3 * kSize && counts[0] == kSize && counts[1] == kSize && counts[2] == kSize);
  close(ends[1]);
  char byte;
  Check("end of file after the last writer", read(ends[0], &byte, 1) == 0);
  close(ends[0]);
}

int Buffered(int fd) {
  int bytes = -1;
  return ioctl(fd, FIONREAD, &bytes) == 0 ? bytes : -1;
}

// Nonblocking writes against a full pipe: EAGAIN, never part of a PIPE_BUF
// record; a larger write takes what fits; POLLOUT needs PIPE_BUF of room.
void NonblockingBackpressure() {
  Phase("nonblocking backpressure");
  int ends[2];
  if (pipe2(ends, O_CLOEXEC | O_NONBLOCK) != 0) { Check("backpressure pipe", false); return; }
  const int capacity = fcntl(ends[1], F_GETPIPE_SZ);
  Check("F_GETPIPE_SZ reports a capacity of at least PIPE_BUF", capacity >= static_cast<int>(kPipeBuf));
  Check("F_GETPIPE_SZ agrees on both ends", fcntl(ends[0], F_GETPIPE_SZ) == capacity);
  std::vector<unsigned char> chunk(4 * 65536, 'f');
  size_t accepted = 0;
  ssize_t n;
  while ((n = write(ends[1], chunk.data(), kPipeBuf)) > 0) {
    Check("a PIPE_BUF write into a filling pipe is whole", n == static_cast<ssize_t>(kPipeBuf));
    accepted += static_cast<size_t>(n);
    if (accepted > 16u * 1024 * 1024) break;
  }
  Check("a full pipe reports EAGAIN", n == -1 && errno == EAGAIN);
  Check("the pipe accepted its capacity in PIPE_BUF records", capacity > 0 && accepted == static_cast<size_t>(capacity));
  Check("FIONREAD counts every buffered byte", Buffered(ends[0]) == static_cast<int>(accepted));
  pollfd ready{ends[1], POLLOUT, 0};
  Check("a full pipe is not writable", poll(&ready, 1, 0) == 0);
  for (size_t size : {size_t{1}, size_t{100}, size_t{kPipeBuf}, size_t{kPipeBuf + 1}, size_t{65536}}) {
    Check("every write to a full pipe is EAGAIN", write(ends[1], chunk.data(), size) == -1 && errno == EAGAIN);
  }
  // Free less than PIPE_BUF: a PIPE_BUF record still does not fit.
  std::vector<unsigned char> sink(65536);
  Check("drain 1000 bytes", read(ends[0], sink.data(), 1000) == 1000);
  const int before = Buffered(ends[0]);
  Check("a PIPE_BUF write without room for all of it is EAGAIN",
        write(ends[1], chunk.data(), kPipeBuf) == -1 && errno == EAGAIN);
  Check("and moves no byte", Buffered(ends[0]) == before);
  ready = {ends[1], POLLOUT, 0};
  Check("less than PIPE_BUF of room is not POLLOUT", poll(&ready, 1, 0) == 0);
  // Free two pages and more: a write beyond PIPE_BUF takes part of itself.
  Check("drain 9192 more bytes", read(ends[0], sink.data(), 9192) == 9192);
  ready = {ends[1], POLLOUT, 0};
  Check("PIPE_BUF of room is POLLOUT", poll(&ready, 1, 0) == 1 && ready.revents == POLLOUT);
  const int held = Buffered(ends[0]);
  n = write(ends[1], chunk.data(), 65536);
  Check("a nonblocking write beyond PIPE_BUF is partial, not EAGAIN",
        n > 0 && n < 65536 && Buffered(ends[0]) == held + n);
  // Drain everything: the pipe takes a full capacity again.
  while (read(ends[0], sink.data(), sink.size()) > 0) {}
  Check("a drained pipe reads EAGAIN", errno == EAGAIN);
  n = write(ends[1], chunk.data(), static_cast<size_t>(capacity) + 4096);
  Check("an empty pipe takes a full capacity from one large write", n == capacity);
  close(ends[0]);
  close(ends[1]);
}

// F_SETPIPE_SZ: the capacity it reports is the one writes meet.
void SetPipeSize() {
  Phase("F_SETPIPE_SZ");
  int ends[2];
  if (pipe2(ends, O_CLOEXEC | O_NONBLOCK) != 0) { Check("pipe size pipe", false); return; }
  const int initial = fcntl(ends[1], F_GETPIPE_SZ);
  for (int request : {1, 4096, 5000, 16384, 65536}) {
    const int set = fcntl(ends[1], F_SETPIPE_SZ, request);
    Check("F_SETPIPE_SZ at most the default returns a capacity of at least the request",
          set >= request && set >= static_cast<int>(kPipeBuf) && fcntl(ends[0], F_GETPIPE_SZ) == set);
  }
  Check("a negative size is EINVAL", fcntl(ends[1], F_SETPIPE_SZ, -1) == -1 && errno == EINVAL);
  const int current = fcntl(ends[1], F_GETPIPE_SZ);
  const int grown = fcntl(ends[1], F_SETPIPE_SZ, 1 << 20);
  Check("growing past the pipe's allocation succeeds with that size or fails with EPERM",
        (grown >= (1 << 20) && fcntl(ends[1], F_GETPIPE_SZ) == grown) ||
        (grown == -1 && errno == EPERM && fcntl(ends[1], F_GETPIPE_SZ) == current));
  const int capacity = fcntl(ends[1], F_GETPIPE_SZ);
  std::vector<unsigned char> chunk(static_cast<size_t>(capacity) + 8192, 's');
  size_t accepted = 0;
  ssize_t n;
  while ((n = write(ends[1], chunk.data(), kPipeBuf)) > 0) accepted += static_cast<size_t>(n);
  Check("writes meet the reported capacity", accepted == static_cast<size_t>(capacity));
  // Linux refuses a capacity below the buffered bytes (EBUSY); a capacity
  // larger than asked for must still hold them.
  const int shrunk = fcntl(ends[1], F_SETPIPE_SZ, 4096);
  Check("F_SETPIPE_SZ on a full pipe never drops below its bytes",
        (shrunk == -1 && errno == EBUSY) || (shrunk >= static_cast<int>(accepted) && Buffered(ends[0]) == static_cast<int>(accepted)));
  int file = open("NUL", O_RDWR);
  if (file >= 0) {
    Check("F_SETPIPE_SZ on a non-pipe is EBADF", fcntl(file, F_SETPIPE_SZ, 65536) == -1 && errno == EBADF);
    close(file);
  }
  (void)initial;
  close(ends[0]);
  close(ends[1]);
}

// End of file and EPIPE with dups, blocked peers and other processes' ends.
struct Blocked { int fd; ssize_t result = -9; int error = 0; std::atomic<bool> done{false}; size_t size = 1; };
void* BlockedRead(void* raw) {
  auto* state = static_cast<Blocked*>(raw);
  char buffer[16];
  state->result = read(state->fd, buffer, std::min(state->size, sizeof(buffer)));
  state->error = errno;
  state->done.store(true);
  return nullptr;
}
void* BlockedWrite(void* raw) {
  auto* state = static_cast<Blocked*>(raw);
  std::vector<unsigned char> bytes(state->size, 'w');
  state->result = write(state->fd, bytes.data(), bytes.size());
  state->error = errno;
  state->done.store(true);
  return nullptr;
}
bool AwaitDone(const Blocked& state, int ms) {
  for (int waited = 0; waited < ms && !state.done.load(); waited += 2) SleepMs(2);
  return state.done.load();
}

int ChildHoldReader(const char* event_name) {
  HANDLE release = OpenEventA(SYNCHRONIZE, FALSE, event_name);
  if (!release) return 2;
  const int flags = fcntl(kChildFd, F_GETFL);
  if (flags < 0 || (flags & O_ACCMODE) != O_RDONLY) return 3;
  // Hold the inherited read end without reading until released.
  return WaitForSingleObject(release, 20000) == WAIT_OBJECT_0 ? 0 : 4;
}
int ChildHoldWriter(const char* event_name) {
  HANDLE release = OpenEventA(SYNCHRONIZE, FALSE, event_name);
  if (!release) return 2;
  if (write(kChildFd, "c", 1) != 1) return 3;
  return WaitForSingleObject(release, 20000) == WAIT_OBJECT_0 ? 0 : 4;
}

void WriterLifetime() {
  Phase("end of file waits for every write end");
  int ends[2];
  if (pipe(ends) != 0) { Check("lifetime pipe", false); return; }
  const int alias = dup(ends[1]);
  Blocked reader{ends[0]};
  pthread_t thread;
  bool started = pthread_create(&thread, nullptr, BlockedRead, &reader) == 0;
  Check("start a blocked reader", started);
  SleepMs(30);
  close(ends[1]);
  Check("a dup of the writer keeps a blocked reader waiting", !AwaitDone(reader, 60));
  close(alias);
  Check("closing the last writer ends the blocked read with end of file",
        AwaitDone(reader, 5000) && reader.result == 0);
  if (started) pthread_join(thread, nullptr);
  close(ends[0]);

  Phase("end of file waits for another process's inherited write end");
  if (pipe(ends) != 0) { Check("inherited writer pipe", false); return; }
  char event_name[96];
  std::snprintf(event_name, sizeof(event_name), "Local\\gesher-pipe-writers-%lu-w", GetCurrentProcessId());
  HANDLE release = CreateEventA(nullptr, TRUE, FALSE, event_name);
  PROCESS_INFORMATION child{};
  wchar_t mode[128];
  std::swprintf(mode, 128, L"--hold-writer %hs", event_name);
  const bool spawned = release && SpawnWithFd(mode, ends[1], &child);
  Check("spawn a process holding the write end", spawned);
  close(ends[1]);
  char byte = 0;
  Check("the other process's write arrives", spawned && read(ends[0], &byte, 1) == 1 && byte == 'c');
  Blocked waiting{ends[0]};
  started = spawned && pthread_create(&thread, nullptr, BlockedRead, &waiting) == 0;
  Check("a reader waits while another process holds a write end", started && !AwaitDone(waiting, 80));
  if (release) SetEvent(release);
  if (spawned) Check("the holding process exits", WaitChild(&child));
  Check("its exit ends the read with end of file", !started || (AwaitDone(waiting, 5000) && waiting.result == 0));
  if (started) pthread_join(thread, nullptr);
  if (release) CloseHandle(release);
  close(ends[0]);
}

void ReaderLifetime() {
  Phase("EPIPE waits for every read end");
  int ends[2];
  if (pipe(ends) != 0) { Check("reader lifetime pipe", false); return; }
  const int alias = dup(ends[0]);
  close(ends[0]);
  Check("a dup of the reader keeps writes going", write(ends[1], "a", 1) == 1);
  close(alias);
  Check("a write without any read end fails with EPIPE", write(ends[1], "b", 1) == -1 && errno == EPIPE);
  std::vector<unsigned char> big(70000, 'e');
  Check("a large write without any read end fails with EPIPE",
        write(ends[1], big.data(), big.size()) == -1 && errno == EPIPE);
  pollfd ready{ends[1], POLLOUT, 0};
  Check("a writer without readers polls POLLERR", poll(&ready, 1, 0) == 1 && (ready.revents & POLLERR) != 0);
  close(ends[1]);

  Phase("a writer blocked on a full pipe gets EPIPE when the last reader closes");
  if (pipe(ends) != 0) { Check("blocked writer pipe", false); return; }
  const int flags = fcntl(ends[1], F_GETFL);
  fcntl(ends[1], F_SETFL, flags | O_NONBLOCK);
  std::vector<unsigned char> chunk(kPipeBuf, 'p');
  while (write(ends[1], chunk.data(), chunk.size()) > 0) {}
  fcntl(ends[1], F_SETFL, flags);
  Blocked writer{ends[1]};
  writer.size = kPipeBuf;
  pthread_t thread;
  const bool started = pthread_create(&thread, nullptr, BlockedWrite, &writer) == 0;
  Check("a PIPE_BUF write waits on a full pipe", started && !AwaitDone(writer, 80));
  close(ends[0]);
  Check("closing the last reader ends it with EPIPE",
        AwaitDone(writer, 5000) && writer.result == -1 && writer.error == EPIPE);
  if (started) pthread_join(thread, nullptr);
  close(ends[1]);

  Phase("EPIPE waits for another process's inherited read end");
  if (pipe(ends) != 0) { Check("inherited reader pipe", false); return; }
  char event_name[96];
  std::snprintf(event_name, sizeof(event_name), "Local\\gesher-pipe-writers-%lu-r", GetCurrentProcessId());
  HANDLE release = CreateEventA(nullptr, TRUE, FALSE, event_name);
  PROCESS_INFORMATION child{};
  wchar_t mode[128];
  std::swprintf(mode, 128, L"--hold-reader %hs", event_name);
  const bool spawned = release && SpawnWithFd(mode, ends[0], &child);
  Check("spawn a process holding the read end", spawned);
  close(ends[0]);
  Check("writes go on while another process holds a read end", spawned && write(ends[1], "h", 1) == 1);
  if (release) SetEvent(release);
  if (spawned) Check("the holding process exits", WaitChild(&child));
  Check("its exit makes writes fail with EPIPE", write(ends[1], "i", 1) == -1 && errno == EPIPE);
  if (release) CloseHandle(release);
  close(ends[1]);
}

// An empty pipe is writable whatever the reader waits for: a reader blocked
// with a buffer as large as the pipe (cat, a 64 KiB stdin read) must not hide
// POLLOUT from an event-loop writer, which would then wait forever.
struct LargeRead { int fd; size_t size; ssize_t result = -9; std::atomic<bool> done{false}; };
void* RunLargeRead(void* raw) {
  auto* state = static_cast<LargeRead*>(raw);
  std::vector<unsigned char> buffer(state->size);
  state->result = read(state->fd, buffer.data(), buffer.size());
  state->done.store(true);
  return nullptr;
}
void WritableWhileReaderWaits() {
  for (size_t size : {size_t{100}, size_t{61441}, size_t{65536}, size_t{131072}}) {
    char name[80];
    std::snprintf(name, sizeof(name), "empty pipe is writable while a %zu-byte read waits", size);
    Phase(name);
    int ends[2];
    if (pipe(ends) != 0) { Check("waiting reader pipe", false); continue; }
    Check("nonblocking writer", fcntl(ends[1], F_SETFL, O_NONBLOCK) == 0);
    LargeRead reader{ends[0], size};
    pthread_t thread;
    const bool started = pthread_create(&thread, nullptr, RunLargeRead, &reader) == 0;
    Check("start a reader blocked on the empty pipe", started);
    SleepMs(50);
    Check("the reader is still waiting", started && !reader.done.load());
    pollfd ready{ends[1], POLLOUT, 0};
    Check("the empty pipe's writer polls POLLOUT", poll(&ready, 1, 0) == 1 && ready.revents == POLLOUT);
    std::vector<unsigned char> record(kPipeBuf, 'r');
    const ssize_t n = write(ends[1], record.data(), record.size());
    Check("a nonblocking PIPE_BUF write into the empty pipe is whole", n == static_cast<ssize_t>(kPipeBuf));
    for (int waited = 0; started && waited < 5000 && !reader.done.load(); waited += 2) SleepMs(2);
    Check("the waiting reader gets the record", reader.done.load() &&
          reader.result == static_cast<ssize_t>(std::min(size, size_t{kPipeBuf})));
    if (started) pthread_join(thread, nullptr);
    // A blocking read of buffered bytes still takes all it asks for.
    std::vector<unsigned char> full(65536, 'b');
    const int left = Buffered(ends[0]);
    if (left > 0) read(ends[0], full.data(), static_cast<size_t>(left));
    size_t queued = 0;
    while (queued < full.size()) {
      const ssize_t put = write(ends[1], full.data(), kPipeBuf);
      if (put <= 0) break;
      queued += static_cast<size_t>(put);
    }
    const ssize_t got = read(ends[0], full.data(), std::min(size, queued));
    Check("a blocking read of buffered bytes takes all it asks for",
          left >= 0 && queued != 0 && got == static_cast<ssize_t>(std::min(size, queued)));
    close(ends[0]);
    close(ends[1]);
  }
}

// A read that waits on an empty pipe returns all of the one write that wakes
// it, up to what it asked for, however large its buffer: read(61441) woken by
// write(61441) or write(70000) returns 61441 bytes, as on Linux.
void WaitingReadTakesWholeWrite() {
  struct Case { size_t read, write; };
  for (const Case c : {Case{61441, 61441}, Case{61441, 70000}, Case{65536, 65536}, Case{131072, 65536},
                       Case{65535, 4097}}) {
    char name[96];
    std::snprintf(name, sizeof(name), "pending read(%zu) gets write(%zu)", c.read, c.write);
    Phase(name);
    int ends[2];
    if (pipe(ends) != 0) { Check("pending read pipe", false); continue; }
    LargeRead reader{ends[0], c.read};
    pthread_t thread;
    const bool started = pthread_create(&thread, nullptr, RunLargeRead, &reader) == 0;
    Check("start a reader blocked on the empty pipe", started);
    SleepMs(50);
    Check("the reader is still waiting", started && !reader.done.load());
    std::vector<unsigned char> bytes(c.write, 'w');
    Check("the blocking write completes whole", write(ends[1], bytes.data(), bytes.size()) ==
                                                    static_cast<ssize_t>(c.write));
    for (int waited = 0; started && waited < 5000 && !reader.done.load(); waited += 2) SleepMs(2);
    const ssize_t expected = static_cast<ssize_t>(std::min(c.read, c.write));
    Check("the waiting read returns all of the write it asked for", reader.done.load() && reader.result == expected);
    if (reader.result != expected) std::printf("PIPE_WRITERS_PENDING %s result=%zd\n", name, reader.result);
    if (started) pthread_join(thread, nullptr);
    Check("the rest stays in the pipe", Buffered(ends[0]) == static_cast<int>(c.write - std::min(c.read, c.write)));
    close(ends[0]);
    close(ends[1]);
  }
}

// O_NONBLOCK belongs to the open file description: a dup sees F_SETFL.
void SharedStatusFlags() {
  Phase("O_NONBLOCK is shared by dup");
  int ends[2];
  if (pipe(ends) != 0) { Check("status pipe", false); return; }
  const int alias = dup(ends[0]);
  Check("a new pipe blocks", (fcntl(ends[0], F_GETFL) & O_NONBLOCK) == 0);
  Check("F_SETFL O_NONBLOCK on a dup", fcntl(alias, F_SETFL, O_NONBLOCK) == 0);
  Check("the original sees O_NONBLOCK", (fcntl(ends[0], F_GETFL) & O_NONBLOCK) != 0);
  char byte;
  Check("and reads an empty pipe with EAGAIN", read(ends[0], &byte, 1) == -1 && errno == EAGAIN);
  Check("clearing it through the original", fcntl(ends[0], F_SETFL, 0) == 0 &&
        (fcntl(alias, F_GETFL) & O_NONBLOCK) == 0);
  close(alias);
  close(ends[0]);
  close(ends[1]);
}

// A FIFO opened by path in separate processes: the same contracts.
int ChildFifoWriter(const char* path, unsigned writer, uint32_t count, size_t size) {
  const int fd = open(path, O_WRONLY);
  if (fd < 0) return 2;
  const int result = WriteRecords(fd, writer, count, size);
  close(fd);
  return result;
}
void FifoWriters(size_t size) {
  char name[64];
  std::snprintf(name, sizeof(name), "fifo processes size=%zu", size);
  Phase(name);
  char path[64];
  std::snprintf(path, sizeof(path), "gesher-pipe-writers-%lu", GetCurrentProcessId());
  unlink(path);
  if (mkfifo(path, 0600) != 0) { Check("mkfifo", false); return; }
  const int reader = open(path, O_RDONLY | O_NONBLOCK);
  const int keeper = reader >= 0 ? open(path, O_WRONLY | O_NONBLOCK) : -1;
  Check("open the FIFO's reader and a writer", reader >= 0 && keeper >= 0);
  if (reader < 0 || keeper < 0) {
    if (reader >= 0) close(reader);
    unlink(path);
    return;
  }
  const int fifo_capacity = fcntl(reader, F_GETPIPE_SZ);
  Check("F_SETPIPE_SZ on a FIFO grants its capacity",
        fifo_capacity >= static_cast<int>(kPipeBuf) && fcntl(keeper, F_SETPIPE_SZ, 4096) == fifo_capacity);
  const int fifo_grown = fcntl(keeper, F_SETPIPE_SZ, 1 << 20);
  Check("growing a FIFO succeeds with that size or fails with EPERM",
        (fifo_grown >= (1 << 20) && fcntl(reader, F_GETPIPE_SZ) == fifo_grown) ||
        (fifo_grown == -1 && errno == EPERM && fcntl(reader, F_GETPIPE_SZ) == fifo_capacity));
  fcntl(reader, F_SETFL, 0);
  constexpr unsigned kProcesses = 3;
  constexpr uint32_t kRecords = 48;
  PROCESS_INFORMATION children[kProcesses] = {};
  bool spawned[kProcesses] = {};
  for (unsigned i = 0; i != kProcesses; ++i) {
    std::wstring command = L"\"" + Self() + L"\" --fifo-writer " + std::wstring(path, path + std::strlen(path));
    wchar_t tail[64];
    std::swprintf(tail, 64, L" %u %u %zu", i + 1, kRecords, size);
    command += tail;
    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    spawned[i] = CreateProcessW(nullptr, command.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr,
                                nullptr, &startup, &children[i]) != FALSE;
    Check("start an independent FIFO writer process", spawned[i]);
  }
  bool timed_out = false;
  std::vector<unsigned char> stream = ReadAll(reader, size * kProcesses * kRecords, 50, &timed_out);
  bool exited = true;
  for (unsigned i = 0; i != kProcesses; ++i)
    if (spawned[i] && !WaitChild(&children[i])) exited = false;
  Check("every FIFO writer process wrote whole records", exited && !timed_out);
  Check("FIFO records from separate processes are never interleaved",
        VerifyStream(stream, size, kProcesses, kRecords, name));
  close(keeper);
  char byte;
  Check("the FIFO reads end of file after its last writer", read(reader, &byte, 1) == 0);
  close(reader);
  unlink(path);
}
}  // namespace

int main(int argc, char** argv) {
  if (argc == 6 && std::strcmp(argv[1], "--writer") == 0) {
    return ChildWriter(static_cast<unsigned>(std::atoi(argv[2])), static_cast<uint32_t>(std::atoi(argv[3])),
                       static_cast<size_t>(std::atoi(argv[4])), std::atoi(argv[5]));
  }
  if (argc == 6 && std::strcmp(argv[1], "--fifo-writer") == 0) {
    return ChildFifoWriter(argv[2], static_cast<unsigned>(std::atoi(argv[3])),
                           static_cast<uint32_t>(std::atoi(argv[4])), static_cast<size_t>(std::atoi(argv[5])));
  }
  if (argc == 3 && std::strcmp(argv[1], "--hold-reader") == 0) return ChildHoldReader(argv[2]);
  if (argc == 3 && std::strcmp(argv[1], "--hold-writer") == 0) return ChildHoldWriter(argv[2]);

  SharedStatusFlags();
  WritableWhileReaderWaits();
  WaitingReadTakesWholeWrite();
  NonblockingBackpressure();
  SetPipeSize();
  WriterLifetime();
  ReaderLifetime();
  for (bool nonblocking : {false, true}) {
    ThreadWriters(kPipeBuf, nonblocking, 4, 48);
    ThreadWriters(1000, nonblocking, 4, 96);
    ThreadWriters(1, nonblocking, 3, 512);
  }
  LargeWrites();
  for (bool nonblocking : {false, true}) {
    ProcessWriters(kPipeBuf, nonblocking, 3, 48, false);
    ProcessWriters(777, nonblocking, 2, 96, true);
  }
  FifoWriters(kPipeBuf);
  FifoWriters(1500);
  std::printf("pipe writer contracts: %d checks, %d failures\n", checks, failures);
  return failures ? 1 : 0;
}
