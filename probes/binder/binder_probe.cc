// /dev/binder across processes (gesher-base's binder.cc over binderd), at
// the driver's ABI, as libbinder's IPCThreadState speaks it. Run in CI on
// Windows.
//
//   binder_probe              starts binderd (next to this program) on a
//                             device of its own, then a server and a client
//                             process, and reports
//   binder_probe server|client  one side (GESHER_BINDER names the device)
//
// The server becomes the context manager. The client calls it (handle 0)
// with a binder object of its own; the server, while serving that call,
// calls the object back (a nested call, which must reach the client's
// waiting thread), then replies with an object of its own and the client's
// object passed back, which must arrive as the client's own pointer. The
// client then asks for a death notification on the server's object and
// tells the server to exit: BR_DEAD_BINDER must follow, and a call to the
// dead object must fail with BR_DEAD_REPLY.
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <unistd.h>
#ifdef _WIN32
#include <windows.h>
#else
#include <limits.h>
#include <signal.h>
#include <sys/wait.h>
#endif
#ifdef __APPLE__
#include <mach-o/dyld.h>
#endif

#include <string>
#include <vector>

#include <linux/android/binder.h>
#include <gesher/revocable_file.h>

namespace {

int failures = 0;
const char* role = "probe";

#define EXPECT(cond)                                                          \
  do {                                                                        \
    if (!(cond)) {                                                            \
      fprintf(stderr, "%s: FAILED %s (line %d)\n", role, #cond, __LINE__);    \
      fflush(stderr);                                                         \
      ++failures;                                                             \
    }                                                                         \
  } while (0)

#define REQUIRE(cond)                                                         \
  do {                                                                        \
    if (!(cond)) {                                                            \
      fprintf(stderr, "%s: FAILED %s (line %d), giving up\n", role, #cond,   \
              __LINE__);                                                      \
      fflush(stderr);                                                         \
      exit(1);                                                                \
    }                                                                         \
  } while (0)

constexpr uint64_t kClientPtr = 0xC0FFEE00;
constexpr uint64_t kClientCookie = 0xC00C1E00;
constexpr uint64_t kServerPtr = 0x5E4E4000;
constexpr uint64_t kServerCookie = 0x5E4E4C00;
constexpr uint64_t kDeathCookie = 0xDEAD0000;
constexpr uint32_t kCodeHello = 1;
constexpr uint32_t kCodePing = 2;
constexpr uint32_t kCodeExit = 3;
constexpr uint32_t kCodeRevocableFd = 4;
constexpr uint32_t kCodeCheckRevoked = 5;
constexpr uint64_t kFdCookie = 0x4644434f4f4b4945ull;

// One returned command, its argument copied.
struct Command {
  uint32_t cmd;
  binder_transaction_data tr;  // BR_TRANSACTION, BR_REPLY
  binder_ptr_cookie pc;        // BR_INCREFS ... BR_DECREFS
  uint64_t cookie;             // BR_DEAD_BINDER, BR_CLEAR_DEATH_NOTIFICATION_DONE
};

// A received Binder descriptor can be forwarded through every AF_UNIX pair
// transport. Retain the received alias until its original owner revokes it.
int ForwardFile(int fd, int type, int receive_flags) {
  int pair[2];
  REQUIRE(socketpair(AF_UNIX, type, 0, pair) == 0);
  char byte = 'f';
  iovec vector{&byte, 1};
  alignas(cmsghdr) unsigned char control[CMSG_SPACE(sizeof(int))]{};
  msghdr message{};
  message.msg_iov = &vector;
  message.msg_iovlen = 1;
  message.msg_control = control;
  message.msg_controllen = sizeof(control);
  cmsghdr* header = CMSG_FIRSTHDR(&message);
  header->cmsg_level = SOL_SOCKET;
  header->cmsg_type = SCM_RIGHTS;
  header->cmsg_len = CMSG_LEN(sizeof(int));
  memcpy(CMSG_DATA(header), &fd, sizeof(fd));
  REQUIRE(sendmsg(pair[0], &message, 0) == 1);
  memset(control, 0, sizeof(control));
  byte = 0;
  REQUIRE(recvmsg(pair[1], &message, receive_flags) == 1 && byte == 'f');
  header = CMSG_FIRSTHDR(&message);
  REQUIRE((message.msg_flags & MSG_CTRUNC) == 0 && header != nullptr &&
          header->cmsg_level == SOL_SOCKET && header->cmsg_type == SCM_RIGHTS &&
          header->cmsg_len == CMSG_LEN(sizeof(int)));
  int received = -1;
  memcpy(&received, CMSG_DATA(header), sizeof(received));
  REQUIRE(received >= 0);
  const int descriptor_flags = fcntl(received, F_GETFD);
  EXPECT(descriptor_flags >= 0 &&
         ((descriptor_flags & FD_CLOEXEC) != 0) == ((receive_flags & MSG_CMSG_CLOEXEC) != 0));
  EXPECT((fcntl(fd, F_GETFD) & FD_CLOEXEC) != 0);  // the Binder alias is unchanged
  EXPECT(close(pair[0]) == 0 && close(pair[1]) == 0);
  return received;
}

struct Binder {
  int fd = -1;
  std::vector<uint8_t> out;

  void Open() {
    fd = open("/dev/binder", O_RDWR | O_CLOEXEC);
    REQUIRE(fd >= 0);
    binder_version version = {};
    REQUIRE(ioctl(fd, BINDER_VERSION, &version) == 0);
    EXPECT(version.protocol_version == BINDER_CURRENT_PROTOCOL_VERSION);
    void* map = mmap(nullptr, 1 << 20, PROT_READ, MAP_PRIVATE | MAP_NORESERVE, fd, 0);
    REQUIRE(map != MAP_FAILED);
    uint32_t max_threads = 0;
    EXPECT(ioctl(fd, BINDER_SET_MAX_THREADS, &max_threads) == 0);
  }

  void Put32(uint32_t v) { Write(&v, 4); }
  void Put64(uint64_t v) { Write(&v, 8); }
  void Write(const void* p, size_t n) {
    const uint8_t* b = static_cast<const uint8_t*>(p);
    out.insert(out.end(), b, b + n);
  }

  void Transaction(uint32_t cmd, uint32_t handle, uint32_t code, uint32_t flags,
                   const std::vector<uint8_t>& data, const std::vector<binder_size_t>& offsets) {
    binder_transaction_data tr = {};
    tr.target.handle = handle;
    tr.code = code;
    tr.flags = flags;
    tr.data_size = data.size();
    tr.offsets_size = offsets.size() * sizeof(binder_size_t);
    // The driver copies the data during the ioctl; these live until then.
    pending_data = data;
    pending_offsets = offsets;
    tr.data.ptr.buffer = reinterpret_cast<binder_uintptr_t>(pending_data.data());
    tr.data.ptr.offsets = reinterpret_cast<binder_uintptr_t>(pending_offsets.data());
    Put32(cmd);
    Write(&tr, sizeof(tr));
  }
  std::vector<uint8_t> pending_data;
  std::vector<binder_size_t> pending_offsets;

  // One BINDER_WRITE_READ: writes what was queued, reads what comes.
  std::vector<Command> Talk(bool read = true) {
    uint8_t in[512];
    binder_write_read bwr = {};
    bwr.write_buffer = reinterpret_cast<binder_uintptr_t>(out.data());
    bwr.write_size = out.size();
    bwr.read_buffer = reinterpret_cast<binder_uintptr_t>(in);
    bwr.read_size = read ? sizeof(in) : 0;
    int r = ioctl(fd, BINDER_WRITE_READ, &bwr);
    REQUIRE(r == 0);
    REQUIRE(bwr.write_consumed == out.size());
    out.clear();
    std::vector<Command> cmds;
    size_t pos = 0;
    while (pos < bwr.read_consumed) {
      Command c = {};
      memcpy(&c.cmd, in + pos, 4);
      size_t size = _IOC_SIZE(c.cmd);
      if (c.cmd == BR_TRANSACTION || c.cmd == BR_REPLY) memcpy(&c.tr, in + pos + 4, sizeof(c.tr));
      if (c.cmd == BR_INCREFS || c.cmd == BR_ACQUIRE || c.cmd == BR_RELEASE ||
          c.cmd == BR_DECREFS) {
        memcpy(&c.pc, in + pos + 4, sizeof(c.pc));
      }
      if (c.cmd == BR_DEAD_BINDER || c.cmd == BR_CLEAR_DEATH_NOTIFICATION_DONE) {
        memcpy(&c.cookie, in + pos + 4, 8);
      }
      pos += 4 + size;
      if (c.cmd != BR_NOOP) cmds.push_back(c);
    }
    return cmds;
  }

  // Answers reference count commands as IPCThreadState does.
  bool Refcount(const Command& c) {
    if (c.cmd == BR_INCREFS || c.cmd == BR_ACQUIRE) {
      Put32(c.cmd == BR_INCREFS ? BC_INCREFS_DONE : BC_ACQUIRE_DONE);
      Write(&c.pc, sizeof(c.pc));
      return true;
    }
    return c.cmd == BR_RELEASE || c.cmd == BR_DECREFS;
  }

  void FreeBuffer(const binder_transaction_data& tr) {
    Put32(BC_FREE_BUFFER);
    Put64(tr.data.ptr.buffer);
  }
};

std::vector<uint8_t> Payload(const char* text) {
  return std::vector<uint8_t>(text, text + strlen(text) + 1);
}

// A transaction's data, with its objects.
struct Data {
  std::vector<uint8_t> bytes;
  std::vector<binder_size_t> offsets;
  void File(int fd) {
    binder_fd_object object{};
    object.hdr.type = BINDER_TYPE_FD;
    object.fd = fd;
    object.cookie = kFdCookie;
    offsets.push_back(bytes.size());
    const auto* begin = reinterpret_cast<const uint8_t*>(&object);
    bytes.insert(bytes.end(), begin, begin + sizeof(object));
  }
  void Object(uint32_t type, uint64_t binder_or_handle, uint64_t cookie) {
    flat_binder_object obj = {};
    obj.hdr.type = type;
    obj.flags = FLAT_BINDER_FLAG_ACCEPTS_FDS | 0x7f;
    if (type == BINDER_TYPE_HANDLE || type == BINDER_TYPE_WEAK_HANDLE) {
      obj.handle = static_cast<uint32_t>(binder_or_handle);
    } else {
      obj.binder = binder_or_handle;
    }
    obj.cookie = cookie;
    offsets.push_back(bytes.size());
    const uint8_t* b = reinterpret_cast<const uint8_t*>(&obj);
    bytes.insert(bytes.end(), b, b + sizeof(obj));
  }
};

pid_t CurrentPid() {
#ifdef _WIN32
  return static_cast<pid_t>(GetCurrentProcessId());
#else
  return getpid();
#endif
}

void SleepMs(int ms) {
#ifdef _WIN32
  Sleep(static_cast<DWORD>(ms));
#else
  usleep(static_cast<useconds_t>(ms) * 1000);
#endif
}

// Set by the server once it is the context manager.
#ifdef _WIN32
HANDLE ReadyEvent() {
  std::string name = "gesher-binder-probe-ready-";
  const char* device = getenv("GESHER_BINDER");
  name += device != nullptr ? device : "";
  return CreateEventA(nullptr, TRUE, FALSE, name.c_str());
}

void SignalReady() { SetEvent(ReadyEvent()); }

bool WaitReady(int ms) {
  return WaitForSingleObject(ReadyEvent(), static_cast<DWORD>(ms)) == WAIT_OBJECT_0;
}
#else
std::string ReadyPath() {
  const char* tmp = getenv("TMPDIR");
  std::string path = tmp != nullptr && *tmp != '\0' ? tmp : "/tmp";
  path += "/gesher-binder-probe-ready-";
  const char* device = getenv("GESHER_BINDER");
  path += device != nullptr ? device : "";
  return path;
}

void SignalReady() {
  int fd = open(ReadyPath().c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
  if (fd >= 0) close(fd);
}

bool WaitReady(int ms) {
  std::string path = ReadyPath();
  for (int waited = 0; waited < ms; waited += 10) {
    if (access(path.c_str(), F_OK) == 0) return true;
    SleepMs(10);
  }
  return access(path.c_str(), F_OK) == 0;
}
#endif

flat_binder_object ObjectAt(const binder_transaction_data& tr, size_t i) {
  const binder_size_t* offsets = reinterpret_cast<const binder_size_t*>(tr.data.ptr.offsets);
  flat_binder_object obj;
  memcpy(&obj, reinterpret_cast<const uint8_t*>(tr.data.ptr.buffer) + offsets[i], sizeof(obj));
  return obj;
}

// --- the server ------------------------------------------------------------------

int Server() {
  role = "server";
  Binder b;
  b.Open();
  flat_binder_object ctx = {};
  ctx.flags = FLAT_BINDER_FLAG_TXN_SECURITY_CTX;
  REQUIRE(ioctl(b.fd, BINDER_SET_CONTEXT_MGR_EXT, &ctx) == 0);
  EXPECT(ioctl(b.fd, BINDER_SET_CONTEXT_MGR_EXT, &ctx) == -1 && errno == EBUSY);
  SignalReady();
  b.Put32(BC_ENTER_LOOPER);
  bool exiting = false;
  std::vector<int> retained_files;
  for (;;) {
    std::vector<Command> cmds = b.Talk();
    for (const Command& c : cmds) {
      if (b.Refcount(c)) continue;
      if (c.cmd == BR_TRANSACTION_COMPLETE) continue;
      if (c.cmd != BR_TRANSACTION) {
        fprintf(stderr, "server: unexpected command %08x\n", c.cmd);
        ++failures;
        continue;
      }
      const binder_transaction_data& tr = c.tr;
      EXPECT(tr.target.ptr == 0);  // the context manager's node
      EXPECT(tr.sender_pid != 0 && tr.sender_pid != CurrentPid());
      if (tr.code == kCodeHello) {
        EXPECT(tr.offsets_size == sizeof(binder_size_t));
        flat_binder_object obj = ObjectAt(tr, 0);
        EXPECT(obj.hdr.type == BINDER_TYPE_HANDLE);
        uint32_t client = obj.handle;
        EXPECT(client != 0);
        EXPECT(strcmp(reinterpret_cast<const char*>(tr.data.ptr.buffer) + sizeof(obj),
                      "hello") == 0);
        b.Put32(BC_INCREFS);
        b.Put32(client);
        b.Put32(BC_ACQUIRE);
        b.Put32(client);
        // The nested call: back to the client, whose thread waits for this
        // call's reply.
        b.Transaction(BC_TRANSACTION, client, kCodePing, 0, Payload("ping"), {});
        bool replied = false;
        while (!replied) {
          for (const Command& n : b.Talk()) {
            if (b.Refcount(n) || n.cmd == BR_TRANSACTION_COMPLETE) continue;
            REQUIRE(n.cmd == BR_REPLY);
            EXPECT(strcmp(reinterpret_cast<const char*>(n.tr.data.ptr.buffer), "pong") == 0);
            b.FreeBuffer(n.tr);
            replied = true;
          }
        }
        // The reply: an object of the server's, and the client's own.
        Data reply;
        reply.Object(BINDER_TYPE_BINDER, kServerPtr, kServerCookie);
        reply.Object(BINDER_TYPE_HANDLE, client, 0);
        b.FreeBuffer(tr);
        b.Transaction(BC_REPLY, 0, 0, 0, reply.bytes, reply.offsets);
        b.Put32(BC_RELEASE);
        b.Put32(client);
        b.Put32(BC_DECREFS);
        b.Put32(client);
      } else if (tr.code == kCodeRevocableFd) {
        REQUIRE(tr.offsets_size == sizeof(binder_size_t));
        const auto object = ObjectAt(tr, 0);
        REQUIRE(object.hdr.type == BINDER_TYPE_FD);
        EXPECT(object.cookie == kFdCookie);  // transport does not steal cookie bits
        int fd = static_cast<int>(object.handle);
        EXPECT((fcntl(fd, F_GETFD) & FD_CLOEXEC) != 0);
        EXPECT(write(fd, "binder", 6) == 6);
        retained_files.push_back(fd);
        retained_files.push_back(dup(fd));
        std::string path = "/proc/self/fd/" + std::to_string(fd);
        retained_files.push_back(open(path.c_str(), O_RDWR));
        REQUIRE(retained_files.back() >= 0 && retained_files[1] >= 0);
        for (int type : {SOCK_STREAM, SOCK_DGRAM, SOCK_SEQPACKET}) {
          for (int receive_flags : {0, MSG_CMSG_CLOEXEC}) {
            const int forwarded = ForwardFile(fd, type, receive_flags);
            EXPECT(pwrite(forwarded, "B", 1, 0) == 1);
            retained_files.push_back(forwarded);
          }
        }
        b.FreeBuffer(tr);
        b.Transaction(BC_REPLY, 0, 0, 0, Payload("fd retained"), {});
      } else if (tr.code == kCodeCheckRevoked) {
        REQUIRE(retained_files.size() == 9);
        for (int fd : retained_files) {
          char byte;
          EXPECT(write(fd, "x", 1) == -1 && errno == EPERM);
          EXPECT(pread(fd, &byte, 1, 0) == -1 && errno == EPERM);
          EXPECT(fsync(fd) == -1 && errno == EPERM);
          EXPECT(close(fd) == 0);
        }
        retained_files.clear();
        b.FreeBuffer(tr);
        b.Transaction(BC_REPLY, 0, 0, 0, Payload("fd revoked"), {});
      } else if (tr.code == kCodeExit) {
        b.FreeBuffer(tr);
        b.Transaction(BC_REPLY, 0, 0, 0, Payload("bye"), {});
        exiting = true;
      } else {
        fprintf(stderr, "server: unexpected code %u\n", tr.code);
        ++failures;
      }
    }
    if (exiting) {
      b.Talk(false);  // send the reply
      break;
    }
  }
  printf("server: %d failure(s)\n", failures);
  fflush(stdout);
  return failures == 0 ? 0 : 1;
}

// --- the client --------------------------------------------------------------------

int Client() {
  role = "client";
  Binder b;
  b.Open();
  b.Put32(BC_INCREFS);
  b.Put32(0);
  b.Put32(BC_ACQUIRE);
  b.Put32(0);

  // hello, with an object of the client's.
  Data hello;
  hello.Object(BINDER_TYPE_BINDER, kClientPtr, kClientCookie);
  std::vector<uint8_t> text = Payload("hello");
  hello.bytes.insert(hello.bytes.end(), text.begin(), text.end());
  b.Transaction(BC_TRANSACTION, 0, kCodeHello, TF_ACCEPT_FDS, hello.bytes, hello.offsets);
  bool got_ping = false, got_acquire = false, got_increfs = false;
  binder_transaction_data reply = {};
  bool replied = false;
  while (!replied) {
    for (const Command& c : b.Talk()) {
      if (c.cmd == BR_INCREFS || c.cmd == BR_ACQUIRE) {
        EXPECT(c.pc.ptr == kClientPtr && c.pc.cookie == kClientCookie);
        (c.cmd == BR_INCREFS ? got_increfs : got_acquire) = true;
      }
      if (b.Refcount(c) || c.cmd == BR_TRANSACTION_COMPLETE) continue;
      if (c.cmd == BR_TRANSACTION) {
        // The nested call, on this thread.
        EXPECT(c.tr.code == kCodePing);
        EXPECT(c.tr.target.ptr == kClientPtr && c.tr.cookie == kClientCookie);
        EXPECT(strcmp(reinterpret_cast<const char*>(c.tr.data.ptr.buffer), "ping") == 0);
        got_ping = true;
        b.FreeBuffer(c.tr);
        b.Transaction(BC_REPLY, 0, 0, 0, Payload("pong"), {});
        continue;
      }
      REQUIRE(c.cmd == BR_REPLY);
      reply = c.tr;
      replied = true;
    }
  }
  EXPECT(got_increfs && got_acquire);
  EXPECT(got_ping);
  EXPECT(reply.offsets_size == 2 * sizeof(binder_size_t));
  flat_binder_object server = ObjectAt(reply, 0);
  flat_binder_object mine = ObjectAt(reply, 1);
  EXPECT(server.hdr.type == BINDER_TYPE_HANDLE && server.handle != 0);
  EXPECT(mine.hdr.type == BINDER_TYPE_BINDER && mine.binder == kClientPtr &&
         mine.cookie == kClientCookie);
  uint32_t handle = server.handle;
  b.Put32(BC_INCREFS);
  b.Put32(handle);
  b.Put32(BC_ACQUIRE);
  b.Put32(handle);
  b.FreeBuffer(reply);
  // A death notification on the server's object.
  b.Put32(BC_REQUEST_DEATH_NOTIFICATION);
  binder_handle_cookie hc = {handle, kDeathCookie};
  b.Write(&hc, sizeof(hc));
  b.Talk(false);

  // Transfer the real OFD metadata through the broker. The receiver keeps
  // distinct dup/proc-fd aliases after releasing the Binder transaction buffer.
  char temporary[] = "gesher-revocable-binder-XXXXXX";
  int writable = mkstemp(temporary);
  REQUIRE(writable >= 0);
  unlink(temporary);
  uint64_t controller = gesher::CreateRevocableFileGroup();
  REQUIRE(controller != 0 && gesher::AttachRevocableFileGroup(controller, writable) == 0);
  Data file_data;
  file_data.File(writable);
  b.Transaction(BC_TRANSACTION, 0, kCodeRevocableFd, 0, file_data.bytes, file_data.offsets);
  bool file_received = false;
  while (!file_received) {
    for (const Command& c : b.Talk()) {
      if (b.Refcount(c) || c.cmd == BR_TRANSACTION_COMPLETE) continue;
      REQUIRE(c.cmd == BR_REPLY);
      EXPECT(strcmp(reinterpret_cast<const char*>(c.tr.data.ptr.buffer), "fd retained") == 0);
      b.FreeBuffer(c.tr);
      file_received = true;
    }
  }
  EXPECT(close(writable) == 0);
  REQUIRE(gesher::RevokeFileGroup(controller) == 0);
  gesher::ReleaseRevocableFileGroup(controller);
  b.Transaction(BC_TRANSACTION, 0, kCodeCheckRevoked, 0, Payload("check"), {});
  file_received = false;
  while (!file_received) {
    for (const Command& c : b.Talk()) {
      if (b.Refcount(c) || c.cmd == BR_TRANSACTION_COMPLETE) continue;
      REQUIRE(c.cmd == BR_REPLY);
      EXPECT(strcmp(reinterpret_cast<const char*>(c.tr.data.ptr.buffer), "fd revoked") == 0);
      b.FreeBuffer(c.tr);
      file_received = true;
    }
  }

  // exit: the server replies and exits.
  b.Transaction(BC_TRANSACTION, 0, kCodeExit, 0, Payload("exit"), {});
  replied = false;
  while (!replied) {
    for (const Command& c : b.Talk()) {
      if (b.Refcount(c) || c.cmd == BR_TRANSACTION_COMPLETE) continue;
      REQUIRE(c.cmd == BR_REPLY);
      EXPECT(strcmp(reinterpret_cast<const char*>(c.tr.data.ptr.buffer), "bye") == 0);
      b.FreeBuffer(c.tr);
      replied = true;
    }
  }

  // BR_DEAD_BINDER, delivered to a looper; the client becomes one.
  b.Put32(BC_ENTER_LOOPER);
  bool dead = false;
  for (int i = 0; i < 100 && !dead; ++i) {
    for (const Command& c : b.Talk()) {
      if (b.Refcount(c)) continue;
      if (c.cmd == BR_DEAD_BINDER) {
        EXPECT(c.cookie == kDeathCookie);
        dead = true;
        b.Put32(BC_DEAD_BINDER_DONE);
        b.Put64(c.cookie);
      }
    }
  }
  EXPECT(dead);

  // A call to the dead object fails, and so does one to handle 0.
  b.Put32(BC_EXIT_LOOPER);
  b.Transaction(BC_TRANSACTION, handle, kCodePing, 0, Payload("ping"), {});
  bool dead_reply = false;
  for (const Command& c : b.Talk()) dead_reply |= c.cmd == BR_DEAD_REPLY;
  EXPECT(dead_reply);
  b.Transaction(BC_TRANSACTION, 0, kCodePing, 0, Payload("ping"), {});
  dead_reply = false;
  for (const Command& c : b.Talk()) dead_reply |= c.cmd == BR_DEAD_REPLY;
  EXPECT(dead_reply);

  b.Put32(BC_CLEAR_DEATH_NOTIFICATION);
  b.Write(&hc, sizeof(hc));
  bool cleared = false;
  for (const Command& c : b.Talk()) cleared |= c.cmd == BR_CLEAR_DEATH_NOTIFICATION_DONE;
  EXPECT(cleared);
  EXPECT(ioctl(b.fd, BINDER_THREAD_EXIT, 0) == 0);
  close(b.fd);
  printf("client: %d failure(s)\n", failures);
  fflush(stdout);
  return failures == 0 ? 0 : 1;
}

// --- the parent ------------------------------------------------------------------

#ifdef _WIN32
using Process = HANDLE;
const Process kNoProcess = nullptr;

Process Spawn(const std::wstring& exe, const std::wstring& args) {
  std::wstring cmdline = L"\"" + exe + L"\" " + args;
  STARTUPINFOW si = {};
  si.cb = sizeof(si);
  PROCESS_INFORMATION pi = {};
  if (!CreateProcessW(exe.c_str(), cmdline.data(), nullptr, nullptr, TRUE, 0, nullptr, nullptr,
                      &si, &pi)) {
    fprintf(stderr, "probe: cannot start %ls (%lu)\n", exe.c_str(), GetLastError());
    return nullptr;
  }
  CloseHandle(pi.hThread);
  return pi.hProcess;
}

unsigned long Wait(Process process, unsigned long ms) {
  if (WaitForSingleObject(process, static_cast<DWORD>(ms)) != WAIT_OBJECT_0) {
    TerminateProcess(process, 99);
    WaitForSingleObject(process, INFINITE);
    return 99;
  }
  DWORD code = 1;
  GetExitCodeProcess(process, &code);
  return code;
}

void StopProcess(Process process) {
  TerminateProcess(process, 0);
  WaitForSingleObject(process, INFINITE);
}
#else
using Process = pid_t;
const Process kNoProcess = -1;

Process Spawn(const std::string& exe, const std::string& args) {
  pid_t pid = fork();
  if (pid < 0) {
    fprintf(stderr, "probe: cannot fork (%s)\n", strerror(errno));
    return kNoProcess;
  }
  if (pid == 0) {
    execl(exe.c_str(), exe.c_str(), args.c_str(), static_cast<char*>(nullptr));
    _exit(127);
  }
  return pid;
}

unsigned long Wait(Process process, unsigned long ms) {
  int status = 0;
  for (unsigned long waited = 0; waited < ms; waited += 10) {
    pid_t done = waitpid(process, &status, WNOHANG);
    if (done == process) {
      return WIFEXITED(status) ? static_cast<unsigned long>(WEXITSTATUS(status)) : 99;
    }
    SleepMs(10);
  }
  kill(process, SIGKILL);
  waitpid(process, &status, 0);
  return 99;
}

void StopProcess(Process process) {
  kill(process, SIGTERM);
  int status = 0;
  waitpid(process, &status, 0);
}
#endif

int Parent() {
#ifdef _WIN32
  wchar_t self[MAX_PATH];
  GetModuleFileNameW(nullptr, self, MAX_PATH);
  std::wstring dir = self;
  dir = dir.substr(0, dir.find_last_of(L"\\/") + 1);
#else
  char self[PATH_MAX];
#ifdef __APPLE__
  uint32_t self_size = sizeof(self);
  REQUIRE(_NSGetExecutablePath(self, &self_size) == 0);
#else
  ssize_t self_len = readlink("/proc/self/exe", self, sizeof(self) - 1);
  REQUIRE(self_len > 0);
  self[self_len] = '\0';
#endif
  std::string dir = self;
  dir = dir.substr(0, dir.find_last_of('/') + 1);
#endif
  char device[64];
  snprintf(device, sizeof(device), "probe-%d", static_cast<int>(CurrentPid()));
#ifdef _WIN32
  std::string env = std::string("GESHER_BINDER=") + device;
  _putenv(env.c_str());  // the C runtime's environment, and the children's
#else
  setenv("GESHER_BINDER", device, 1);
#endif

  // No device until a binderd serves it.
  EXPECT(open("/dev/binder", O_RDWR) == -1 && errno == ENOENT);

#ifdef _WIN32
  Process binderd = Spawn(dir + L"binderd.exe", std::wstring(device, device + strlen(device)));
#else
  Process binderd = Spawn(dir + "binderd", device);
#endif
  REQUIRE(binderd != kNoProcess);
  int fd = -1;
  for (int i = 0; i < 100 && fd < 0; ++i) {
    fd = open("/dev/binder", O_RDWR);
    if (fd < 0) SleepMs(50);
  }
  REQUIRE(fd >= 0);
  close(fd);

#ifdef _WIN32
  Process server = Spawn(self, L"server");
#else
  Process server = Spawn(self, "server");
#endif
  REQUIRE(server != kNoProcess);
  // The client starts once the server is the context manager.
  REQUIRE(WaitReady(30000));
#ifdef _WIN32
  Process client = Spawn(self, L"client");
#else
  Process client = Spawn(self, "client");
#endif
  REQUIRE(client != kNoProcess);
  unsigned long client_code = Wait(client, 60000);
  unsigned long server_code = Wait(server, 10000);
  StopProcess(binderd);
  printf("probe: server exit %lu, client exit %lu\n", server_code, client_code);
  EXPECT(server_code == 0);
  EXPECT(client_code == 0);
  if (failures == 0) {
    printf("binder probe: all passed\n");
  } else {
    printf("binder probe: %d failure(s)\n", failures);
  }
  return failures == 0 ? 0 : 1;
}

}  // namespace

int main(int argc, char** argv) {
  setvbuf(stdout, nullptr, _IONBF, 0);
  if (argc > 1 && strcmp(argv[1], "server") == 0) return Server();
  if (argc > 1 && strcmp(argv[1], "client") == 0) return Client();
  return Parent();
}
