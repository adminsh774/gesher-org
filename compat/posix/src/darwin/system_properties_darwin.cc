// Copyright (C) 2026 The Gesher Authors
// SPDX-License-Identifier: Apache-2.0
// The property area used by Java/libbase, ELF bionic and getprop/setprop,
// on Darwin. Same model as system_properties.cc: one mmap'd area file
// per device boot (GESHER_BINDER) or inherited single-process session,
// persist.* in a persistent file, generation-published snapshots. The
// cross-process mutex is an flock on a lock file beside the area.

#include <gesher/system_properties.h>
#include <gesher/gles_version_property.h>
#include <gesher/device_identity.h>

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "../internal.h"
#include "host_libc.h"

namespace gesher::properties {
namespace {

constexpr uint32_t kCapacity = 4 * 1024 * 1024;
constexpr uint32_t kMagic = 0x47535052;  // GSPR
constexpr uint32_t kVersion = 2;

uint32_t Serial(const std::string& name, const std::string& text, uint32_t previous = 0,
                bool update = false) {
  if (name.rfind("ro.", 0) == 0 && text.size() >= 92) {
    return (static_cast<uint32_t>(sizeof(kLongLegacyError) - 1) << 24) | (1U << 16);
  }
  return (static_cast<uint32_t>(text.size()) << 24) |
         (update ? (previous + 2) & 0x00fffffeU : 0);
}

struct Header {
  uint32_t magic;
  uint32_t version;
  uint32_t generation;
  uint32_t used;
};

// This TU opens host files through host-resolved entry points, so the
// flag values must be Darwin's, not the shadow header's Linux values:
// guest O_CREAT (0100) is Darwin O_ASYNC, and guest O_TRUNC (01000) is
// Darwin O_CREAT. Passing guest constants meant the area and lock files
// were never created (ENOENT) and the persistent file was never
// truncated. Spelled out as in flags_darwin.h.
constexpr int kHostRdonly = 0x0000;
constexpr int kHostWronly = 0x0001;
constexpr int kHostRdwr = 0x0002;
constexpr int kHostCreat = 0x0200;
constexpr int kHostTrunc = 0x0400;

// The area mapping is a plain host file mapping on a raw host fd; it
// must not go through gesher's mmap, which expects guest descriptors.
void* HostMmap(void* addr, size_t len, int prot, int flags, int fd, off_t offset) {
  using MmapFn = void* (*)(void*, size_t, int, int, int, off_t);
  static MmapFn mmap_fn = host::Resolve<MmapFn>("mmap");
  return mmap_fn(addr, len, prot, flags, fd, offset);
}

int HostMunmap(void* addr, size_t len) {
  using MunmapFn = int (*)(void*, size_t);
  static MunmapFn munmap_fn = host::Resolve<MunmapFn>("munmap");
  return munmap_fn(addr, len);
}

// Names the step that made Current() fail, once, on fd 2: a bare
// nullptr from the property area is undiagnosable from a probe summary.
void LogAreaFailure(const char* step) {
  static bool logged = false;
  if (logged) return;
  logged = true;
  using WriteFn = ssize_t (*)(int, const void*, size_t);
  static WriteFn write_fn = host::Resolve<WriteFn>("write");
  char buf[160];
  int n = std::snprintf(buf, sizeof(buf), "gesher: property area unavailable: %s (errno %d)\n",
                        step, errno);
  if (n > 0) (void)write_fn(2, buf, static_cast<size_t>(n));
}

struct Area {
  int file_fd = -1;
  int lock_fd = -1;
  void* view = nullptr;
  uint32_t cached_generation = 0;
  Snapshot values;
  std::string root, persistent;
  ~Area() {
    if (view != nullptr) HostMunmap(view, kCapacity);
    if (file_fd >= 0) host::close()(file_fd);
    if (lock_fd >= 0) host::close()(lock_fd);
  }
};

bool Valid(const std::string& name, const std::string& value);

std::mutex& LocalMutex() {
  static auto* mutex = new std::mutex;
  return *mutex;
}
std::map<std::string, std::unique_ptr<Area>>& Areas() {
  static auto* areas = new std::map<std::string, std::unique_ptr<Area>>;
  return *areas;
}

std::string Environment(const char* name) {
  const char* value = getenv(name);
  return value != nullptr ? value : "";
}
bool EnvironmentEquals(const char* name, std::string_view expected) {
  return Environment(name) == expected;
}

bool Directories(const std::string& path) {
  using MkdirFn = int (*)(const char*, mode_t);
  static MkdirFn mkdir_fn = host::Resolve<MkdirFn>("mkdir");
  for (size_t i = 1; i <= path.size(); ++i) {
    if (i != path.size() && path[i] != '/') continue;
    std::string part = path.substr(0, i);
    if (part.empty()) continue;
    if (mkdir_fn(part.c_str(), 0755) < 0 && errno != EEXIST) return false;
  }
  return true;
}

std::string Key(const std::string& path) {
  uint64_t hash = 14695981039346656037ULL;
  for (char ch : path) {
    if (ch >= 'A' && ch <= 'Z') ch += 'a' - 'A';
    hash = (hash ^ static_cast<unsigned char>(ch)) * 1099511628211ULL;
  }
  char text[24];
  std::snprintf(text, sizeof(text), "%016llx", static_cast<unsigned long long>(hash));
  return text;
}

std::string Session() {
  std::string session = Environment("GESHER_BINDER");
  if (!session.empty()) return "device-" + session;
  session = Environment("GESHER_PROPERTY_SESSION");
  if (session.empty()) {
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    uint64_t ticks = static_cast<uint64_t>(ts.tv_sec) * 1000000000ULL +
                     static_cast<uint64_t>(ts.tv_nsec);
    session = std::to_string(getpid()) + "-" + std::to_string(ticks);
    if (setenv("GESHER_PROPERTY_SESSION", session.c_str(), 1) != 0) return {};
  }
  return "single-" + session;
}

bool InheritRoot(const std::string& session, const std::string& root) {
  if (Environment("GESHER_PROPERTY_ROOT_SESSION") == session &&
      Environment("GESHER_PROPERTY_ROOT") == root) return true;
  return setenv("GESHER_PROPERTY_ROOT", root.c_str(), 1) == 0 &&
         setenv("GESHER_PROPERTY_ROOT_SESSION", session.c_str(), 1) == 0;
}

void Put32(std::string* data, uint32_t value) {
  data->append(reinterpret_cast<const char*>(&value), sizeof(value));
}
bool Take32(const std::string& data, size_t* at, uint32_t* value) {
  if (data.size() - *at < sizeof(*value)) return false;
  std::memcpy(value, data.data() + *at, sizeof(*value));
  *at += sizeof(*value);
  return true;
}
std::string Encode(const Snapshot& values) {
  std::string data;
  Put32(&data, static_cast<uint32_t>(values.size()));
  for (const auto& [name, value] : values) {
    Put32(&data, static_cast<uint32_t>(name.size()));
    Put32(&data, static_cast<uint32_t>(value.text.size()));
    Put32(&data, value.serial);
    data += name;
    data += value.text;
  }
  return data;
}
bool Decode(const std::string& data, Snapshot* values) {
  size_t at = 0;
  uint32_t count;
  if (!Take32(data, &at, &count) || count > kCapacity / 12) return false;
  Snapshot parsed;
  for (uint32_t i = 0; i < count; ++i) {
    uint32_t name_size, value_size, serial;
    if (!Take32(data, &at, &name_size) || !Take32(data, &at, &value_size) ||
        !Take32(data, &at, &serial) || name_size > data.size() - at) return false;
    std::string name = data.substr(at, name_size);
    at += name_size;
    if (value_size > data.size() - at) return false;
    parsed.emplace(std::move(name), Value{data.substr(at, value_size), serial});
    at += value_size;
  }
  if (at != data.size()) return false;
  *values = std::move(parsed);
  return true;
}

bool ReadFile(const std::string& path, std::string* data, bool optional) {
  using OpenFn = int (*)(const char*, int, ...);
  static OpenFn open_fn = host::Resolve<OpenFn>("open");
  using ReadFn = ssize_t (*)(int, void*, size_t);
  static ReadFn read_fn = host::Resolve<ReadFn>("read");
  int fd = open_fn(path.c_str(), kHostRdonly);
  if (fd < 0) return optional && errno == ENOENT;
  struct stat st;
  bool ok = host::fstat()(fd, &st) == 0 && st.st_size >= 0 &&
            static_cast<uint64_t>(st.st_size) <= kCapacity;
  if (ok) {
    data->resize(static_cast<size_t>(st.st_size));
    size_t total = 0;
    while (ok && total < data->size()) {
      ssize_t n = read_fn(fd, data->data() + total, data->size() - total);
      if (n <= 0) ok = false;
      else total += static_cast<size_t>(n);
    }
  }
  host::close()(fd);
  return ok;
}

struct FlockGuard {
  int fd = -1;
  bool held = false;
  explicit FlockGuard(int lock_fd) : fd(lock_fd) {
    using FlockFn = int (*)(int, int);
    static FlockFn flock_fn = host::Resolve<FlockFn>("flock");
    held = fd >= 0 && flock_fn(fd, LOCK_EX) == 0;
  }
  ~FlockGuard() {
    if (held) {
      using FlockFn = int (*)(int, int);
      static FlockFn flock_fn = host::Resolve<FlockFn>("flock");
      flock_fn(fd, LOCK_UN);
    }
  }
};

int OpenLockFile(const std::string& path) {
  using OpenFn = int (*)(const char*, int, ...);
  static OpenFn open_fn = host::Resolve<OpenFn>("open");
  return open_fn(path.c_str(), kHostRdwr | kHostCreat, 0644);
}

bool WritePersistent(const std::string& path, const Snapshot& values) {
  std::string data = Encode(values);
  if (data.size() > kCapacity) return false;
  std::string temp = path + "." + std::to_string(getpid()) + ".tmp";
  using OpenFn = int (*)(const char*, int, ...);
  static OpenFn open_fn = host::Resolve<OpenFn>("open");
  using WriteFn = ssize_t (*)(int, const void*, size_t);
  static WriteFn write_fn = host::Resolve<WriteFn>("write");
  using FsyncFn = int (*)(int);
  static FsyncFn fsync_fn = host::Resolve<FsyncFn>("fsync");
  int fd = open_fn(temp.c_str(), kHostWronly | kHostCreat | kHostTrunc, 0644);
  if (fd < 0) return false;
  size_t total = 0;
  bool ok = true;
  while (ok && total < data.size()) {
    ssize_t n = write_fn(fd, data.data() + total, data.size() - total);
    if (n <= 0) ok = false;
    else total += static_cast<size_t>(n);
  }
  ok = ok && fsync_fn(fd) == 0;
  host::close()(fd);
  if (ok) {
    using RenameFn = int (*)(const char*, const char*);
    static RenameFn rename_fn = host::Resolve<RenameFn>("rename");
    ok = rename_fn(temp.c_str(), path.c_str()) == 0;
  }
  if (!ok) {
    using UnlinkFn = int (*)(const char*);
    static UnlinkFn unlink_fn = host::Resolve<UnlinkFn>("unlink");
    unlink_fn(temp.c_str());
  }
  return ok;
}

bool Persist(const std::string& path, const std::string* name, const Value* value,
             Snapshot* initial) {
  int lock_fd = OpenLockFile(path + ".lock");
  if (lock_fd < 0) return false;
  FlockGuard lock(lock_fd);
  bool ok = lock.held;
  std::string data;
  Snapshot values;
  if (ok) ok = ReadFile(path, &data, true) && (data.empty() || Decode(data, &values));
  if (ok && initial) {
    for (const auto& [key, entry] : values) {
      if (key.rfind("persist.", 0) == 0 && Valid(key, entry.text)) (*initial)[key] = entry;
    }
  }
  if (ok && name) {
    values[*name] = *value;
    ok = WritePersistent(path, values);
  }
  host::close()(lock_fd);
  return ok;
}

std::string Trim(const std::string& text) {
  size_t start = text.find_first_not_of(" \t\r\n");
  if (start == std::string::npos) return {};
  return text.substr(start, text.find_last_not_of(" \t\r\n") - start + 1);
}

Snapshot Initial() {
  Snapshot values;
  for (const auto& pair : {
         std::pair{"ro.build.version.sdk", "36"}, {"ro.build.version.release", "16"},
         {"ro.build.version.codename", "REL"}, {"ro.product.cpu.abi", "arm64-v8a"},
         {"ro.product.cpu.abilist", "arm64-v8a"}, {"ro.product.cpu.abilist64", "arm64-v8a"},
         {"ro.product.brand", "gesher"}, {"ro.hardware", "gesher"}, {"ro.debuggable", "0"}}) {
    values[pair.first] = {pair.second, 1};
  }
  const auto identity = device_identity::Properties(device_identity::Read());
  auto mac_identity = [&] {
    for (const auto& [name, value] : identity) {
      if (Valid(name, value)) values[name] = {value, 1};
    }
  };
  mac_identity();
  std::string root = Environment("ANDROID_ROOT");
  if (root.empty()) return values;
  std::string data;
  if (!ReadFile(root + "/build.prop", &data, true)) return values;
  size_t at = 0;
  while (at < data.size()) {
    size_t end = data.find('\n', at);
    std::string line = Trim(data.substr(at, end == std::string::npos ? std::string::npos : end - at));
    at = end == std::string::npos ? data.size() : end + 1;
    if (line.empty() || line[0] == '#') continue;
    size_t equal = line.find('=');
    if (equal == std::string::npos || equal == 0) continue;
    std::string key = Trim(line.substr(0, equal));
    bool optional = !key.empty() && key.back() == '?';
    if (optional) key = Trim(key.substr(0, key.size() - 1));
    std::string value = Trim(line.substr(equal + 1));
    if (!ServedBuildProperty(key, value)) continue;
    if (Valid(key, value) && (!optional || !values.count(key))) values[key] = {std::move(value), 1};
  }
  mac_identity();
  return values;
}

bool Refresh(Area* area) {
  const auto* header = static_cast<Header*>(area->view);
  if (header->magic != kMagic || header->version != kVersion ||
      header->used > kCapacity - sizeof(Header)) return false;
  uint32_t generation = __atomic_load_n(&header->generation, __ATOMIC_ACQUIRE);
  if (generation == area->cached_generation) return true;
  std::string data(static_cast<const char*>(area->view) + sizeof(Header), header->used);
  if (!Decode(data, &area->values)) return false;
  area->cached_generation = generation;
  return true;
}

bool Publish(Area* area, Snapshot values) {
  std::string data = Encode(values);
  if (data.size() > kCapacity - sizeof(Header)) return false;
  auto* header = static_cast<Header*>(area->view);
  uint32_t generation = __atomic_load_n(&header->generation, __ATOMIC_RELAXED) + 1;
  if (!generation) generation = 1;
  std::memcpy(static_cast<char*>(area->view) + sizeof(Header), data.data(), data.size());
  header->magic = kMagic;
  header->version = kVersion;
  header->used = static_cast<uint32_t>(data.size());
  __atomic_store_n(&header->generation, generation, __ATOMIC_RELEASE);
  area->values = std::move(values);
  area->cached_generation = generation;
  return true;
}

void RemoveOldAreas(const std::string& directory, const std::string& current) {
  using OpendirFn = DIR* (*)(const char*);
  static OpendirFn opendir_fn = host::Resolve<OpendirFn>("opendir");
  using ReaddirFn = struct dirent* (*)(DIR*);
  static ReaddirFn readdir_fn = host::Resolve<ReaddirFn>("readdir");
  using ClosedirFn = int (*)(DIR*);
  static ClosedirFn closedir_fn = host::Resolve<ClosedirFn>("closedir");
  using UnlinkFn = int (*)(const char*);
  static UnlinkFn unlink_fn = host::Resolve<UnlinkFn>("unlink");
  DIR* dir = opendir_fn(directory.c_str());
  if (dir == nullptr) return;
  while (struct dirent* entry = readdir_fn(dir)) {
    std::string name = entry->d_name;
    if (name.size() != 21 || name.substr(16) != ".area") continue;
    bool generated = true;
    for (size_t i = 0; i < 16; ++i) {
      if (!((name[i] >= '0' && name[i] <= '9') || (name[i] >= 'a' && name[i] <= 'f'))) generated = false;
    }
    std::string path = directory + "/" + name;
    if (generated && path != current) unlink_fn(path.c_str());
  }
  closedir_fn(dir);
}

Area* Current() {  // LocalMutex is held by every caller.
  static const std::string* last_session = nullptr;
  static Area* last_area = nullptr;
  if (last_session) {
    std::string_view session(*last_session);
    bool same = session.starts_with("device-")
        ? EnvironmentEquals("GESHER_BINDER", session.substr(7))
        : EnvironmentEquals("GESHER_BINDER", {}) &&
          EnvironmentEquals("GESHER_PROPERTY_SESSION", session.substr(7));
    if (same && EnvironmentEquals("GESHER_PROPERTY_ROOT_SESSION", session) &&
        EnvironmentEquals("GESHER_PROPERTY_ROOT", last_area->root)) return last_area;
  }
  std::string session = Session();
  if (session.empty()) return nullptr;
  auto& cached = Areas();
  auto existing = cached.find(session);
  if (existing != cached.end()) {
    Area* area = existing->second.get();
    if (!InheritRoot(session, area->root)) return nullptr;
    last_session = &existing->first;
    last_area = area;
    return area;
  }
  std::string data = Environment("GESHER_PROPERTY_ROOT_SESSION") == session
                         ? Environment("GESHER_PROPERTY_ROOT") : std::string{};
  if (data.empty()) data = Environment("ANDROID_DATA");
  if (data.empty()) {
    std::string home = Environment("HOME");
    if (!home.empty()) data = home + "/Library/Application Support/Gesher/data";
    if (data.empty()) {
      std::string tmp = Environment("TMPDIR");
      if (!tmp.empty()) data = tmp + "/Gesher/data";
    }
    if (data.empty()) return nullptr;
  }
  std::string dir = data + "/system/gesher-properties";
  std::string path = dir + "/" + Key(session) + ".area";
  if (!Directories(dir) || !Directories(data + "/property")) return LogAreaFailure("directories"), nullptr;
  auto area = std::make_unique<Area>();
  area->root = data;
  area->persistent = data + "/property/persistent_properties";
  area->lock_fd = OpenLockFile(path + ".lock");
  if (area->lock_fd < 0) return LogAreaFailure("lock file open"), nullptr;
  FlockGuard lock(area->lock_fd);
  if (!lock.held) return LogAreaFailure("lock flock"), nullptr;
  using OpenFn = int (*)(const char*, int, ...);
  static OpenFn open_fn = host::Resolve<OpenFn>("open");
  area->file_fd = open_fn(path.c_str(), kHostRdwr | kHostCreat, 0644);
  if (area->file_fd < 0) return LogAreaFailure("area file open"), nullptr;
  using FtruncateFn = int (*)(int, off_t);
  static FtruncateFn ftruncate_fn = host::Resolve<FtruncateFn>("ftruncate");
  struct stat st;
  if (host::fstat()(area->file_fd, &st) < 0) return LogAreaFailure("area fstat"), nullptr;
  if (st.st_size < static_cast<off_t>(kCapacity) &&
      ftruncate_fn(area->file_fd, kCapacity) < 0) return LogAreaFailure("area ftruncate"), nullptr;
  area->view = HostMmap(nullptr, kCapacity, PROT_READ | PROT_WRITE, MAP_SHARED, area->file_fd, 0);
  if (area->view == MAP_FAILED) {
    area->view = nullptr;
    return LogAreaFailure("area mmap"), nullptr;
  }
  auto* header = static_cast<Header*>(area->view);
  if (!header->magic) {
    Snapshot initial = Initial();
    if (!Persist(area->persistent, nullptr, nullptr, &initial)) return nullptr;
    for (auto& [name, value] : initial) value.serial = Serial(name, value.text);
    if (!Publish(area.get(), std::move(initial))) return nullptr;
  }
  if (!Refresh(area.get()) || !InheritRoot(session, data)) return nullptr;
  Area* result = area.get();
  auto inserted = cached.emplace(session, std::move(area));
  last_session = &inserted.first->first;
  last_area = result;
  RemoveOldAreas(dir, path);
  return result;
}

bool Utf8(const std::string& value) {
  for (size_t at = 0; at < value.size();) {
    unsigned char lead = static_cast<unsigned char>(value[at++]);
    if (lead < 0x80) continue;
    unsigned trailing;
    uint32_t code, minimum;
    if (lead >= 0xc2 && lead <= 0xdf) { trailing = 1; code = lead & 0x1f; minimum = 0x80; }
    else if (lead >= 0xe0 && lead <= 0xef) { trailing = 2; code = lead & 0x0f; minimum = 0x800; }
    else if (lead >= 0xf0 && lead <= 0xf4) { trailing = 3; code = lead & 7; minimum = 0x10000; }
    else return false;
    if (trailing > value.size() - at) return false;
    while (trailing--) {
      unsigned char next = static_cast<unsigned char>(value[at++]);
      if ((next & 0xc0) != 0x80) return false;
      code = (code << 6) | (next & 0x3f);
    }
    if (code < minimum || code > 0x10ffff || (code >= 0xd800 && code <= 0xdfff)) return false;
  }
  return true;
}

bool Valid(const std::string& name, const std::string& value) {
  if (name.empty() || name.size() > 255 || name.front() == '.' || name.back() == '.' ||
      name.find("..") != std::string::npos || value.find('\0') != std::string::npos || !Utf8(value)) return false;
  for (unsigned char c : name) {
    if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
          c == '.' || c == '_' || c == '-' || c == '@' || c == ':')) return false;
  }
  return value.size() < (name.rfind("ro.", 0) == 0 ? 65536U : 92U);
}

Area* Refreshed() {
  Area* area = Current();
  if (!area) return nullptr;
  const auto* header = static_cast<const Header*>(area->view);
  if (__atomic_load_n(&header->generation, __ATOMIC_ACQUIRE) != area->cached_generation) {
    FlockGuard lock(area->lock_fd);
    if (!lock.held || !Refresh(area)) return nullptr;
  }
  return area;
}

bool AppAbiOverride(const std::string& name, std::string* value) {
  if (name.rfind("ro.product.cpu.abi", 0) != 0) return false;
  if (!EnvironmentEquals("GESHER_APP_ABI", "arm64-v8a")) return false;
  static constexpr std::pair<const char*, const char*> kArm64AbiProps[] = {
      {"ro.product.cpu.abi", "arm64-v8a"},
      {"ro.product.cpu.abilist", "arm64-v8a"},
      {"ro.product.cpu.abilist64", "arm64-v8a"},
      {"ro.product.cpu.abilist32", ""},
  };
  for (const auto& [key, override_value] : kArm64AbiProps) {
    if (name == key) {
      if (value) *value = override_value;
      return true;
    }
  }
  return false;
}

}  // namespace

bool Initialize() {
  std::lock_guard lock(LocalMutex());
  return Current() != nullptr;
}

Revision CurrentRevision() {
  std::lock_guard local(LocalMutex());
  Area* area = Current();
  if (!area) return {};
  const auto* header = static_cast<const Header*>(area->view);
  return {area, __atomic_load_n(&header->generation, __ATOMIC_ACQUIRE)};
}

void GetAll(const std::string* names, std::string* values, size_t count, Revision* revision) {
  std::lock_guard local(LocalMutex());
  Area* area = Refreshed();
  if (revision) *revision = area ? Revision{area, area->cached_generation} : Revision{};
  for (size_t i = 0; i < count; ++i) {
    std::string override_text;
    if (area && AppAbiOverride(names[i], &override_text)) {
      values[i] = std::move(override_text);
      continue;
    }
    auto found = area ? area->values.find(names[i]) : Snapshot::iterator{};
    values[i] = area && found != area->values.end() ? found->second.text : std::string();
  }
}

bool Get(const std::string& name, std::string* value, uint32_t* serial) {
  std::lock_guard local(LocalMutex());
  Area* area = Refreshed();
  if (!area) return false;
  std::string override_text;
  if (AppAbiOverride(name, &override_text)) {
    if (serial) *serial = Serial(name, override_text);
    if (value) *value = std::move(override_text);
    return true;
  }
  auto found = area->values.find(name);
  if (found == area->values.end()) return false;
  if (value) *value = found->second.text;
  if (serial) *serial = found->second.serial;
  return true;
}

bool Set(const std::string& name, const std::string& value) {
  if (!Valid(name, value)) return false;
  std::lock_guard local(LocalMutex());
  Area* area = Current();
  if (!area) return false;
  FlockGuard lock(area->lock_fd);
  if (!lock.held || !Refresh(area)) return false;
  auto found = area->values.find(name);
  if (name.rfind("ro.", 0) == 0 && found != area->values.end()) return false;
  Value next{value, Serial(name, value, found == area->values.end() ? 0 : found->second.serial,
                           found != area->values.end())};
  Snapshot values = area->values;
  values[name] = next;
  if (Encode(values).size() > kCapacity - sizeof(Header)) return false;
  if (name.rfind("persist.", 0) == 0 && !Persist(area->persistent, &name, &next, nullptr)) return false;
  return Publish(area, std::move(values));
}

Snapshot List() {
  std::lock_guard local(LocalMutex());
  Area* area = Current();
  if (!area) return {};
  FlockGuard lock(area->lock_fd);
  if (!lock.held || !Refresh(area)) return {};
  Snapshot values = area->values;
  if (EnvironmentEquals("GESHER_APP_ABI", "arm64-v8a")) {
    for (const char* key : {"ro.product.cpu.abi", "ro.product.cpu.abilist",
                            "ro.product.cpu.abilist64", "ro.product.cpu.abilist32"}) {
      std::string text;
      if (AppAbiOverride(key, &text)) {
        uint32_t s = Serial(key, text);
        values[key] = {std::move(text), s};
      }
    }
  }
  return values;
}

uint32_t AreaSerial() {
  std::lock_guard local(LocalMutex());
  Area* area = Current();
  if (!area) return 0;
  FlockGuard lock(area->lock_fd);
  return lock.held && Refresh(area) ? area->cached_generation : 0;
}

bool Wait(const std::string* name, uint32_t old_serial, uint32_t* new_serial,
          const WaitTimeout* timeout) {
  using Clock = std::chrono::steady_clock;
  if (timeout && (timeout->seconds < 0 || timeout->nanoseconds < 0 || timeout->nanoseconds >= 1000000000)) {
    return false;
  }
  auto deadline = Clock::time_point::max();
  if (timeout) {
    auto now = Clock::now();
    auto maximum = std::chrono::duration_cast<std::chrono::nanoseconds>(deadline - now).count();
    int64_t requested = maximum;
    if (timeout->seconds <= (maximum - timeout->nanoseconds) / 1000000000) {
      requested = timeout->seconds * 1000000000 + timeout->nanoseconds;
    }
    deadline = now + std::chrono::nanoseconds(requested);
  }
  Area* area;
  {
    std::lock_guard local(LocalMutex());
    area = Current();
  }
  if (!area) return false;
  for (;;) {
    {
      std::lock_guard local(LocalMutex());
      FlockGuard lock(area->lock_fd);
      if (!lock.held || !Refresh(area)) return false;
      uint32_t current = area->cached_generation;
      if (name) {
        std::string override_text;
        if (AppAbiOverride(*name, &override_text)) {
          current = Serial(*name, override_text);
        } else {
          auto found = area->values.find(*name);
          if (found == area->values.end()) return false;
          current = found->second.serial;
        }
      }
      if (current != old_serial) {
        if (new_serial) *new_serial = current;
        return true;
      }
    }
    auto now = Clock::now();
    if (now >= deadline) return false;
    auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();
    struct timespec pause{0, static_cast<long>(std::min<int64_t>(10, std::max<int64_t>(1, remaining))) * 1000000L};
    nanosleep(&pause, nullptr);
  }
}

void PropertiesForkLock() { LocalMutex().lock(); }
void PropertiesForkUnlock() { LocalMutex().unlock(); }

}  // namespace gesher::properties
