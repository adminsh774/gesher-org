// libbinder across processes on Windows: servicemanager (compat/binder) and
// two processes over binderd, through libbinder's own ProcessState,
// IPCThreadState, BpBinder and Parcel. Run in CI on Windows.
//
//   libbinder_probe            starts binderd and servicemanager (next to
//                              this program) on a device of its own, then a
//                              service process, and is the client
//   libbinder_probe service    the service side
//
// The service registers "gesher.probe" with servicemanager. The client finds
// it there, calls it with a Parcel holding a Binder of its own; the service
// calls that Binder back (a nested call into the waiting client) and replies
// with the client's Binder and itself, which must come back as the client's
// very object and the same proxy. The client lists the services, links to
// the service's death, and tells it to exit: binderDied must follow on the
// client's binder thread, and the proxy must then be dead.
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#if defined(_WIN32)
#include <windows.h>
#else
#include <signal.h>
#include <sys/wait.h>

#include <pthread.h>
#if defined(__APPLE__)
#include <mach-o/dyld.h>
#endif
#endif

#include <chrono>
#include <condition_variable>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <android/os/IServiceManager.h>
#include <binder/Binder.h>
#include <binder/IPCThreadState.h>
#include <binder/Parcel.h>
#include <binder/ProcessState.h>
#include <utils/String16.h>
#include <utils/String8.h>

using android::BBinder;
using android::IBinder;
using android::interface_cast;
using android::IPCThreadState;
using android::Parcel;
using android::ProcessState;
using android::sp;
using android::status_t;
using android::String16;
using android::String8;
using android::wp;

namespace {

// Used by the probe services above their definitions below.
void SleepMs(int ms);
uint64_t CurrentThreadId();

int failures = 0;

#define EXPECT(cond)                                                        \
  do {                                                                      \
    if (!(cond)) {                                                          \
      fprintf(stderr, "FAILED %s (line %d)\n", #cond, __LINE__);            \
      ++failures;                                                           \
    }                                                                       \
  } while (0)

constexpr uint32_t kPing = IBinder::FIRST_CALL_TRANSACTION;
constexpr uint32_t kExit = IBinder::FIRST_CALL_TRANSACTION + 1;
constexpr uint32_t kCallback = IBinder::FIRST_CALL_TRANSACTION + 2;
const char kServiceName[] = "gesher.probe";

sp<android::os::IServiceManager> ServiceManager() {
  sp<IBinder> context = ProcessState::self()->getContextObject(nullptr);
  if (context == nullptr) return nullptr;
  return interface_cast<android::os::IServiceManager>(context);
}

class ProbeService : public BBinder {
 protected:
  status_t onTransact(uint32_t code, const Parcel& data, Parcel* reply, uint32_t flags) override {
    switch (code) {
      case kPing: {
        sp<IBinder> callback = data.readStrongBinder();
        String16 text = data.readString16();
        if (callback == nullptr || text != String16("hello")) return android::BAD_VALUE;
        // Back into the client, which waits for this call's reply.
        Parcel d, r;
        d.writeString16(String16("from the service"));
        status_t s = callback->transact(kCallback, d, &r);
        if (s != android::OK) return s;
        reply->writeString16(r.readString16());
        reply->writeStrongBinder(callback);
        reply->writeStrongBinder(sp<IBinder>::fromExisting(this));
        reply->writeInt32(static_cast<int32_t>(IPCThreadState::self()->getCallingPid()));
        return android::OK;
      }
      case kExit:
        reply->writeInt32(0);
        std::thread([] {
          SleepMs(200);
          _exit(0);
        }).detach();
        return android::OK;
      default:
        return BBinder::onTransact(code, data, reply, flags);
    }
  }
};

int Service() {
  sp<android::os::IServiceManager> sm = ServiceManager();
  if (sm == nullptr) {
    fprintf(stderr, "service: no context object\n");
    return 1;
  }
  sp<ProbeService> service = sp<ProbeService>::make();
  android::binder::Status st =
      sm->addService(kServiceName, service, false,
                     android::os::IServiceManager::DUMP_FLAG_PRIORITY_DEFAULT);
  if (!st.isOk()) {
    fprintf(stderr, "service: addService failed: %s\n", st.toString8().c_str());
    return 1;
  }
  fprintf(stderr, "service: registered\n");
  ProcessState::self()->startThreadPool();
  IPCThreadState::self()->joinThreadPool();
  return 0;
}

class Callback : public BBinder {
 protected:
  status_t onTransact(uint32_t code, const Parcel& data, Parcel* reply, uint32_t flags) override {
    if (code != kCallback) return BBinder::onTransact(code, data, reply, flags);
    called_on = CurrentThreadId();
    String16 text("callback got: ");
    text.append(data.readString16());
    reply->writeString16(text);
    return android::OK;
  }

 public:
  uint64_t called_on = 0;
};

struct Recipient : IBinder::DeathRecipient {
  std::mutex mutex;
  std::condition_variable cv;
  bool died = false;
  void binderDied(const wp<IBinder>&) override {
    std::lock_guard<std::mutex> lock(mutex);
    died = true;
    cv.notify_all();
  }
};

void SleepMs(int ms) {
#if defined(_WIN32)
  Sleep(static_cast<DWORD>(ms));
#else
  usleep(static_cast<useconds_t>(ms) * 1000);
#endif
}

uint64_t CurrentThreadId() {
#if defined(_WIN32)
  return GetCurrentThreadId();
#else
  uint64_t id = 0;
  pthread_threadid_np(pthread_self(), &id);
  return id;
#endif
}

#if defined(_WIN32)
using Process = HANDLE;
constexpr Process kNoProcess = nullptr;

Process Spawn(const std::wstring& exe, const std::wstring& args) {
  std::wstring cmdline = L"\"" + exe + L"\" " + args;
  STARTUPINFOW si = {};
  si.cb = sizeof(si);
  PROCESS_INFORMATION pi = {};
  if (!CreateProcessW(exe.c_str(), cmdline.data(), nullptr, nullptr, TRUE, 0, nullptr, nullptr,
                      &si, &pi)) {
    fprintf(stderr, "cannot start %ls (%lu)\n", exe.c_str(), GetLastError());
    return nullptr;
  }
  CloseHandle(pi.hThread);
  return pi.hProcess;
}

void StopProcess(Process process) {
  TerminateProcess(process, 0);
  WaitForSingleObject(process, 5000);
  CloseHandle(process);
}

std::wstring SelfPath() {
  wchar_t self[MAX_PATH];
  GetModuleFileNameW(nullptr, self, MAX_PATH);
  return self;
}

std::wstring Sibling(const std::wstring& self, const wchar_t* name) {
  return self.substr(0, self.find_last_of(L"\\/") + 1) + name;
}
#else
using Process = pid_t;
constexpr Process kNoProcess = -1;

Process Spawn(const std::string& exe, const std::string& arg) {
  pid_t pid = fork();
  if (pid < 0) {
    fprintf(stderr, "cannot start %s\n", exe.c_str());
    return kNoProcess;
  }
  if (pid == 0) {
    if (arg.empty()) {
      execl(exe.c_str(), exe.c_str(), static_cast<char*>(nullptr));
    } else {
      execl(exe.c_str(), exe.c_str(), arg.c_str(), static_cast<char*>(nullptr));
    }
    _exit(127);
  }
  return pid;
}

void StopProcess(Process process) {
  kill(process, SIGTERM);
  int status = 0;
  waitpid(process, &status, 0);
}

std::string SelfPath() {
  char self[4096];
#if defined(__APPLE__)
  uint32_t size = sizeof(self);
  if (_NSGetExecutablePath(self, &size) != 0) return {};
#else
  ssize_t n = readlink("/proc/self/exe", self, sizeof(self) - 1);
  if (n < 0) return {};
  self[n] = 0;
#endif
  return self;
}

std::string Sibling(const std::string& self, const char* name) {
  return self.substr(0, self.find_last_of('/') + 1) + name;
}
#endif

int Client() {
  auto self = SelfPath();
  char device[64];
  snprintf(device, sizeof(device), "libbinder-probe-%d", static_cast<int>(getpid()));
  setenv("GESHER_BINDER", device, 1);

#if defined(_WIN32)
  std::wstring wdevice(device, device + strlen(device));
  Process binderd = Spawn(Sibling(self, L"binderd.exe"), wdevice);
#else
  Process binderd = Spawn(Sibling(self, "binderd"), device);
#endif
  // The device appears once binderd serves it.
  for (int i = 0; i < 100; ++i) {
    int fd = open("/dev/binder", O_RDWR);
    if (fd >= 0) {
      close(fd);
      break;
    }
    SleepMs(50);
  }
#if defined(_WIN32)
  Process servicemanager = Spawn(Sibling(self, L"servicemanager.exe"), L"");
#else
  Process servicemanager = Spawn(Sibling(self, "servicemanager"), "");
#endif
  Process service = kNoProcess;
  auto cleanup = [&] {
    for (Process h : {service, servicemanager, binderd}) {
      if (h != kNoProcess) StopProcess(h);
    }
  };
  if (binderd == kNoProcess || servicemanager == kNoProcess) {
    cleanup();
    return 1;
  }

  // Handle 0 answers once servicemanager is the context manager.
  sp<IBinder> context = ProcessState::self()->getContextObject(nullptr);
  bool up = false;
  for (int i = 0; i < 200 && !up; ++i) {
    up = context != nullptr && context->pingBinder() == android::OK;
    if (!up) {
      SleepMs(50);
      context = ProcessState::self()->getContextObject(nullptr);
    }
  }
  EXPECT(up);
  if (!up) {
    cleanup();
    return 1;
  }
  // Incoming calls (binderDied) need a binder thread.
  ProcessState::self()->startThreadPool();

#if defined(_WIN32)
  service = Spawn(self, L"service");
#else
  service = Spawn(self, "service");
#endif
  sp<android::os::IServiceManager> sm = interface_cast<android::os::IServiceManager>(context);
  sp<IBinder> remote;
  for (int i = 0; i < 200 && remote == nullptr; ++i) {
    android::os::Service s;
    if (sm->checkService2(kServiceName, &s).isOk() &&
        s.getTag() == android::os::Service::Tag::serviceWithMetadata) {
      remote = s.get<android::os::Service::Tag::serviceWithMetadata>().service;
    }
    if (remote == nullptr) SleepMs(50);
  }
  EXPECT(remote != nullptr);
  if (remote == nullptr) {
    cleanup();
    return 1;
  }
  EXPECT(remote->remoteBinder() != nullptr);  // a proxy, in another process

  sp<Callback> callback = sp<Callback>::make();
  Parcel data, reply;
  data.writeStrongBinder(callback);
  data.writeString16(String16("hello"));
  status_t s = remote->transact(kPing, data, &reply);
  EXPECT(s == android::OK);
  if (s == android::OK) {
    EXPECT(String8(reply.readString16()) == "callback got: from the service");
    sp<IBinder> back = reply.readStrongBinder();
    sp<IBinder> service_self = reply.readStrongBinder();
    int32_t calling_pid = reply.readInt32();
    EXPECT(back.get() == callback.get());  // the client's own object
    EXPECT(service_self.get() == remote.get());  // the same proxy
    EXPECT(calling_pid == static_cast<int32_t>(getpid()));
    EXPECT(callback->called_on == CurrentThreadId());  // the nested call
  }

  std::vector<std::string> names;
  EXPECT(sm->listServices(android::os::IServiceManager::DUMP_FLAG_PRIORITY_ALL, &names).isOk());
  bool listed = false, manager = false;
  for (const std::string& n : names) {
    listed |= n == kServiceName;
    manager |= n == "manager";
  }
  EXPECT(listed && manager);

  sp<Recipient> recipient = sp<Recipient>::make();
  EXPECT(remote->linkToDeath(recipient) == android::OK);
  Parcel exit_data, exit_reply;
  EXPECT(remote->transact(kExit, exit_data, &exit_reply) == android::OK);
  {
    std::unique_lock<std::mutex> lock(recipient->mutex);
    recipient->cv.wait_for(lock, std::chrono::seconds(20), [&] { return recipient->died; });
    EXPECT(recipient->died);
  }
  EXPECT(remote->pingBinder() == android::DEAD_OBJECT);
  EXPECT(!remote->isBinderAlive());

  cleanup();
  if (failures == 0) {
    printf("libbinder probe: all passed\n");
  } else {
    printf("libbinder probe: %d failure(s)\n", failures);
  }
  return failures == 0 ? 0 : 1;
}

}  // namespace

int main(int argc, char** argv) {
  setvbuf(stdout, nullptr, _IONBF, 0);
  if (argc > 1 && strcmp(argv[1], "service") == 0) return Service();
  return Client();
}
