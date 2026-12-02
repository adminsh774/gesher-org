// Gesher: the system's trusted CA certificates from macOS' trust settings
// (docs/network.md, ADR 0037). The Darwin counterpart of trust_store.cc,
// which reads Windows' certificate stores: same directories, same file
// layout, same manifest discipline, so Conscrypt's TrustedCertificateStore
// and the framework's network security config read the same thing.
//
// Writes the system CA certificates into $ANDROID_ROOT/etc/security/cacerts:
// Android's own CA set (the cacerts directory next to the executable,
// Conscrypt's apex/ca-certificates) and the roots macOS trusts for TLS
// servers (the System trust-settings domain, Apple's root store, plus the
// Admin and User domains where an administrator or the user installs a
// root), less the certificates any domain denies for TLS. Each is a PEM
// file named <subject hash>.<n>, as Android names them. A manifest makes
// later calls cheap when nothing changed.
//
// Then the user-added CA certificates, $ANDROID_DATA/misc/user/0/cacerts-added
// (what Android's KeyChain writes when the user or a device admin installs
// a CA, and what TrustedCertificateStore lists as "user:" aliases): the
// roots of the Admin and User domains that are neither in the System
// domain nor in Android's own CA set — the roots installed on this Mac,
// by the user, an administrator, or a program such as a content filter.
// Only the entries Gesher wrote are changed; an entry is Gesher's when
// the manifest names it or its com.gesher.owner xattr does (the Darwin
// counterpart of the Windows file's named stream).
//
// $ANDROID_ROOT and $ANDROID_DATA are host paths on Darwin (the launcher
// sets them so). Failures are reported on stderr and leave the
// directories as they were.

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/xattr.h>
#include <unistd.h>

#include <array>
#include <map>
#include <set>
#include <string>
#include <vector>

#include <CoreFoundation/CoreFoundation.h>
#include <Security/Security.h>

#include <openssl/bio.h>
#include <openssl/pem.h>
#include <openssl/sha.h>
#include <openssl/x509.h>

#include "trust_store.h"

extern "C" int _NSGetExecutablePath(char* buf, uint32_t* bufsize);

namespace gesher::net {
namespace {

using trust_store_internal::Der;
using Digest = std::array<uint8_t, SHA256_DIGEST_LENGTH>;

// Gesher's device has one user, user 0: UserHandle.myUserId() of every app
// process, whose Environment.getUserConfigDirectory is $ANDROID_DATA/misc/user/0.
constexpr int kUserId = 0;

bool Trace() {
  const char* v = getenv("GESHER_TRACE_CACERTS");
  return v != nullptr && *v != '\0' && strcmp(v, "0") != 0;
}

Digest Sha256(const Der& der) {
  Digest d;
  SHA256(der.data(), der.size(), d.data());
  return d;
}

std::string Hex(const Digest& digest) {
  std::string hex;
  for (uint8_t b : digest) {
    char two[3];
    snprintf(two, sizeof(two), "%02x", b);
    hex += two;
  }
  return hex;
}

bool ReadWholeFile(const std::string& path, std::string* out) {
  int fd = open(path.c_str(), O_RDONLY);
  if (fd < 0) return false;
  out->clear();
  char buffer[16384];
  bool ok = true;
  ssize_t n = 0;
  while ((n = read(fd, buffer, sizeof(buffer))) > 0) out->append(buffer, static_cast<size_t>(n));
  if (n < 0) ok = false;
  close(fd);
  return ok;
}

// The xattr that marks a user CA file as Gesher's: the file's name and the
// SHA-256 of the data Gesher wrote, in hex. Android reads only the file's
// data.
constexpr char kOwnerXattr[] = "com.gesher.owner";

// Writes dir/name whole: a temporary file in `staging` (on the same
// volume), then renamed over it. Staging outside cacerts keeps
// half-written files out of the directory Conscrypt reads. Without
// `replace`, a file already at the name stays and the call fails with
// EEXIST, which the caller sees (link() is the atomic no-replace rename).
bool WriteFileAtomically(const std::string& dir, const std::string& name,
                         const std::string& data, const std::string& staging,
                         const std::string* owner_mark = nullptr, bool replace = true) {
  std::string path = dir + "/" + name;
  char suffix[64];
  snprintf(suffix, sizeof(suffix), ".tmp-%ld-%ld", static_cast<long>(getpid()),
           static_cast<long>(gettid()));
  std::string tmp = staging + "/." + name + suffix;
  int fd = open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
  if (fd < 0) return false;
  bool ok = true;
  size_t done = 0;
  while (ok && done < data.size()) {
    ssize_t n = write(fd, data.data() + done, data.size() - done);
    if (n < 0) {
      if (errno == EINTR) continue;
      ok = false;
    } else {
      done += static_cast<size_t>(n);
    }
  }
  if (ok) ok = fsync(fd) == 0;
  close(fd);
  if (ok && owner_mark != nullptr) {
    // On the temporary file, so the rename moves data and mark at once. A
    // volume without xattrs keeps no mark; the caller's manifest still
    // records the file.
    setxattr(tmp.c_str(), kOwnerXattr, owner_mark->data(), owner_mark->size(), 0);
  }
  if (ok) {
    if (replace) {
      ok = rename(tmp.c_str(), path.c_str()) == 0;
    } else if (link(tmp.c_str(), path.c_str()) == 0) {
      unlink(tmp.c_str());
    } else {
      ok = false;
    }
  }
  if (!ok) {
    int error = errno;
    unlink(tmp.c_str());
    errno = error;
  }
  return ok;
}

bool MakeDirectories(const std::string& dir) {
  if (mkdir(dir.c_str(), 0755) == 0 || errno == EEXIST) return true;
  if (errno != ENOENT) return false;
  size_t slash = dir.find_last_of('/');
  if (slash == std::string::npos || slash == 0) return false;
  if (!MakeDirectories(dir.substr(0, slash))) return false;
  return mkdir(dir.c_str(), 0755) == 0 || errno == EEXIST;
}

bool IsDirectory(const std::string& path) {
  struct stat st;
  return stat(path.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
}

bool Exists(const std::string& path) {
  struct stat st;
  return stat(path.c_str(), &st) == 0;
}

// Android's own CA certificates, shipped next to the executable (cacerts/).
void ReadBundled(std::vector<Der>* out) {
  char exe[4096];
  uint32_t size = sizeof(exe);
  if (_NSGetExecutablePath(exe, &size) != 0) return;
  std::string dir(exe);
  dir = dir.substr(0, dir.find_last_of('/')) + "/cacerts";
  DIR* d = opendir(dir.c_str());
  if (d == nullptr) return;
  while (dirent* entry = readdir(d)) {
    std::string path = dir + "/" + entry->d_name;
    if (IsDirectory(path)) continue;
    std::string pem;
    if (!ReadWholeFile(path, &pem)) continue;
    BIO* bio = BIO_new_mem_buf(pem.data(), static_cast<int>(pem.size()));
    X509* x = PEM_read_bio_X509(bio, nullptr, nullptr, nullptr);
    BIO_free(bio);
    if (x == nullptr) continue;
    uint8_t* der = nullptr;
    int len = i2d_X509(x, &der);
    if (len > 0) out->emplace_back(der, der + len);
    OPENSSL_free(der);
    X509_free(x);
  }
  closedir(d);
}

struct Anchor {
  unsigned long hash;
  std::string pem;
};

bool IsCertFileName(const std::string& name) {
  // <8 hex digits>.<digits>, as Android names them.
  if (name.size() < 10 || name[8] != '.') return false;
  for (size_t i = 0; i < 8; i++) {
    char c = name[i];
    if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F')))
      return false;
  }
  for (size_t i = 9; i < name.size(); i++) {
    if (name[i] < '0' || name[i] > '9') return false;
  }
  return true;
}

bool IsStagedTrustFile(const std::string& name) {
  const size_t marker = name.rfind(".tmp-");
  if (name.empty() || name.front() != '.' || marker == std::string::npos || marker <= 1)
    return false;
  const std::string target = name.substr(1, marker - 1);
  if (target != ".gesher-cacerts" && target != ".gesher-user-cacerts" && !IsCertFileName(target))
    return false;
  const size_t pid = marker + 5;
  const size_t separator = name.find('-', pid);
  if (separator == std::string::npos || separator == pid || separator + 1 >= name.size())
    return false;
  for (size_t i = pid; i < name.size(); i++) {
    if (i != separator && (name[i] < '0' || name[i] > '9')) return false;
  }
  return true;
}

// Removes the .<name>.tmp-<pid>-<tid> files WriteFileAtomically stages in
// `dir`. Called with the writers' lock held, so none of them belongs to a
// live write.
void RemoveStaleTemporaryFiles(const std::string& dir) {
  DIR* d = opendir(dir.c_str());
  if (d == nullptr) return;
  while (dirent* entry = readdir(d)) {
    std::string name = entry->d_name;
    if (IsStagedTrustFile(name) && !IsDirectory(dir + "/" + name)) {
      unlink((dir + "/" + name).c_str());
    }
  }
  closedir(d);
}

// --- macOS trust settings ----------------------------------------------------

// Whether `settings` (one certificate's trust settings in one domain) let
// it vouch for TLS servers, or deny it. An empty array trusts the
// certificate as a root for every policy (SecTrustSettingsCopyTrustSettings'
// documented meaning); a dictionary without a policy applies to every
// policy; a dictionary with one applies only to that policy's.
void EvaluateTrustSettings(CFArrayRef settings, bool* trusted, bool* denied) {
  *trusted = false;
  *denied = false;
  if (settings == nullptr) return;
  CFIndex count = CFArrayGetCount(settings);
  if (count == 0) {
    *trusted = true;
    return;
  }
  for (CFIndex i = 0; i < count; i++) {
    CFDictionaryRef dict =
        static_cast<CFDictionaryRef>(CFArrayGetValueAtIndex(settings, i));
    if (dict == nullptr || CFGetTypeID(dict) != CFDictionaryGetTypeID()) continue;
    bool ssl = true;
    CFTypeRef policy = CFDictionaryGetValue(dict, kSecTrustSettingsPolicy);
    if (policy != nullptr) {
      CFDictionaryRef properties = SecPolicyCopyProperties(
          reinterpret_cast<SecPolicyRef>(const_cast<void*>(policy)));
      ssl = false;
      if (properties != nullptr) {
        CFTypeRef oid = CFDictionaryGetValue(properties, kSecPolicyOid);
        ssl = oid != nullptr && CFEqual(oid, kSecPolicyAppleSSL);
        CFRelease(properties);
      }
    }
    if (!ssl) continue;
    CFTypeRef result_ref = CFDictionaryGetValue(dict, kSecTrustSettingsResult);
    SecTrustSettingsResult result = kSecTrustSettingsResultTrustRoot;
    if (result_ref != nullptr) {
      int value = 0;
      if (CFNumberGetValue(static_cast<CFNumberRef>(result_ref), kCFNumberIntType, &value)) {
        result = static_cast<SecTrustSettingsResult>(value);
      }
    }
    if (result == kSecTrustSettingsResultTrustRoot ||
        result == kSecTrustSettingsResultTrustAsRoot) {
      *trusted = true;
    } else if (result == kSecTrustSettingsResultDeny) {
      *denied = true;
    }
  }
}

// One domain's certificates for TLS servers: those it trusts as roots, and
// those it denies. A certificate the domain lists without trust settings
// for SSL (e.g. trusted only for code signing) is in neither set.
void ReadDomain(SecTrustSettingsDomain domain, std::vector<Der>* trusted,
                std::vector<Der>* denied) {
  CFArrayRef certs = nullptr;
  if (SecTrustSettingsCopyCertificates(domain, &certs) != errSecSuccess || certs == nullptr) {
    return;
  }
  for (CFIndex i = 0; i < CFArrayGetCount(certs); i++) {
    SecCertificateRef cert = reinterpret_cast<SecCertificateRef>(
        const_cast<void*>(CFArrayGetValueAtIndex(certs, i)));
    CFDataRef data = SecCertificateCopyData(cert);
    if (data == nullptr) continue;
    Der der(CFDataGetBytePtr(data), CFDataGetBytePtr(data) + CFDataGetLength(data));
    CFRelease(data);
    CFArrayRef settings = nullptr;
    bool trust = false, deny = false;
    if (SecTrustSettingsCopyTrustSettings(cert, domain, &settings) == errSecSuccess) {
      EvaluateTrustSettings(settings, &trust, &deny);
    }
    if (settings != nullptr) CFRelease(settings);
    if (deny) {
      denied->push_back(std::move(der));
    } else if (trust) {
      trusted->push_back(std::move(der));
    }
  }
  CFRelease(certs);
}

// --- user-added CAs ----------------------------------------------------------

std::string UserCertName(unsigned long hash, int index) {
  char name[32];
  snprintf(name, sizeof(name), "%08lx.%d", hash, index);
  return name;
}

bool IsTombstone(const std::string& path) {
  struct stat st;
  return stat(path.c_str(), &st) == 0 && !S_ISDIR(st.st_mode) && st.st_size == 0;
}

// TrustedCertificateStore.deleteCertificateEntry for a user alias: the
// file is truncated to a tombstone, so later indexes stay reachable, and
// then the tombstones that end the hash's run are deleted
// (removeUnnecessaryTombstones).
bool RemoveUserEntry(const std::string& dir, const std::string& name) {
  std::string path = dir + "/" + name;
  int fd = open(path.c_str(), O_WRONLY | O_TRUNC);
  if (fd < 0) return errno == ENOENT;
  close(fd);
  unsigned long hash = strtoul(name.substr(0, 8).c_str(), nullptr, 16);
  int index = static_cast<int>(strtol(name.c_str() + 9, nullptr, 10));
  if (Exists(dir + "/" + UserCertName(hash, index + 1))) return true;
  for (; index >= 0; index--) {
    std::string tombstone = dir + "/" + UserCertName(hash, index);
    if (!IsTombstone(tombstone)) break;
    if (unlink(tombstone.c_str()) != 0) return false;
  }
  return true;
}

std::string TrimLower(const std::string& text) {
  size_t begin = text.find_first_not_of(" \t\r\n");
  if (begin == std::string::npos) return "";
  size_t end = text.find_last_not_of(" \t\r\n");
  std::string out = text.substr(begin, end - begin + 1);
  for (char& c : out) c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
  return out;
}

// The digest of `path` if it is a non-empty file that holds what Gesher
// recorded for it (`recorded`: a hex SHA-256).
bool Holds(const std::string& path, const std::string& recorded, Digest* digest) {
  std::string contents;
  if (!ReadWholeFile(path, &contents) || contents.empty()) return false;
  *digest = Sha256(Der(contents.begin(), contents.end()));
  return Hex(*digest) == TrimLower(recorded);
}

std::string ManifestText(const std::map<std::string, Digest>& entries) {
  std::string listed;
  for (const auto& [name, digest] : entries) {
    listed += name + " " + Hex(digest) + "\n";
  }
  return listed;
}

struct UserSyncResult {
  bool ok = false;
  size_t written = 0;
  size_t removed = 0;
  int error = 0;
};

// Brings <user_dir>/cacerts-added to hold `certificates`, as Android's
// TrustedCertificateStore lays it out (see trust_store.h for the rules;
// ownership is recorded by the manifest and the com.gesher.owner xattr,
// either one enough). The caller serializes writers.
UserSyncResult SyncUserCaDirectory(const std::string& user_dir,
                                   const std::vector<Der>& certificates) {
  UserSyncResult result;
  bool ok = true;
  auto fail = [&](int error) {
    if (result.error == 0) result.error = error;
    ok = false;
  };
  const std::string dir = user_dir + "/cacerts-added";
  const std::string manifest_path = user_dir + "/.gesher-user-cacerts";
  RemoveStaleTemporaryFiles(user_dir);

  struct Wanted {
    unsigned long hash;
    const Der* der;
  };
  std::map<Digest, Wanted> wanted;
  for (const Der& der : certificates) {
    const uint8_t* p = der.data();
    X509* x = d2i_X509(nullptr, &p, static_cast<long>(der.size()));
    if (x == nullptr) continue;
    wanted.emplace(Sha256(der), Wanted{X509_NAME_hash_old(X509_get_subject_name(x)), &der});
    X509_free(x);
  }

  // Gesher's entries: those the manifest names, and those whose owner mark
  // names, that still hold what was written. Anything else in the
  // directory is not Gesher's. Entries that exist but cannot be read now
  // stay recorded (unreadable) until a later sync can check them.
  std::map<std::string, Digest> owned;
  std::map<std::string, std::string> unreadable;
  std::string manifest;
  bool had_manifest = ReadWholeFile(manifest_path, &manifest);
  for (size_t at = 0; had_manifest && at < manifest.size();) {
    size_t end = manifest.find('\n', at);
    if (end == std::string::npos) end = manifest.size();
    std::string line = TrimLower(manifest.substr(at, end - at));
    at = end + 1;
    size_t space = line.find_first_of(" \t");
    if (space == std::string::npos) continue;
    std::string name = line.substr(0, space);
    if (!IsCertFileName(name)) continue;
    Digest digest;
    if (Holds(dir + "/" + name, line.substr(space + 1), &digest)) {
      owned[name] = digest;
      continue;
    }
    std::string ignored;
    if (Exists(dir + "/" + name) && !IsDirectory(dir + "/" + name) &&
        !ReadWholeFile(dir + "/" + name, &ignored)) {
      fail(errno);
      unreadable[name] = TrimLower(line.substr(space + 1));
    }
  }
  if (DIR* d = opendir(dir.c_str())) {
    while (dirent* entry = readdir(d)) {
      std::string name = entry->d_name;
      if (IsDirectory(dir + "/" + name) || !IsCertFileName(name) || owned.count(name) != 0 ||
          unreadable.count(name) != 0) {
        continue;
      }
      std::string path = dir + "/" + name;
      char mark_buffer[256];
      ssize_t mark_len =
          getxattr(path.c_str(), kOwnerXattr, mark_buffer, sizeof(mark_buffer) - 1);
      if (mark_len < 0) continue;
      std::string mark = TrimLower(std::string(mark_buffer, static_cast<size_t>(mark_len)));
      size_t space = mark.find(' ');
      if (space == std::string::npos || mark.substr(0, space) != TrimLower(name)) continue;
      Digest digest;
      if (Holds(path, mark.substr(space + 1), &digest)) {
        owned[name] = digest;
        continue;
      }
      std::string ignored;
      if (!ReadWholeFile(path, &ignored)) {
        fail(errno);
        unreadable[name] = mark.substr(space + 1);
      }
    }
    closedir(d);
  }

  // Gesher's entries that are no longer wanted.
  for (auto it = owned.begin(); it != owned.end();) {
    if (wanted.count(it->second) != 0) {
      ++it;
      continue;
    }
    if (RemoveUserEntry(dir, it->first)) {
      result.removed++;
      it = owned.erase(it);
    } else {
      fail(errno);
      ++it;
    }
  }

  // Wanted ones not in the directory: after the last index of their hash.
  enum class Slot { kFree, kPresent, kBlocked };
  std::set<std::string> planned;
  auto find_slot = [&](unsigned long hash, const Digest& digest, const std::string& der,
                       std::string* name) {
    const std::string hex = Hex(digest);
    for (int index = 0;; index++) {
      *name = UserCertName(hash, index);
      if (planned.count(*name) != 0) continue;
      auto recorded = unreadable.find(*name);
      if (recorded != unreadable.end() && recorded->second == hex) return Slot::kPresent;
      std::string path = dir + "/" + *name;
      if (!Exists(path)) return Slot::kFree;
      if (IsDirectory(path)) return Slot::kBlocked;
      std::string contents;
      if (ReadWholeFile(path, &contents) && contents == der) return Slot::kPresent;
    }
  };
  struct Pending {
    std::string name;
    Digest digest;
    unsigned long hash;
    const Der* der;
  };
  std::vector<Pending> pending;
  for (const auto& [digest, entry] : wanted) {
    std::string der(entry.der->begin(), entry.der->end());
    std::string name;
    Slot slot = find_slot(entry.hash, digest, der, &name);
    if (slot == Slot::kPresent) continue;
    if (slot == Slot::kBlocked) {
      fail(EEXIST);  // a directory where the entry would go
      continue;
    }
    planned.insert(name);
    pending.push_back(Pending{name, digest, entry.hash, entry.der});
  }

  // The manifest names the entries before they are written, so one written
  // just before a crash is still Gesher's; it is rewritten only when it
  // changes.
  auto write_manifest = [&](const std::map<std::string, Digest>& entries) {
    std::string listed = ManifestText(entries);
    for (const auto& [name, hex] : unreadable) {
      if (entries.count(name) == 0) listed += name + " " + hex + "\n";
    }
    if (listed.empty()) {
      if (!had_manifest || unlink(manifest_path.c_str()) == 0 || errno == ENOENT) return true;
      fail(errno);
      return false;
    }
    if (had_manifest && listed == manifest) return true;
    if (!MakeDirectories(user_dir) ||
        !WriteFileAtomically(user_dir, ".gesher-user-cacerts", listed, user_dir)) {
      fail(errno);
      return false;
    }
    had_manifest = true;
    manifest = listed;
    return true;
  };
  std::map<std::string, Digest> intended = owned;
  for (const Pending& p : pending) intended[p.name] = p.digest;
  if (!write_manifest(intended)) {
    result.ok = false;
    return result;
  }
  // A new entry never replaces a file: one that appeared at its name since
  // the scan is someone else's; the entry takes the next free index, named
  // in the manifest first like any other.
  for (const Pending& p : pending) {
    std::string der(p.der->begin(), p.der->end());
    std::string name = p.name;
    bool done = false;
    for (int attempt = 0; attempt < 8 && !done; attempt++) {
      std::string mark = name + " " + Hex(p.digest);
      if (MakeDirectories(dir) && WriteFileAtomically(dir, name, der, user_dir, &mark, false)) {
        owned[name] = p.digest;
        result.written++;
        done = true;
        break;
      }
      if (errno != EEXIST) {
        fail(errno);
        break;
      }
      intended.erase(name);
      planned.erase(name);
      Slot slot = find_slot(p.hash, p.digest, der, &name);
      if (slot == Slot::kPresent) {
        done = true;  // Someone else's copy: not Gesher's, nothing to write.
        break;
      }
      if (slot == Slot::kBlocked) {
        fail(EEXIST);
        break;
      }
      planned.insert(name);
      intended[name] = p.digest;
      if (!write_manifest(intended)) break;
    }
    if (!done) fail(EEXIST);
  }
  write_manifest(owned);
  result.ok = ok;
  return result;
}

// One process at a time rewrites the directories: an flock on a lock file
// next to the manifest, waited on for up to 30 s.
int LockWriters(const std::string& security) {
  MakeDirectories(security);
  int fd = open((security + "/.gesher-cacerts.lock").c_str(), O_RDWR | O_CREAT, 0644);
  if (fd < 0) return -1;
  for (int i = 0; i < 300; i++) {
    if (flock(fd, LOCK_EX | LOCK_NB) == 0) return fd;
    if (errno != EWOULDBLOCK && errno != EAGAIN) break;
    usleep(100 * 1000);
  }
  int error = errno;
  close(fd);
  errno = error;
  return -1;
}

void Sync() {
  const char* android_root = getenv("ANDROID_ROOT");
  if (android_root == nullptr || *android_root == '\0') return;
  // The manifest and temporary files live in $ANDROID_ROOT/etc/security, so
  // cacerts holds only certificates, as on Android: Conscrypt's
  // DirectoryCertificateSource reads every file in it as one.
  std::string security = std::string(android_root) + "/etc/security";
  std::string dir = security + "/cacerts";
  std::string manifest_path = security + "/.gesher-cacerts";

  std::vector<Der> bundled;
  ReadBundled(&bundled);
  const char* use_macos = getenv("GESHER_MACOS_CERTS");
  bool from_macos = use_macos == nullptr || strcmp(use_macos, "0") != 0;
  std::vector<Der> system_roots, installed_roots, denied;
  if (from_macos) {
    ReadDomain(kSecTrustSettingsDomainSystem, &system_roots, &denied);
    // The Admin and User domains: where an administrator or the user
    // installs a root (a content filter's, an enterprise's).
    ReadDomain(kSecTrustSettingsDomainAdmin, &installed_roots, &denied);
    ReadDomain(kSecTrustSettingsDomainUser, &installed_roots, &denied);
  }
  std::set<Digest> distrusted;
  for (const Der& der : denied) distrusted.insert(Sha256(der));

  // By digest: each certificate once, in a stable order.
  std::map<Digest, Anchor> anchors;
  size_t from_android = 0, from_store = 0, skipped = 0;
  auto add = [&](const Der& der, size_t* count) {
    Digest digest = Sha256(der);
    if (anchors.count(digest) != 0) return;
    if (distrusted.count(digest) != 0) {
      skipped++;
      return;
    }
    const uint8_t* p = der.data();
    X509* x = d2i_X509(nullptr, &p, static_cast<long>(der.size()));
    if (x == nullptr) return;
    Anchor anchor;
    anchor.hash = X509_NAME_hash_old(X509_get_subject_name(x));
    BIO* bio = BIO_new(BIO_s_mem());
    if (PEM_write_bio_X509(bio, x)) {
      const uint8_t* data = nullptr;
      size_t len = 0;
      BIO_mem_contents(bio, &data, &len);
      anchor.pem.assign(reinterpret_cast<const char*>(data), len);
    }
    BIO_free(bio);
    X509_free(x);
    if (anchor.pem.empty()) return;
    anchors.emplace(digest, std::move(anchor));
    (*count)++;
  };
  for (const Der& der : bundled) add(der, &from_android);
  for (const Der& der : system_roots) add(der, &from_store);
  for (const Der& der : installed_roots) add(der, &from_store);

  // Names: <hash>.<n>, n counting certificates whose subjects hash alike.
  std::map<std::string, const Anchor*> files;
  std::map<unsigned long, int> next;
  std::string manifest;
  for (const auto& [digest, anchor] : anchors) {
    std::string name = UserCertName(anchor.hash, next[anchor.hash]++);
    files[name] = &anchor;
    manifest += name + " " + Hex(digest) + "\n";
  }

  // The user-added CAs: the Admin/User roots installed on this Mac — in
  // neither the System domain nor Android's own set, and not denied.
  const char* android_data = getenv("ANDROID_DATA");
  bool user_store = android_data != nullptr && *android_data != '\0';
  std::vector<Der> local;
  if (user_store) {
    std::set<Digest> system_set, bundled_set;
    for (const Der& der : system_roots) system_set.insert(Sha256(der));
    for (const Der& der : bundled) bundled_set.insert(Sha256(der));
    std::set<Digest> seen;
    for (const Der& der : installed_roots) {
      Digest digest = Sha256(der);
      if (system_set.count(digest) != 0 || bundled_set.count(digest) != 0 ||
          distrusted.count(digest) != 0 || seen.count(digest) != 0) {
        continue;
      }
      seen.insert(digest);
      local.push_back(der);
    }
  }

  int lock = LockWriters(security);
  if (lock < 0) {
    fprintf(stderr, "gesher: could not lock the system CA certificate store (error %d)\n", errno);
    return;
  }

  std::string current;
  RemoveStaleTemporaryFiles(security);
  RemoveStaleTemporaryFiles(dir);
  // The manifest is outside the directory: it describes the directory only
  // while the directory and every file it lists exist.
  bool changed = !IsDirectory(dir) || !ReadWholeFile(manifest_path, &current) ||
                 current != manifest;
  for (auto it = files.begin(); !changed && it != files.end(); ++it) {
    changed = !Exists(dir + "/" + it->first) || IsDirectory(dir + "/" + it->first);
  }
  size_t written = 0, removed = 0;
  bool ok = true;
  if (changed) {
    ok = MakeDirectories(dir);
    for (const auto& [name, anchor] : files) {
      if (!ok) break;
      std::string existing;
      if (ReadWholeFile(dir + "/" + name, &existing) && existing == anchor->pem) continue;
      if (WriteFileAtomically(dir, name, anchor->pem, security)) {
        written++;
      } else {
        ok = false;
      }
    }
    if (ok) {
      if (DIR* d = opendir(dir.c_str())) {
        while (dirent* entry = readdir(d)) {
          std::string name = entry->d_name;
          if (IsCertFileName(name) && files.count(name) == 0 &&
              unlink((dir + "/" + name).c_str()) == 0) {
            removed++;
          }
        }
        closedir(d);
      }
    }
    if (ok) ok = WriteFileAtomically(security, ".gesher-cacerts", manifest, security);
  }
  int error = ok ? 0 : errno;
  UserSyncResult user;
  std::string user_dir;
  if (user_store) {
    char sub[32];
    snprintf(sub, sizeof(sub), "/misc/user/%d", kUserId);
    user_dir = std::string(android_data) + sub;
    user = SyncUserCaDirectory(user_dir, local);
  }
  close(lock);
  if (!ok) {
    fprintf(stderr,
            "gesher: could not write the system CA certificates to %s/etc/security/cacerts "
            "(error %d)\n",
            android_root, error);
  } else if (Trace()) {
    fprintf(stderr,
            "gesher: system CA certificates: %zu (%zu Android's, %zu more from macOS' trust "
            "settings, %zu distrusted by macOS left out); %s (%zu written, %zu removed)\n",
            anchors.size(), from_android, from_store, skipped, changed ? "updated" : "unchanged",
            written, removed);
  }
  if (user_store && !user.ok) {
    fprintf(stderr, "gesher: could not write the user CA certificates to %s/cacerts-added "
                    "(error %d)\n",
            user_dir.c_str(), user.error);
  } else if (user_store && Trace()) {
    fprintf(stderr,
            "gesher: user CA certificates (roots installed on this Mac): %zu (%zu written, "
            "%zu removed)\n",
            local.size(), user.written, user.removed);
    for (const Der& der : local) {
      const uint8_t* p = der.data();
      X509* x = d2i_X509(nullptr, &p, static_cast<long>(der.size()));
      if (x == nullptr) continue;
      char subject[512];
      X509_NAME_oneline(X509_get_subject_name(x), subject, sizeof(subject));
      fprintf(stderr, "gesher:   user CA %s\n", subject);
      X509_free(x);
    }
  }
}

}  // namespace

void SyncSystemCaCerts() { Sync(); }

}  // namespace gesher::net
