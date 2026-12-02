// Copyright (C) 2026 The Gesher Authors
// SPDX-License-Identifier: Apache-2.0
// gesher-base: structured Android log records on Darwin. The wire
// format, priority filtering, and credential redaction match
// logging.cc exactly (timestamps stay Windows FILETIME so tools read
// both platforms' logs); the file layer is open + flock per operation
// instead of a named mutex + CreateFile.
#include <gesher/logging.h>
#include <gesher/system_properties.h>

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>
#include <limits>
#include <memory>
#include <mutex>
#include <string>

#include "../internal.h"
#include "host_libc.h"

namespace gesher::logging {
namespace {
constexpr int64_t kLimit = 16 * 1024 * 1024;
constexpr uint32_t kMagic = 0x474c4f47;
struct Header {
  uint32_t magic, size;
  uint64_t timestamp;
  uint32_t pid, tid;
  int32_t priority, buffer;
  uint32_t tag_size, text_size;
};
static_assert(sizeof(Header) == 40);

uint64_t FileTimeNow() {
  struct timespec ts;
  clock_gettime(CLOCK_REALTIME, &ts);
  uint64_t unix_100ns = static_cast<uint64_t>(ts.tv_sec) * 10000000ULL +
                        static_cast<uint64_t>(ts.tv_nsec) / 100;
  return unix_100ns + 116444736000000000ULL;
}

struct Destination {
  std::string path;
};

// Deliberately leaked: logging continues through static destruction.
struct Cache {
  std::mutex mutex;
  std::string variable;
  std::shared_ptr<Destination> destination;
};
Cache& Cached() {
  static Cache* cache = new Cache;
  return *cache;
}

bool AbsolutePath(const std::string& path) {
  return !path.empty() && path[0] == '/';
}

std::shared_ptr<Destination> CurrentDestination(std::string* error) {
  const char* env = getenv("GESHER_LOG_FILE");
  if (env == nullptr || env[0] == '\0') {
    if (error) *error = "GESHER_LOG_FILE is unset or invalid";
    return {};
  }
  std::string variable = env;
  Cache& cache = Cached();
  {
    std::lock_guard<std::mutex> lock(cache.mutex);
    if (cache.destination && cache.variable == variable && AbsolutePath(variable)) {
      return cache.destination;
    }
  }
  std::string path = variable;
  if (!AbsolutePath(path)) {
    char cwd[PATH_MAX];
    if (getcwd(cwd, sizeof(cwd)) == nullptr) {
      if (error) *error = "invalid log path";
      return {};
    }
    path = std::string(cwd) + "/" + path;
  }
  {
    std::lock_guard<std::mutex> lock(cache.mutex);
    if (cache.destination && cache.destination->path == path) {
      cache.variable = variable;
      return cache.destination;
    }
  }
  auto destination = std::make_shared<Destination>();
  destination->path = path;
  std::lock_guard<std::mutex> lock(cache.mutex);
  cache.destination = destination;
  cache.variable = variable;
  return destination;
}

// One operation: open, flock exclusively, work, close. The flock is the
// cross-process mutex; holding it across the size check and append
// keeps records serialized like the Win32 named mutex does.
struct LockedFile {
  int fd = -1;
  ~LockedFile() {
    if (fd >= 0) host::close()(fd);
  }
};

bool OpenLocked(const Destination& destination, LockedFile* file, std::string* error) {
  using OpenFn = int (*)(const char*, int, ...);
  static OpenFn open_fn = host::Resolve<OpenFn>("open");
  using FlockFn = int (*)(int, int);
  static FlockFn flock_fn = host::Resolve<FlockFn>("flock");
  file->fd = open_fn(destination.path.c_str(), O_RDWR | O_CREAT, 0644);
  if (file->fd < 0) {
    if (error) *error = "cannot open the structured log (errno " + std::to_string(errno) + ")";
    return false;
  }
  if (flock_fn(file->fd, LOCK_EX) < 0) {
    if (error) *error = "cannot lock the log";
    host::close()(file->fd);
    file->fd = -1;
    return false;
  }
  return true;
}

bool Resize(int fd, int64_t length) {
  using FtruncateFn = int (*)(int, off_t);
  static FtruncateFn ftruncate_fn = host::Resolve<FtruncateFn>("ftruncate");
  return ftruncate_fn(fd, static_cast<off_t>(length)) == 0;
}
bool Truncate(int fd) { return Resize(fd, 0); }

int PropertyPriority(const std::string& persistent, const std::string& transient) {
  const std::string& value = persistent.empty() ? transient : persistent;
  if (value.empty()) return -1;
  if (strcasecmp(value.c_str(), "false") == 0) return 8;
  return Priority(value.front());
}

constexpr size_t kPrioritySlots = 64, kCachedTagLength = 247;
struct PriorityEntry {
  properties::Revision revision;
  size_t length = 0;
  int priority = -1;
  std::array<char, kCachedTagLength> tag{};
};
struct PriorityCache {
  std::mutex mutex;
  std::array<PriorityEntry, kPrioritySlots> entries;
};
PriorityCache& Priorities() {
  static auto* cache = new PriorityCache;
  return *cache;
}

int TagPriority(const char* tag, size_t length) {
  if (!tag) length = 0;
  properties::Revision revision = properties::CurrentRevision();
  bool cacheable = revision.area && length <= kCachedTagLength;
  size_t slot = 0;
  if (cacheable) {
    uint64_t hash = 14695981039346656037ULL;
    for (size_t i = 0; i < length; ++i) hash = (hash ^ static_cast<unsigned char>(tag[i])) * 1099511628211ULL;
    slot = hash % kPrioritySlots;
    PriorityCache& cache = Priorities();
    std::lock_guard<std::mutex> lock(cache.mutex);
    const PriorityEntry& entry = cache.entries[slot];
    bool hit = entry.revision == revision && entry.length == length &&
               (!length || std::memcmp(entry.tag.data(), tag, length) == 0);
    if (hit) return entry.priority;
  }
  std::string names[4] = {"persist.log.tag", "log.tag"}, values[4];
  size_t count = 2;
  if (length) {
    std::string name(tag, length);
    names[2] = "persist.log.tag." + name;
    names[3] = "log.tag." + name;
    count = 4;
  }
  properties::GetAll(names, values, count, &revision);
  int property = count == 4 ? PropertyPriority(values[2], values[3]) : -1;
  if (property < 0) property = PropertyPriority(values[0], values[1]);
  if (cacheable && revision.area) {
    PriorityCache& cache = Priorities();
    std::lock_guard<std::mutex> lock(cache.mutex);
    PriorityEntry& entry = cache.entries[slot];
    entry.revision = revision;
    entry.length = length;
    entry.priority = property;
    if (length) std::memcpy(entry.tag.data(), tag, length);
  }
  return property;
}
// Credential redaction (docs/logging.md). One pass over the message, without
// a regex engine: prefixed token formats are tested where their first letter
// occurs, credential-named keys only at '=' and ':' separators.
constexpr char kRedacted[] = "<redacted>";
constexpr size_t kRedactedSize = sizeof(kRedacted) - 1;
bool Alphanumeric(unsigned char c) {
  return (c >= '0' && c <= '9') || ((c | 0x20) >= 'a' && (c | 0x20) <= 'z');
}
// Base64/base64url/URL-safe token characters.
bool TokenChar(unsigned char c) {
  return Alphanumeric(c) || c == '-' || c == '.' || c == '_' || c == '~' || c == '+' || c == '/' || c == '=';
}
bool KeyChar(unsigned char c) { return Alphanumeric(c) || c == '_' || c == '-'; }
bool Blank(char c) { return c == ' ' || c == '\t'; }
// Where an unquoted key=value value ends (query strings, toString() fields, headers).
bool ValueEnd(char c) {
  return Blank(c) || c == '\r' || c == '\n' || c == ',' || c == ';' || c == '&' || c == ')' ||
         c == '}' || c == ']' || c == '"' || c == '\'';
}
// Whether |size| bytes at |text| equal the lower-case ASCII |word|, ignoring case.
bool SameWord(const char* text, size_t size, const char* word) {
  size_t length = std::strlen(word);
  if (size != length) return false;
  for (size_t i = 0; i < length; ++i) {
    unsigned char c = static_cast<unsigned char>(text[i]);
    if ((c >= 'A' && c <= 'Z' ? c | 0x20 : c) != static_cast<unsigned char>(word[i])) return false;
  }
  return true;
}
bool EndsWithWord(const char* text, size_t size, const char* word) {
  size_t length = std::strlen(word);
  return size >= length && SameWord(text + size - length, length, word);
}
bool CredentialKey(const char* key, size_t size) {
  if (!size) return false;
  for (const char* suffix : {"token", "secret", "password", "passwd", "cookie"}) {
    if (EndsWithWord(key, size, suffix)) return true;
  }
  for (const char* name : {"authorization", "auth", "apikey", "api_key"}) {
    if (SameWord(key, size, name)) return true;
  }
  return false;
}
// Header-style values ("Bearer x", "a=1; b=2") run to the end of the line.
bool LineValue(const char* key, size_t size) {
  return SameWord(key, size, "authorization") || EndsWithWord(key, size, "cookie");
}
// The secret bytes [*begin, *end) a credential starting at |at| holds, if any.
bool Secret(const char* s, size_t n, size_t at, size_t* begin, size_t* end) {
  unsigned char c = static_cast<unsigned char>(s[at]);
  bool boundary = at == 0 || !Alphanumeric(static_cast<unsigned char>(s[at - 1]));
  // Google OAuth access tokens, Android master tokens, OAuth exchange codes and
  // refresh tokens. "1//" is common in other text, so it needs a token's length.
  static constexpr struct { const char* prefix; size_t length, minimum; bool boundary; } kPrefixes[] = {
      {"ya29.", 5, 1, false}, {"aas_et/", 7, 1, false}, {"oauth2_4/", 9, 1, false}, {"1//", 3, 20, true}};
  for (const auto& token : kPrefixes) {
    if (c != static_cast<unsigned char>(token.prefix[0]) || (token.boundary && !boundary) ||
        n - at < token.length || std::memcmp(s + at, token.prefix, token.length) != 0) {
      continue;
    }
    size_t j = at + token.length;
    while (j < n && TokenChar(static_cast<unsigned char>(s[j]))) ++j;
    if (j - (at + token.length) >= token.minimum) {
      *begin = at + token.length;
      *end = j;
      return true;
    }
  }
  if ((c | 0x20) == 'b' && boundary && n - at > 7 && SameWord(s + at, 6, "bearer") && Blank(s[at + 6])) {
    size_t v = at + 6;
    while (v < n && Blank(s[v])) ++v;
    size_t j = v;
    while (j < n && TokenChar(static_cast<unsigned char>(s[j]))) ++j;
    if (j > v) {
      *begin = v;
      *end = j;
      return true;
    }
  }
  if (c != '=' && c != ':') return false;
  // key=value, key: value, "key": "value", key='value', and the JSON forms
  // inside an escaped JSON string (\"key\":\"value\").
  size_t k = at;
  while (k > 0 && Blank(s[k - 1])) --k;
  bool quoted_key = k > 0 && (s[k - 1] == '"' || s[k - 1] == '\'');
  if (quoted_key) {
    --k;
    if (k > 0 && s[k - 1] == '\\') --k;
  }
  size_t key_end = k;
  while (k > 0 && key_end - k < 64 && KeyChar(static_cast<unsigned char>(s[k - 1]))) --k;
  if (!CredentialKey(s + k, key_end - k)) return false;
  // "auth: ..." is a common message prefix; auth=... and "auth": "..." hold a value.
  if (c == ':' && !quoted_key && SameWord(s + k, key_end - k, "auth")) return false;
  size_t v = at + 1;
  while (v < n && Blank(s[v])) ++v;
  size_t j = v;
  bool nested = v + 1 < n && s[v] == '\\' && (s[v + 1] == '"' || s[v + 1] == '\'');
  if (nested || (v < n && (s[v] == '"' || s[v] == '\''))) {
    // A quoted value ends at its closing quote, not at an escaped one. In an
    // escaped string each \x is one character of the quoted text.
    v += nested;
    char quote = s[v];
    j = ++v;
    bool escape = false;
    while (j < n) {
      size_t unit = nested && s[j] == '\\' && j + 1 < n ? 2 : 1;
      char c = s[j + unit - 1];
      if (c == '\n' || c == '\r' || (!escape && c == quote)) break;
      escape = !escape && c == '\\';
      j += unit;
    }
  } else if (LineValue(s + k, key_end - k)) {
    while (j < n && s[j] != '\n' && s[j] != '\r') ++j;
    while (j > v && Blank(s[j - 1])) --j;
  } else {
    while (j < n && !ValueEnd(s[j])) ++j;
  }
  // Already redacted (an earlier sink, or a scrubbed file): unchanged.
  if (j == v || (j - v == kRedactedSize && std::memcmp(s + v, kRedacted, kRedactedSize) == 0)) return false;
  // A state, not a credential (setCookie: true, hasToken=false, password=null).
  for (const char* word : {"true", "false", "null"}) {
    if (SameWord(s + v, j - v, word)) return false;
  }
  *begin = v;
  *end = j;
  return true;
}
}  // namespace

int Priority(char letter) {
  if (letter >= 'a' && letter <= 'z') letter -= 'a' - 'A';
  switch (letter) {
    case 'V': return 2; case 'D': return 3; case 'I': return 4;
    case 'W': return 5; case 'E': return 6; case 'F': case 'A': return 7;
    case 'S': return 8; default: return -1;
  }
}
char PriorityLetter(int priority) {
  constexpr char letters[] = "??VDIWEFS";
  return priority >= 0 && priority <= 8 ? letters[priority] : '?';
}
bool RedactCredentials(const char* text, size_t size, std::string* out) {
  if (!text) return false;
  size_t copied = 0;
  bool changed = false;
  for (size_t at = 0; at < size;) {
    size_t begin, end;
    char c = text[at];
    bool start = c == 'y' || c == 'a' || c == 'o' || c == '1' || c == 'b' || c == 'B' || c == '=' || c == ':';
    if (!start || !Secret(text, size, at, &begin, &end)) {
      ++at;
      continue;
    }
    changed = true;
    out->append(text + copied, begin - copied);
    out->append(kRedacted, kRedactedSize);
    copied = at = end;
  }
  if (changed) out->append(text + copied, size - copied);
  return changed;
}
bool IsLoggable(int priority, const char* tag, size_t length, int fallback, int minimum) {
  int property = TagPriority(tag, length);
  constexpr int kAndroidLogDefault = 1;
  int threshold = property >= 0 ? property : minimum != kAndroidLogDefault ? minimum : fallback;
  if (property >= 0 && minimum != kAndroidLogDefault) threshold = std::min(property, minimum);
  return priority >= threshold;
}
void Record(int buffer, int priority, const char* tag, const char* text) {
  auto destination = CurrentDestination(nullptr);
  if (!destination) return;
  size_t tag_size = tag ? strnlen(tag, 4096) : 0, text_size = text ? strnlen(text, 4096) : 0;
  std::string redacted;
  if (RedactCredentials(text, text_size, &redacted)) {
    text = redacted.data();
    text_size = std::min<size_t>(redacted.size(), 4096);
  }
  Header header{kMagic, static_cast<uint32_t>(sizeof(Header) + tag_size + text_size), 0,
                static_cast<uint32_t>(getpid()), static_cast<uint32_t>(LinuxTid()), priority, buffer,
                static_cast<uint32_t>(tag_size), static_cast<uint32_t>(text_size)};
  std::array<char, sizeof(Header) + 2 * 4096> data;
  if (tag_size) std::memcpy(data.data() + sizeof(header), tag, tag_size);
  if (text_size) std::memcpy(data.data() + sizeof(header) + tag_size, text, text_size);
  LockedFile file;
  if (!OpenLocked(*destination, &file, nullptr)) return;
  struct stat st;
  if (host::fstat()(file.fd, &st) < 0 || st.st_size < 0) return;
  int64_t size = st.st_size;
  if (size > kLimit - static_cast<int64_t>(header.size)) {
    if (!Truncate(file.fd)) return;
    size = 0;
  }
  header.timestamp = FileTimeNow();
  std::memcpy(data.data(), &header, sizeof(header));
  using PwriteFn = ssize_t (*)(int, const void*, size_t, off_t);
  static PwriteFn pwrite_fn = host::Resolve<PwriteFn>("pwrite");
  ssize_t written = pwrite_fn(file.fd, data.data(), header.size, static_cast<off_t>(size));
  if (written != static_cast<ssize_t>(header.size)) {
    Resize(file.fd, size);
  }
}
bool Read(std::vector<Entry>* entries, std::string* error) {
  auto destination = CurrentDestination(error);
  if (!destination) return false;
  LockedFile file;
  if (!OpenLocked(*destination, &file, error)) return false;
  struct stat st;
  if (host::fstat()(file.fd, &st) < 0 || st.st_size > kLimit || st.st_size < 0) {
    if (error) *error = "invalid log size";
    return false;
  }
  std::string bytes(static_cast<size_t>(st.st_size), 0);
  using PreadFn = ssize_t (*)(int, void*, size_t, off_t);
  static PreadFn pread_fn = host::Resolve<PreadFn>("pread");
  size_t read_total = 0;
  while (read_total < bytes.size()) {
    ssize_t n = pread_fn(file.fd, bytes.data() + read_total, bytes.size() - read_total,
                         static_cast<off_t>(read_total));
    if (n <= 0) {
      if (error) *error = "cannot read the log";
      return false;
    }
    read_total += static_cast<size_t>(n);
  }
  entries->clear();
  for (size_t at = 0; at < bytes.size();) {
    Header header{};
    if (bytes.size() - at < sizeof(header)) { if (error) *error = "incomplete log header"; return false; }
    std::memcpy(&header, bytes.data() + at, sizeof(header));
    if (header.magic != kMagic || header.tag_size > 4096 || header.text_size > 4096 ||
        header.size != sizeof(header) + header.tag_size + header.text_size || header.size > bytes.size() - at) {
      if (error) *error = "invalid log record";
      return false;
    }
    Entry entry{header.timestamp, header.pid, header.tid, header.priority, header.buffer, {}, {}};
    entry.tag.assign(bytes.data() + at + sizeof(header), header.tag_size);
    entry.text.assign(bytes.data() + at + sizeof(header) + header.tag_size, header.text_size);
    entries->push_back(std::move(entry));
    at += header.size;
  }
  return true;
}
bool Clear(std::string* error) {
  auto destination = CurrentDestination(error);
  if (!destination) return false;
  LockedFile file;
  if (!OpenLocked(*destination, &file, error)) return false;
  if (!Truncate(file.fd)) { if (error) *error = "cannot clear the log"; return false; }
  return true;
}
std::string Format(const Entry& entry, const std::string& format) {
  char prefix[160];
  char priority = PriorityLetter(entry.priority);
  std::string tag = entry.tag;
  if (tag.size() < 8) tag.append(8 - tag.size(), ' ');
  char pid[32];
  std::snprintf(pid, sizeof(pid), "%5u", entry.pid);
  uint64_t unix_100ns = entry.timestamp >= 116444736000000000ULL
                            ? entry.timestamp - 116444736000000000ULL
                            : 0;
  time_t seconds = static_cast<time_t>(unix_100ns / 10000000ULL);
  unsigned millis = static_cast<unsigned>((unix_100ns % 10000000ULL) / 10000);
  struct tm local{};
  localtime_r(&seconds, &local);
  char stamp[64];
  std::snprintf(stamp, sizeof(stamp), "%02d-%02d %02d:%02d:%02d.%03u", local.tm_mon + 1,
                local.tm_mday, local.tm_hour, local.tm_min, local.tm_sec, millis);
  std::string result;
  if (format == "long") {
    std::snprintf(prefix, sizeof(prefix), "[ %s %5u:%5u %c/", stamp, entry.pid, entry.tid, priority);
    return std::string(prefix) + tag + " ]\n" + entry.text + "\n\n";
  }
  size_t at = 0;
  do {
    size_t end = entry.text.find('\n', at);
    std::string line = entry.text.substr(at, end == std::string::npos ? std::string::npos : end - at);
    if (format == "raw") result += line + '\n';
    else if (format == "tag") result += std::string(1, priority) + '/' + tag + ": " + line + '\n';
    else {
      if (format == "process") std::snprintf(prefix, sizeof(prefix), "%c(%5u) ", priority, entry.pid);
      else if (format == "thread") std::snprintf(prefix, sizeof(prefix), "%c(%5u:%5u) ", priority, entry.pid, entry.tid);
      else if (format == "threadtime") std::snprintf(prefix, sizeof(prefix), "%s %5u %5u %c ", stamp, entry.pid, entry.tid, priority);
      else if (format == "time") std::snprintf(prefix, sizeof(prefix), "%s %c/", stamp, priority);
      else if (format == "epoch") std::snprintf(prefix, sizeof(prefix), "%.3f %5u %5u %c ",
          static_cast<double>(unix_100ns) / 10000000.0, entry.pid, entry.tid, priority);
      else std::snprintf(prefix, sizeof(prefix), "%c/", priority);
      result += prefix;
      if (format == "brief" || format == "time") result += tag + '(' + pid + "): ";
      else if (format == "threadtime" || format == "epoch") result += tag + ": ";
      result += line;
      if (format == "process") result += "  (" + entry.tag + ')';
      result += '\n';
    }
    if (end == std::string::npos || end + 1 == entry.text.size()) break;
    at = end + 1;
  } while (at <= entry.text.size());
  return result;
}

void LoggingForkLock() {
  Cached().mutex.lock();
  Priorities().mutex.lock();
}
void LoggingForkUnlock() {
  Priorities().mutex.unlock();
  Cached().mutex.unlock();
}
}  // namespace gesher::logging
