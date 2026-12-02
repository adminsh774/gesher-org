// Unit + integration test for compat/bionic/system_cacerts.h on the Darwin
// (POSIX) rules (F33). The header is compiled alone with GESHER_CACERTS_TEST:
// a stub symbol table stands in for the shim, so this builds with a plain
//   c++ -std=c++17 -Wall -Wextra -Werror -Icompat/bionic tests/mac/system_cacerts_test.cc
// on macOS (CI: macos-probe.yml) and also runs on Linux (the exe-path hook is
// stubbed there). Exit 0 = every check passed.
#define GESHER_CACERTS_TEST 1
#include "system_cacerts.h"

#include <dirent.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <unistd.h>

#include <fstream>
#include <vector>

#if !defined(__APPLE__)
extern "C" int _NSGetExecutablePath(char* buf, uint32_t* size) {
  ssize_t n = readlink("/proc/self/exe", buf, *size - 1);
  if (n <= 0) return -1;
  buf[n] = '\0';
  return 0;
}
#endif

using namespace gesher::bionic;
namespace sc = gesher::bionic::system_cacerts;

static int g_fail = 0, g_pass = 0;
static void Check(const char* what, bool ok) {
  (ok ? g_pass : g_fail)++;
  printf("  %s  %s\n", ok ? "PASS" : "FAIL", what);
}

static const char kSys[] = "/system/etc/security/cacerts";
static const char kApex[] = "/apex/com.android.conscrypt/cacerts";

static std::string MapStr(const std::string& in, int* rc) {
  std::string out;
  *rc = sc::Map(in.c_str(), &out);
  return out;
}


static void Mk(const std::string& d) { system(("mkdir -p '" + d + "'").c_str()); }
static void Rm(const std::string& d) { system(("rm -rf '" + d + "'").c_str()); }

// Recorded by the stub originals.
static std::string g_seen;
static int Stub(const char* p, void*) { g_seen = p ? p : "(null)"; return 0; }
static int StubOpen(const char* p, int, int) { g_seen = p ? p : "(null)"; return 7; }
static int StubAt(int, const char* p, int, int) { g_seen = p ? p : "(null)"; return 0; }
static int StubAtBuf(int, const char* p, void*, int) { g_seen = p ? p : "(null)"; return 0; }
static void* StubPtr(const char* p, const char*) { g_seen = p ? p : "(null)"; return (void*)1; }
static void* StubOnly(const char* p) { g_seen = p ? p : "(null)"; return (void*)1; }
static void* StubStream(const char* p, const char*, void*) { g_seen = p ? p : "(null)"; return (void*)1; }
static char* StubRes(const char* p, char*) { g_seen = p ? p : "(null)"; return (char*)1; }

int main() {
  char exe[PATH_MAX];
  uint32_t sz = sizeof(exe);
  if (_NSGetExecutablePath(exe, &sz) != 0) { puts("no exe path"); return 2; }
  std::string exedir(exe);
  exedir.resize(exedir.rfind('/'));
  char tmpl[] = "/tmp/cacerts_testXXXXXX";
  std::string root = mkdtemp(tmpl);
  std::string prim = root + "/etc/security/cacerts";
  std::string bundled = exedir + "/cacerts";
  Rm(bundled);

  puts("-- UnderName: exact component prefix");
  std::string_view suf;
  Check("exact /system name", sc::UnderName(kSys, &suf) && suf.empty());
  Check("exact apex name", sc::UnderName(kApex, &suf) && suf.empty());
  Check("name under /system", sc::UnderName("/system/etc/security/cacerts/a.0", &suf) && suf == "/a.0");
  Check("name under apex", sc::UnderName("/apex/com.android.conscrypt/cacerts/a.0", &suf) && suf == "/a.0");
  Check("trailing slash", sc::UnderName("/system/etc/security/cacerts/", &suf) && suf == "/");
  Check("lookalike cacertsX not mapped", !sc::UnderName("/system/etc/security/cacertsX", &suf));
  Check("lookalike cacerts.d not mapped", !sc::UnderName("/system/etc/security/cacerts.d/a", &suf));
  Check("parent /system/etc/security not mapped", !sc::UnderName("/system/etc/security", &suf));
  Check("other apex not mapped", !sc::UnderName("/apex/com.android.art/cacerts", &suf));

  puts("-- SafeSuffix on the POSIX rules");
  Check("'' ok", sc::SafeSuffix(""));
  Check("/a.0 ok", sc::SafeSuffix("/a.0"));
  Check("/./a.0 ok", sc::SafeSuffix("/./a.0"));
  Check("/.. escapes", !sc::SafeSuffix("/.."));
  Check("/a/../../x escapes", !sc::SafeSuffix("/a/../../x"));
  Check("/../etc/passwd escapes", !sc::SafeSuffix("/../etc/passwd"));
  Check("/..a ok (not a dot-dot component)", sc::SafeSuffix("/..a"));
  Check("backslash kept as a name byte (dropped rule)", sc::SafeSuffix("/a\\b"));
  Check("colon kept as a name byte (dropped rule)", sc::SafeSuffix("/a:b"));
  Check("trailing dot ok (dropped rule)", sc::SafeSuffix("/a."));
  Check("trailing space ok (dropped rule)", sc::SafeSuffix("/a "));
  Check("device-like names ok (dropped rule)", sc::SafeSuffix("/NUL") && sc::SafeSuffix("/COM1.txt"));

  puts("-- Directory(): three resolution fallbacks");
  setenv("ANDROID_ROOT", root.c_str(), 1);
  int rc;
  Mk(prim);
  Mk(bundled);
  Check("primary present -> $ANDROID_ROOT/etc/security/cacerts", sc::Directory() == prim);
  std::string m = MapStr(std::string(kSys) + "/abcd1234.0", &rc);
  Check("Map under name -> primary + suffix", rc == 1 && m == prim + "/abcd1234.0");
  m = MapStr(kApex, &rc);
  Check("Map apex exact -> primary", rc == 1 && m == prim);
  Rm(root + "/etc");
  Check("primary absent, bundled present -> bundled", sc::Directory() == bundled);
  m = MapStr(std::string(kSys) + "/x.0", &rc);
  Check("Map -> bundled + suffix", rc == 1 && m == bundled + "/x.0");
  Rm(bundled);
  Check("both absent -> primary path (ENOENT at use)", sc::Directory() == prim);
  unsetenv("ANDROID_ROOT");
  Check("no ANDROID_ROOT, no bundled -> empty", sc::Directory().empty());
  MapStr(std::string(kSys) + "/x", &rc);
  Check("Map with no directory -> refuse (-1)", rc == -1);
  setenv("ANDROID_ROOT", "/system", 1);
  Check("ANDROID_ROOT=/system must not map onto itself", sc::Directory().empty());
  setenv("ANDROID_ROOT", root.c_str(), 1);
  Mk(prim);

  puts("-- Map(): escapes and pass-through");
  MapStr(std::string(kSys) + "/../../../etc/passwd", &rc);
  Check(".. under /system name -> refuse (ENOENT)", rc == -1);
  MapStr(std::string(kApex) + "/a/../../b", &rc);
  Check(".. under apex name -> refuse (ENOENT)", rc == -1);
  MapStr("/system/etc/security/cacertsX/a", &rc);
  Check("negative control: lookalike untouched (0)", rc == 0);
  MapStr("/etc/hosts", &rc);
  Check("negative control: unrelated absolute untouched (0)", rc == 0);
  MapStr("cacerts/a.0", &rc);
  Check("negative control: relative name untouched (0)", rc == 0);
  Check("negative control: null path untouched (0)", sc::Map(nullptr, &m) == 0);
  MapStr(std::string(kSys) + "/a\\b:c", &rc);
  Check("Darwin: backslash/colon name under dir is mapped, not refused", rc == 1);

  puts("-- WrapSystemCacerts over a stub table (entry set + pass-through)");
  SymbolTable t;
  const char* buf_names[] = {"stat", "stat64", "lstat", "lstat64", "statfs", "statfs64", "statvfs", "statvfs64"};
  for (auto n : buf_names) t[n] = (void*)&Stub;
  t["access"] = (void*)&Stub; t["creat"] = (void*)&Stub; t["creat64"] = (void*)&Stub;
  for (auto n : {"open", "open64", "__open_2"}) t[n] = (void*)&StubOpen;
  for (auto n : {"openat", "openat64", "__openat_2", "faccessat"}) t[n] = (void*)&StubAt;
  for (auto n : {"fstatat", "fstatat64"}) t[n] = (void*)&StubAtBuf;
  t["fopen"] = (void*)&StubPtr; t["fopen64"] = (void*)&StubPtr;
  t["freopen"] = (void*)&StubStream; t["freopen64"] = (void*)&StubStream;
  t["opendir"] = (void*)&StubOnly; t["realpath"] = (void*)&StubRes;
  t["unrelated_symbol"] = (void*)&Stub;
  std::vector<std::string> wrapped;
  std::unordered_map<std::string, void*> before = t;
  WrapSystemCacerts(t);
  int nwrapped = 0, nchanged_ok = 0;
  for (auto& kv : before) {
    if (t[kv.first] != kv.second) nwrapped++;
    if (kv.first == "unrelated_symbol" && t[kv.first] == kv.second) nchanged_ok++;
  }
  Check("26 entries wrapped", nwrapped == 26);
  Check("negative control: unrelated symbol not wrapped", nchanged_ok == 1);
  {
    SymbolTable only; only["stat"] = (void*)&Stub;
    WrapSystemCacerts(only);
    Check("table without the other entries: absent names skipped", only.size() == 1);
  }
  std::string want = prim + "/h.0";
  auto call_buf = [&](const char* n, const char* p) {
    g_seen.clear();
    reinterpret_cast<int (*)(const char*, void*)>(t[n])(p, nullptr);
    return g_seen;
  };
  std::string mapped_in = std::string(kSys) + "/h.0";
  for (auto n : buf_names) Check((std::string(n) + " maps the hardcoded name").c_str(), call_buf(n, mapped_in.c_str()) == want);
  Check("access maps", call_buf("access", mapped_in.c_str()) == want);
  Check("creat maps", call_buf("creat", mapped_in.c_str()) == want);
  g_seen.clear(); reinterpret_cast<int (*)(const char*, int, int)>(t["open"])(mapped_in.c_str(), 0, 0);
  Check("open maps", g_seen == want);
  g_seen.clear(); reinterpret_cast<int (*)(int, const char*, int, int)>(t["openat"])(5, mapped_in.c_str(), 0, 0);
  Check("openat (absolute path, any dirfd) maps", g_seen == want);
  g_seen.clear(); reinterpret_cast<int (*)(int, const char*, void*, int)>(t["fstatat64"])(-100, (std::string(kApex)).c_str(), nullptr, 0);
  Check("fstatat64(AT_FDCWD, apex dir) maps to the directory", g_seen == prim);
  g_seen.clear(); reinterpret_cast<void* (*)(const char*, const char*)>(t["fopen"])(mapped_in.c_str(), "r");
  Check("fopen maps", g_seen == want);
  g_seen.clear(); reinterpret_cast<void* (*)(const char*, const char*, void*)>(t["freopen"])(mapped_in.c_str(), "r", nullptr);
  Check("freopen maps", g_seen == want);
  g_seen.clear(); reinterpret_cast<void* (*)(const char*)>(t["opendir"])(kApex);
  Check("opendir maps", g_seen == prim);
  g_seen.clear(); reinterpret_cast<char* (*)(const char*, char*)>(t["realpath"])(mapped_in.c_str(), nullptr);
  Check("realpath maps", g_seen == want);
  g_seen.clear();
  Check("negative control: stat(/etc/hosts) passes through untouched", call_buf("stat", "/etc/hosts") == "/etc/hosts");
  Check("negative control: stat(cacertsX) passes through untouched", call_buf("stat", "/system/etc/security/cacertsX") == "/system/etc/security/cacertsX");
  Check("negative control: relative name untouched", call_buf("stat", "cacerts/h.0") == "cacerts/h.0");
  g_seen = "unset";
  errno = 0;
  int r = reinterpret_cast<int (*)(const char*, void*)>(t["stat"])("/system/etc/security/cacerts/../../../etc/passwd", nullptr);
  Check(".. escape -> -1/ENOENT and the original is never called", r == -1 && errno == ENOENT && g_seen == "unset");
  errno = 0;
  void* fp = reinterpret_cast<void* (*)(const char*, const char*)>(t["fopen"])("/apex/com.android.conscrypt/cacerts/../x", "r");
  Check("fopen .. escape -> NULL/ENOENT", fp == nullptr && errno == ENOENT);

  puts("-- Integration: real libc over the mapped path");
  {
    SymbolTable real;
    real["open"] = (void*)+[](const char* p, int f, int m) -> int { return ::open(p, f, m); };
    real["fopen"] = (void*)+[](const char* p, const char* m) -> void* { return ::fopen(p, m); };
    real["opendir"] = (void*)+[](const char* p) -> void* { return ::opendir(p); };
    real["stat"] = (void*)+[](const char* p, void* b) -> int { return ::stat(p, (struct stat*)b); };
    WrapSystemCacerts(real);
    Mk(prim);
    {
      std::ofstream f(prim + "/deadbeef.0");
      f << "-----BEGIN CERTIFICATE-----\nAAAA\n-----END CERTIFICATE-----\n";
    }
    struct stat st{};
    int sr = reinterpret_cast<int (*)(const char*, void*)>(real["stat"])(kApex, &st);
    Check("stat(apex dir) on the real filesystem: a directory", sr == 0 && S_ISDIR(st.st_mode));
    int fd = reinterpret_cast<int (*)(const char*, int, int)>(real["open"])("/system/etc/security/cacerts/deadbeef.0", O_RDONLY, 0);
    char b[64] = {0};
    ssize_t n = fd >= 0 ? read(fd, b, 30) : -1;
    Check("open + read the hardcoded path: PEM from the synced directory", n > 0 && std::string(b).find("BEGIN CERTIFICATE") != std::string::npos);
    if (fd >= 0) close(fd);
    FILE* f = (FILE*)reinterpret_cast<void* (*)(const char*, const char*)>(real["fopen"])("/system/etc/security/cacerts/deadbeef.0", "r");
    Check("fopen the hardcoded path (BoringSSL by-dir)", f != nullptr);
    if (f) fclose(f);
    DIR* d = (DIR*)reinterpret_cast<void* (*)(const char*)>(real["opendir"])(kSys);
    bool found = false;
    if (d) { while (auto* e = readdir(d)) if (std::string(e->d_name) == "deadbeef.0") found = true; closedir(d); }
    Check("opendir lists the synced cert", found);
    errno = 0;
    int bad = reinterpret_cast<int (*)(const char*, int, int)>(real["open"])("/system/etc/security/cacerts/../../../../etc/hosts", O_RDONLY, 0);
    Check("open with .. escape -> -1/ENOENT", bad == -1 && errno == ENOENT);
    errno = 0;
    int miss = reinterpret_cast<int (*)(const char*, int, int)>(real["open"])("/system/etc/security/cacerts/nothere.0", O_RDONLY, 0);
    Check("missing cert under mapped dir -> ENOENT", miss == -1 && errno == ENOENT);
  }

  Rm(root);
  Rm(bundled);
  printf("system_cacerts_test: %d passed, %d failed\n", g_pass, g_fail);
  return g_fail == 0 ? 0 : 1;
}
