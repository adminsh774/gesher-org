// gesher-base: external storage policy enforcement on Darwin (scoped
// storage, READ_MEDIA_*, READ/WRITE_EXTERNAL_STORAGE, and
// MANAGE_EXTERNAL_STORAGE). The policy model, file formats, and
// decision rules match storage_policy.cc; host paths are POSIX paths,
// canonicalization resolves symlinks with realpath, and PC volumes are
// the home directory ("USER") plus volumes under /Volumes named in the
// PC storage config.

#include "../storage_policy.h"

#include <ctype.h>
#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

#include "host_libc.h"

extern char** environ;

namespace gesher {
namespace {

enum class StorageMode {
  kScoped,
  kMediaRo,
  kLegacyRo,
  kLegacyRw,
  kManager,
};

struct PolicyCache {
  std::mutex mu;
  bool valid = false;
  std::string policy_path;
  std::string app_pkg;
  int64_t mtime_sec = 0;
  int64_t mtime_nsec = 0;
  int64_t size = 0;
  StorageMode mode = StorageMode::kScoped;
  int media_mask = 0;
};

PolicyCache& GetPolicyCache() {
  static PolicyCache* cache = new PolicyCache();
  return *cache;
}

struct PcStorageConfig {
  bool enabled = false;
  std::vector<std::string> volumes;
};

struct PcStorageConfigCache {
  std::mutex mu;
  bool valid = false;
  std::string config_path;
  int64_t mtime_sec = 0;
  int64_t mtime_nsec = 0;
  int64_t size = 0;
  PcStorageConfig config;
};

PcStorageConfigCache& GetPcStorageConfigCache() {
  static PcStorageConfigCache* cache = new PcStorageConfigCache();
  return *cache;
}

bool EqualsIgnoreCase(std::string_view a, std::string_view b) {
  if (a.size() != b.size()) return false;
  for (size_t i = 0; i < a.size(); ++i) {
    if (tolower(static_cast<unsigned char>(a[i])) != tolower(static_cast<unsigned char>(b[i]))) {
      return false;
    }
  }
  return true;
}

bool StartsWithIgnoreCase(std::string_view s, std::string_view prefix) {
  return s.size() >= prefix.size() && EqualsIgnoreCase(s.substr(0, prefix.size()), prefix);
}

bool IsPathUnder(std::string_view path, std::string_view root) {
  if (root.empty()) return false;
  if (root.back() == '/') return StartsWithIgnoreCase(path, root);
  return EqualsIgnoreCase(path, root) ||
         (path.size() > root.size() && path[root.size()] == '/' &&
          EqualsIgnoreCase(path.substr(0, root.size()), root));
}

std::string LexicalCanonicalize(std::string p) {
  if (p.empty() || p[0] != '/') {
    char cwd[PATH_MAX];
    if (getcwd(cwd, sizeof(cwd)) != nullptr) {
      p = std::string(cwd) + "/" + p;
    } else {
      return {};
    }
  }
  std::vector<std::string_view> parts;
  std::string_view view(p);
  size_t pos = 0;
  while (pos < view.size()) {
    size_t next = view.find('/', pos);
    std::string_view part =
        next == std::string_view::npos ? view.substr(pos) : view.substr(pos, next - pos);
    pos = next == std::string_view::npos ? view.size() : next + 1;
    if (part.empty() || part == ".") continue;
    if (part == "..") {
      if (!parts.empty()) parts.pop_back();
      continue;
    }
    parts.push_back(part);
  }
  std::string out = "/";
  for (size_t i = 0; i < parts.size(); ++i) {
    if (i > 0) out.push_back('/');
    out.append(parts[i]);
  }
  return out;
}

std::string CanonicalizeHostPath(std::string_view input) {
  if (input.empty()) return {};
  std::string lex = LexicalCanonicalize(std::string(input));
  if (lex.empty()) return {};
  // Resolve the longest existing ancestor with realpath to defeat symlinks.
  using RealpathFn = char* (*)(const char*, char*);
  static RealpathFn realpath_fn = host::Resolve<RealpathFn>("realpath");
  std::string cur = lex;
  std::vector<std::string> tail;
  for (;;) {
    char resolved[PATH_MAX];
    if (realpath_fn(cur.c_str(), resolved) != nullptr) {
      std::string out = resolved;
      for (auto it = tail.rbegin(); it != tail.rend(); ++it) {
        if (out.back() != '/') out.push_back('/');
        out.append(*it);
      }
      return LexicalCanonicalize(std::move(out));
    }
    size_t slash = cur.find_last_of('/');
    if (slash == std::string::npos || slash == 0) break;
    tail.push_back(cur.substr(slash + 1));
    cur.resize(slash);
  }
  return lex;
}

struct ProcessIdentity {
  std::string package;
  std::string uid;
  std::string data_root;
  std::string media_root;
  std::string data_root_canonical;
  std::string user_profile;
  std::vector<std::string> runtime_roots;
};

}  // namespace

extern "C" ProcessIdentity* gesher_storage_policy_owner_v1() {
  // The launcher calls this before entering guest code. Never consult mutable
  // process environment again to decide an application's authorization.
  static ProcessIdentity* identity = [] {
    auto* value = new ProcessIdentity();
    const char* package = getenv("GESHER_APP_PACKAGE");
    if (package) value->package = package;
    const char* uid = getenv("GESHER_UID");
    if (uid) value->uid = uid;
    const char* data = getenv("ANDROID_DATA");
    if (data) value->data_root = data;
    if (!value->data_root.empty()) {
      value->media_root = CanonicalizeHostPath(value->data_root + "/media/0");
    }
    value->data_root_canonical = CanonicalizeHostPath(value->data_root);
    const char* home = getenv("HOME");
    value->user_profile = CanonicalizeHostPath(home != nullptr ? home : "");
    std::vector<std::string> roots;
    for (const char* name : {"ANDROID_ROOT", "ANDROID_ART_ROOT", "ANDROID_I18N_ROOT",
                             "ANDROID_TZDATA_ROOT", "GESHER_LOGS"}) {
      const char* root = getenv(name);
      if (root) roots.push_back(root);
    }
    if (!value->data_root.empty()) roots.push_back(value->data_root + "/../logs");
    char exe[PATH_MAX];
    uint32_t exe_size = sizeof(exe);
    using NsGetExecutablePathFn = int (*)(char*, uint32_t*);
    static NsGetExecutablePathFn ns_exe =
        host::Resolve<NsGetExecutablePathFn>("_NSGetExecutablePath");
    if (ns_exe != nullptr && ns_exe(exe, &exe_size) == 0) {
      std::string dir(exe);
      size_t slash = dir.find_last_of('/');
      if (slash != std::string::npos) roots.push_back(dir.substr(0, slash));
    }
    for (const std::string& root : roots) {
      std::string canonical = CanonicalizeHostPath(root);
      if (canonical.size() <= 1 ||
          (!value->user_profile.empty() && IsPathUnder(value->user_profile, canonical))) {
        continue;
      }
      value->runtime_roots.push_back(std::move(canonical));
    }
    return value;
  }();
  return identity;
}

namespace {

const ProcessIdentity& Identity() {
  using Resolve = ProcessIdentity* (*)();
  static const auto resolve = [] {
    auto shared = reinterpret_cast<Resolve>(dlsym(RTLD_DEFAULT, "gesher_storage_policy_owner_v1"));
    return shared ? shared : gesher_storage_policy_owner_v1;
  }();
  return *resolve();
}

bool ParsePolicyContent(std::string_view content, std::string_view expected_pkg,
                        std::string_view expected_uid, StorageMode* out_mode, int* out_media_mask) {
  std::string_view version;
  std::string_view pkg;
  std::string_view uid;
  std::string_view mode_str;
  int media_mask = 0;
  bool has_media_mask = false;

  size_t pos = 0;
  while (pos < content.size()) {
    size_t nl = content.find('\n', pos);
    std::string_view line =
        nl == std::string_view::npos ? content.substr(pos) : content.substr(pos, nl - pos);
    pos = nl == std::string_view::npos ? content.size() : nl + 1;
    if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
    if (line.empty() || line[0] == '#') continue;
    size_t eq = line.find('=');
    if (eq == std::string_view::npos) continue;
    std::string_view key = line.substr(0, eq);
    std::string_view val = line.substr(eq + 1);
    if (key == "v") {
      version = val;
    } else if (key == "pkg") {
      pkg = val;
    } else if (key == "uid") {
      uid = val;
    } else if (key == "mode") {
      mode_str = val;
    } else if (key == "media_mask") {
      if (has_media_mask) return false;
      has_media_mask = true;
      std::string tmp(val);
      char* end = nullptr;
      long parsed = strtol(tmp.c_str(), &end, 10);
      if (end != tmp.c_str() && *end == '\0' && parsed >= 0 && parsed <= 7) {
        media_mask = static_cast<int>(parsed);
      } else return false;
    }
  }

  if (version != "1" || pkg != expected_pkg || expected_uid.empty() || uid != expected_uid ||
      !has_media_mask)
    return false;

  StorageMode mode;
  if (mode_str == "MANAGER") {
    mode = StorageMode::kManager;
  } else if (mode_str == "LEGACY_RW") {
    mode = StorageMode::kLegacyRw;
  } else if (mode_str == "LEGACY_RO") {
    mode = StorageMode::kLegacyRo;
  } else if (mode_str == "MEDIA_RO") {
    mode = StorageMode::kMediaRo;
  } else if (mode_str == "SCOPED") {
    mode = StorageMode::kScoped;
  } else {
    return false;
  }

  *out_mode = mode;
  *out_media_mask = media_mask;
  return true;
}

struct SmallFile {
  bool ok = false;
  bool recent_write = false;
  int64_t mtime_sec = 0;
  int64_t mtime_nsec = 0;
  int64_t size = 0;
  std::string content;
};

SmallFile ReadSmallFile(const std::string& path) {
  SmallFile result;
  using OpenFn = int (*)(const char*, int, ...);
  static OpenFn open_fn = host::Resolve<OpenFn>("open");
  using ReadFn = ssize_t (*)(int, void*, size_t);
  static ReadFn read_fn = host::Resolve<ReadFn>("read");
  int fd = open_fn(path.c_str(), O_RDONLY);
  if (fd < 0) return result;
  struct stat st;
  if (host::fstat()(fd, &st) < 0 || S_ISDIR(st.st_mode)) {
    host::close()(fd);
    return result;
  }
  result.mtime_sec = st.st_mtimespec.tv_sec;
  result.mtime_nsec = st.st_mtimespec.tv_nsec;
  result.size = st.st_size;
  struct timespec now;
  clock_gettime(CLOCK_REALTIME, &now);
  int64_t age_ns = (static_cast<int64_t>(now.tv_sec) - result.mtime_sec) * 1000000000LL +
                   (now.tv_nsec - result.mtime_nsec);
  result.recent_write = age_ns >= 0 && age_ns < 2000000000LL;
  if (st.st_size >= 0 && st.st_size <= 65536) {
    result.content.resize(static_cast<size_t>(st.st_size));
    size_t total = 0;
    bool complete = true;
    while (total < result.content.size()) {
      ssize_t n = read_fn(fd, result.content.data() + total, result.content.size() - total);
      if (n <= 0) {
        complete = false;
        break;
      }
      total += static_cast<size_t>(n);
    }
    result.ok = complete;
  }
  host::close()(fd);
  return result;
}

void LoadPolicy(const std::string& policy_path, std::string_view app_pkg, std::string_view app_uid,
                StorageMode* out_mode, int* out_media_mask) {
  PolicyCache& cache = GetPolicyCache();
  std::lock_guard<std::mutex> lock(cache.mu);
  SmallFile file = ReadSmallFile(policy_path);
  if (!file.ok && file.size == 0 && file.mtime_sec == 0) {
    cache.valid = false;
    *out_mode = StorageMode::kScoped;
    *out_media_mask = 0;
    return;
  }
  if (!file.recent_write && cache.valid && cache.policy_path == policy_path &&
      cache.app_pkg == app_pkg && cache.mtime_sec == file.mtime_sec &&
      cache.mtime_nsec == file.mtime_nsec && cache.size == file.size) {
    *out_mode = cache.mode;
    *out_media_mask = cache.media_mask;
    return;
  }
  StorageMode mode = StorageMode::kScoped;
  int media_mask = 0;
  if (!file.ok || !ParsePolicyContent(file.content, app_pkg, app_uid, &mode, &media_mask)) {
    mode = StorageMode::kScoped;
    media_mask = 0;
  }
  cache.valid = !file.recent_write && file.ok;
  cache.policy_path = policy_path;
  cache.app_pkg = std::string(app_pkg);
  cache.mtime_sec = file.mtime_sec;
  cache.mtime_nsec = file.mtime_nsec;
  cache.size = file.size;
  cache.mode = mode;
  cache.media_mask = media_mask;
  *out_mode = mode;
  *out_media_mask = media_mask;
}

std::string_view TrimAscii(std::string_view s) {
  while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) s.remove_prefix(1);
  while (!s.empty() && (s.back() == ' ' || s.back() == '\t')) s.remove_suffix(1);
  return s;
}

PcStorageConfig ParsePcStorageConfig(std::string_view content) {
  PcStorageConfig cfg;
  size_t pos = 0;
  while (pos < content.size()) {
    size_t nl = content.find('\n', pos);
    std::string_view line =
        nl == std::string_view::npos ? content.substr(pos) : content.substr(pos, nl - pos);
    pos = nl == std::string_view::npos ? content.size() : nl + 1;
    if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
    line = TrimAscii(line);
    if (line.empty() || line[0] == '#') continue;
    size_t eq = line.find('=');
    if (eq == std::string_view::npos) continue;
    std::string_view key = TrimAscii(line.substr(0, eq));
    std::string_view val = TrimAscii(line.substr(eq + 1));
    if (key == "pc_storage_enabled") {
      cfg.enabled = EqualsIgnoreCase(val, "true");
    } else if (key == "pc_volumes") {
      size_t dpos = 0;
      while (dpos < val.size()) {
        size_t comma = val.find(',', dpos);
        std::string_view tok = TrimAscii(
            comma == std::string_view::npos ? val.substr(dpos) : val.substr(dpos, comma - dpos));
        dpos = comma == std::string_view::npos ? val.size() : comma + 1;
        if (!tok.empty() && tok != "." && tok != ".." && tok.find('/') == std::string_view::npos) {
          cfg.volumes.emplace_back(tok);
        }
      }
    }
  }
  return cfg;
}

PcStorageConfig LoadPcStorageConfig(const std::string& config_path) {
  PcStorageConfigCache& cache = GetPcStorageConfigCache();
  std::lock_guard<std::mutex> lock(cache.mu);
  SmallFile file = ReadSmallFile(config_path);
  if (!file.ok && file.size == 0 && file.mtime_sec == 0) {
    cache.valid = false;
    return {};
  }
  if (!file.recent_write && cache.valid && cache.config_path == config_path &&
      cache.mtime_sec == file.mtime_sec && cache.mtime_nsec == file.mtime_nsec &&
      cache.size == file.size) {
    return cache.config;
  }
  PcStorageConfig cfg;
  if (file.ok) cfg = ParsePcStorageConfig(file.content);
  cache.valid = !file.recent_write && file.ok;
  cache.config_path = config_path;
  cache.mtime_sec = file.mtime_sec;
  cache.mtime_nsec = file.mtime_nsec;
  cache.size = file.size;
  cache.config = cfg;
  return cfg;
}

bool MatchesNameList(std::string_view name, const char* const* list, size_t count) {
  for (size_t i = 0; i < count; ++i) {
    if (EqualsIgnoreCase(name, list[i])) return true;
  }
  return false;
}

bool IsAllowedMediaFile(const std::string& canon_path, int media_mask, AccessKind kind) {
  struct stat st;
  bool exists = host::stat()(canon_path.c_str(), &st) == 0;
  if (exists && S_ISDIR(st.st_mode)) return true;
  if (media_mask == 0) return false;

  size_t slash = canon_path.find_last_of('/');
  std::string_view name =
      slash == std::string::npos ? std::string_view(canon_path)
                                 : std::string_view(canon_path).substr(slash + 1);
  size_t dot = name.find_last_of('.');
  if (dot == std::string_view::npos || dot + 1 >= name.size()) {
    // Missing path without an extension: let stat/opendir surface ENOENT instead of EACCES.
    return !exists && errno == ENOENT && kind == AccessKind::kStat;
  }
  std::string_view ext = name.substr(dot);

  static constexpr const char* kImages[] = {
      ".jpg", ".jpeg", ".png", ".gif", ".webp", ".bmp", ".heic", ".heif", ".dng", ".avif",
  };
  static constexpr const char* kVideo[] = {
      ".mp4", ".m4v", ".mkv", ".webm", ".3gp", ".avi", ".mov", ".ts",
  };
  static constexpr const char* kAudio[] = {
      ".mp3", ".m4a", ".aac", ".ogg", ".oga", ".opus", ".wav", ".flac", ".mid", ".midi",
  };

  if ((media_mask & 1) != 0 && MatchesNameList(ext, kImages, sizeof(kImages) / sizeof(kImages[0]))) {
    return true;
  }
  if ((media_mask & 2) != 0 && MatchesNameList(ext, kVideo, sizeof(kVideo) / sizeof(kVideo[0]))) {
    return true;
  }
  if ((media_mask & 4) != 0 && MatchesNameList(ext, kAudio, sizeof(kAudio) / sizeof(kAudio[0]))) {
    return true;
  }
  return false;
}

bool AllowSharedStorage(const std::string& canon_path, bool is_root_or_android_dir,
                        StorageMode mode, int media_mask, AccessKind kind) {
  if (kind == AccessKind::kWrite) {
    return mode == StorageMode::kManager || mode == StorageMode::kLegacyRw;
  }
  switch (mode) {
    case StorageMode::kManager:
    case StorageMode::kLegacyRw:
    case StorageMode::kLegacyRo:
      return true;
    case StorageMode::kMediaRo:
      return is_root_or_android_dir || IsAllowedMediaFile(canon_path, media_mask, kind);
    case StorageMode::kScoped:
      return kind == AccessKind::kStat && is_root_or_android_dir;
  }
  return false;
}

bool CheckSharedStoragePolicy(const ProcessIdentity& identity, const std::string& canon_path,
                              bool is_root_or_android_dir, AccessKind kind) {
  std::string policy_path = identity.data_root + "/system/storage-policy/" + identity.package;
  StorageMode mode = StorageMode::kScoped;
  int media_mask = 0;
  LoadPolicy(policy_path, identity.package, identity.uid, &mode, &media_mask);

  if (!AllowSharedStorage(canon_path, is_root_or_android_dir, mode, media_mask, kind)) {
    errno = EACCES;
    return false;
  }
  return true;
}

bool CheckCanonicalPath(const ProcessIdentity& identity, const std::string& canon_path,
                        AccessKind kind) {
  const std::string& media_root = identity.media_root;
  if (media_root.empty() || canon_path.empty()) {
    errno = EACCES;
    return false;
  }

  std::string_view rel;
  if (EqualsIgnoreCase(canon_path, media_root)) {
    rel = "";
  } else if (canon_path.size() > media_root.size() && canon_path[media_root.size()] == '/' &&
             EqualsIgnoreCase(std::string_view(canon_path).substr(0, media_root.size()),
                              media_root)) {
    rel = std::string_view(canon_path).substr(media_root.size() + 1);
  } else {
    return true;  // Outside $ANDROID_DATA/media/0.
  }

  std::vector<std::string_view> comps;
  size_t pos = 0;
  while (pos < rel.size()) {
    size_t next = rel.find('/', pos);
    std::string_view part =
        next == std::string_view::npos ? rel.substr(pos) : rel.substr(pos, next - pos);
    pos = next == std::string_view::npos ? rel.size() : next + 1;
    if (!part.empty()) comps.push_back(part);
  }

  bool is_root_or_android_dir = comps.empty();
  if (!comps.empty() && EqualsIgnoreCase(comps[0], "Android")) {
    if (comps.size() == 1) {
      is_root_or_android_dir = true;
    } else if (EqualsIgnoreCase(comps[1], "data") || EqualsIgnoreCase(comps[1], "obb")) {
      if (comps.size() == 2) {
        if (kind == AccessKind::kStat) return true;
        errno = EACCES;
        return false;
      }
      if (EqualsIgnoreCase(comps[2], identity.package)) return true;
      errno = EACCES;
      return false;
    } else if (EqualsIgnoreCase(comps[1], "media")) {
      if (comps.size() >= 3 && EqualsIgnoreCase(comps[2], identity.package)) return true;
    }
  }

  return CheckSharedStoragePolicy(identity, canon_path, is_root_or_android_dir, kind);
}

bool IsBlockedUserProfileEntry(std::string_view entry) {
  static constexpr const char* kBlockedUserEntries[] = {
      "Library", ".ssh", ".gnupg", ".aws", ".kube", ".azure",
      ".android", ".docker", ".config", ".git-credentials", ".netrc", ".Trash",
  };
  return MatchesNameList(entry, kBlockedUserEntries,
                         sizeof(kBlockedUserEntries) / sizeof(kBlockedUserEntries[0]));
}

bool VolumeOf(const std::string& canon_path, std::string* volume_root) {
  // The boot volume is "/" (and /Volumes/<boot> resolves to it through
  // realpath); other volumes live under /Volumes/<name>.
  if (StartsWithIgnoreCase(canon_path, "/Volumes/")) {
    size_t slash = canon_path.find('/', 9);
    *volume_root = slash == std::string::npos ? canon_path : canon_path.substr(0, slash);
    return true;
  }
  *volume_root = "/";
  return true;
}

bool CheckPcStoragePath(const ProcessIdentity& identity, const std::string& canon_path,
                        AccessKind kind) {
  if (canon_path.empty()) return errno = EACCES, false;
  if (!identity.media_root.empty() && IsPathUnder(canon_path, identity.media_root)) return true;
  const std::string& data_root = identity.data_root_canonical;
  if (!identity.package.empty() && !data_root.empty() &&
      (IsPathUnder(canon_path, data_root + "/data/" + identity.package) ||
       IsPathUnder(canon_path, data_root + "/user_de/0/" + identity.package))) {
    return true;
  }
  if (IsBlockedPcSystemPath(canon_path, data_root, identity.user_profile)) {
    return errno = EACCES, false;
  }
  for (const std::string& root : identity.runtime_roots) {
    if (IsPathUnder(canon_path, root)) return errno = EACCES, false;
  }
  PcStorageConfig pc = LoadPcStorageConfig(identity.data_root + "/system/pc-storage.properties");
  if (!pc.enabled) return errno = EACCES, false;
  const bool in_user_profile =
      !identity.user_profile.empty() && IsPathUnder(canon_path, identity.user_profile);
  std::string volume_root;
  VolumeOf(canon_path, &volume_root);
  bool in_allowed_volume = false;
  if (volume_root != "/") {
    std::string name = volume_root.substr(9);
    for (const std::string& volume : pc.volumes) {
      if (EqualsIgnoreCase(volume, name)) in_allowed_volume = true;
    }
  } else {
    // The boot volume is exposed only through the user profile, never whole.
    in_allowed_volume = in_user_profile;
  }
  if (!in_user_profile && !in_allowed_volume) return errno = EACCES, false;
  const bool volume_root_visible =
      (in_user_profile && EqualsIgnoreCase(canon_path, identity.user_profile)) ||
      (in_allowed_volume && EqualsIgnoreCase(canon_path, volume_root));
  return CheckSharedStoragePolicy(identity, canon_path, volume_root_visible, kind);
}

struct PcStorageAccess {
  std::string mapped[4];
  unsigned next = 0;
  bool handle_pending = false;
  std::string pending_path;
  std::string pending_canon;
};

PcStorageAccess& ThreadPcStorageAccess() {
  thread_local PcStorageAccess access;
  return access;
}

bool TakePcStorageMapping(const std::string& host_path) {
  for (std::string& mapped : ThreadPcStorageAccess().mapped) {
    if (!mapped.empty() && mapped == host_path) {
      mapped.clear();
      return true;
    }
  }
  return false;
}

bool SameFileObject(int fd, const struct stat& info, const std::string& name, bool follow) {
  using OpenFn = int (*)(const char*, int, ...);
  static OpenFn open_fn = host::Resolve<OpenFn>("open");
  int other = open_fn(name.c_str(), O_RDONLY | (follow ? 0 : 0x200000 /* O_SYMLINK */));
  if (other < 0) return false;
  struct stat other_info;
  const bool same = other != fd && host::fstat()(other, &other_info) == 0 &&
                    other_info.st_dev == info.st_dev && other_info.st_ino == info.st_ino;
  host::close()(other);
  return same;
}

bool HandleReachedThroughPcName(int fd, const std::string& canon,
                                const PcStorageAccess& access) {
  if (EqualsIgnoreCase(canon, access.pending_canon)) return true;
  struct stat info;
  if (access.pending_path.empty() || host::fstat()(fd, &info) < 0) return false;
  return SameFileObject(fd, info, access.pending_path, true) ||
         SameFileObject(fd, info, access.pending_path, false);
}

}  // namespace

extern "C" void gesher_storage_policy_anchor_v1() {}

void NotePcStorageMapping(const std::string& host_path) {
  PcStorageAccess& access = ThreadPcStorageAccess();
  access.mapped[access.next++ % 4] = host_path;
}

void ForgetPcStorageMapping(const std::string& host_path) {
  for (std::string& mapped : ThreadPcStorageAccess().mapped) {
    if (!mapped.empty() && mapped == host_path) mapped.clear();
  }
}

bool PcStorageVolumeExposed(std::string_view volume) {
  std::string data_root = ExternalStorageDataRoot();
  if (data_root.empty()) return false;
  while (!data_root.empty() && data_root.back() == '/') data_root.pop_back();
  PcStorageConfig pc = LoadPcStorageConfig(data_root + "/system/pc-storage.properties");
  if (!pc.enabled) return false;
  if (volume == "USER") return true;
  for (const std::string& configured : pc.volumes) {
    if (EqualsIgnoreCase(configured, volume)) return true;
  }
  return false;
}

bool IsBlockedPcSystemPath(const std::string& canon_path, const std::string& data_root) {
  return IsBlockedPcSystemPath(canon_path, data_root, "");
}

bool IsBlockedPcSystemPath(const std::string& canon_path, const std::string& data_root,
                           const std::string& user_profile) {
  if (canon_path.empty()) return false;
  std::string norm_path = LexicalCanonicalize(canon_path);
  if (norm_path.empty()) return false;

  if (!data_root.empty()) {
    std::string norm_data = LexicalCanonicalize(data_root);
    if (!norm_data.empty() && IsPathUnder(norm_path, norm_data)) return true;
  }

  if (!user_profile.empty()) {
    std::string norm_profile = LexicalCanonicalize(user_profile);
    if (!norm_profile.empty() && IsPathUnder(norm_path, norm_profile) &&
        !EqualsIgnoreCase(norm_path, norm_profile)) {
      size_t start = norm_profile.back() == '/' ? norm_profile.size() : norm_profile.size() + 1;
      std::string_view rel = std::string_view(norm_path).substr(start);
      size_t slash = rel.find('/');
      std::string_view first = slash == std::string_view::npos ? rel : rel.substr(0, slash);
      if (IsBlockedUserProfileEntry(first)) return true;
    }
  }

  // System locations on any volume: the first component below the volume
  // root. /Volumes/<name>/System etc. count the same way.
  std::string volume_root;
  VolumeOf(norm_path, &volume_root);
  std::string_view rel = std::string_view(norm_path).substr(
      volume_root == "/" ? 1 : volume_root.size() + 1);
  std::vector<std::string_view> comps;
  size_t pos = 0;
  while (pos < rel.size()) {
    size_t next = rel.find('/', pos);
    std::string_view part =
        next == std::string_view::npos ? rel.substr(pos) : rel.substr(pos, next - pos);
    pos = next == std::string_view::npos ? rel.size() : next + 1;
    if (!part.empty()) comps.push_back(part);
  }
  if (comps.empty()) return false;

  static constexpr const char* kBlockedRootDirs[] = {
      "System", "Library", "private", "usr", "bin", "sbin", "dev", "etc", "var",
      "cores", ".Spotlight-V100", ".fseventsd", ".Trashes", ".DocumentRevisions-V100",
  };
  if (MatchesNameList(comps[0], kBlockedRootDirs,
                      sizeof(kBlockedRootDirs) / sizeof(kBlockedRootDirs[0]))) {
    return true;
  }
  // Another user's profile entries: /Users/<name>/<blocked>.
  if (comps.size() >= 3 && EqualsIgnoreCase(comps[0], "Users") &&
      IsBlockedUserProfileEntry(comps[2])) {
    return true;
  }
  return false;
}

void InitializeExternalStoragePolicy() { (void)Identity(); }

std::string ExternalStorageDataRoot() {
  const ProcessIdentity& identity = Identity();
  if (!identity.package.empty()) return identity.data_root;
  const char* data = getenv("ANDROID_DATA");
  return data != nullptr ? data : "";
}

std::string ExternalStorageUserProfile() {
  const ProcessIdentity& identity = Identity();
  if (!identity.package.empty()) return identity.user_profile;
  const char* home = getenv("HOME");
  return home != nullptr ? home : "";
}

std::vector<std::string> ExternalStorageChildEnvironment(char* const* envp) {
  const ProcessIdentity& identity = Identity();
  std::vector<std::string> entries;
  char* const* source = envp != nullptr ? envp : environ;
  for (char* const* item = source; item != nullptr && *item != nullptr; ++item) {
    std::string_view entry(*item);
    std::string_view name = entry.substr(0, entry.find('='));
    if (!identity.package.empty() &&
        (EqualsIgnoreCase(name, "GESHER_APP_PACKAGE") || EqualsIgnoreCase(name, "GESHER_UID") ||
         EqualsIgnoreCase(name, "ANDROID_DATA"))) {
      continue;
    }
    entries.emplace_back(entry);
  }
  if (!identity.package.empty()) {
    entries.push_back("GESHER_APP_PACKAGE=" + identity.package);
    entries.push_back("GESHER_UID=" + identity.uid);
    entries.push_back("ANDROID_DATA=" + identity.data_root);
  }
  return entries;
}

bool CheckExternalStorageAccess(const std::string& host_path, AccessKind kind) {
  const ProcessIdentity& identity = Identity();
  const bool via_pc = TakePcStorageMapping(host_path);
  PcStorageAccess& access = ThreadPcStorageAccess();
  access.handle_pending = false;
  access.pending_path.clear();
  access.pending_canon.clear();
  if (identity.package.empty()) return true;
  const std::string canon = CanonicalizeHostPath(host_path);
  if (!CheckCanonicalPath(identity, canon, kind)) return false;
  if (!via_pc) return true;
  if (!CheckPcStoragePath(identity, canon, kind)) return false;
  access.handle_pending = true;
  access.pending_path = host_path;
  access.pending_canon = canon;
  return true;
}

bool CheckExternalStorageHandle(int fd, AccessKind kind) {
  const ProcessIdentity& identity = Identity();
  if (identity.package.empty()) return true;
  struct stat st;
  if (host::fstat()(fd, &st) < 0) return true;
  if (!S_ISREG(st.st_mode) && !S_ISDIR(st.st_mode)) return true;
  char path[PATH_MAX];
  if (host::fcntl()(fd, 50 /* F_GETPATH */, path) < 0) return errno = EACCES, false;
  const std::string canon = LexicalCanonicalize(path);
  if (!CheckCanonicalPath(identity, canon, kind)) return false;
  PcStorageAccess& access = ThreadPcStorageAccess();
  if (!access.handle_pending) return true;
  access.handle_pending = false;
  return !HandleReachedThroughPcName(fd, canon, access) ||
         CheckPcStoragePath(identity, canon, kind);
}

void StoragePolicyForkLock() {
  GetPolicyCache().mu.lock();
  GetPcStorageConfigCache().mu.lock();
}
void StoragePolicyForkUnlock() {
  GetPcStorageConfigCache().mu.unlock();
  GetPolicyCache().mu.unlock();
}

}  // namespace gesher
