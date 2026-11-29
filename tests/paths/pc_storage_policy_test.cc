// Unit and host-process contract tests for PC non-system storage path mapping
// (/storage/PC-USER, /storage/PC-<X>) and storage policy enforcement.

#include "../../compat/posix/include/gesher/pc_storage_paths.h"
#include "../../compat/posix/src/storage_policy.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <windows.h>

#include <stdexcept>
#include <string>
#include <vector>

namespace {

int g_checks = 0;

void Check(bool cond, const char* msg) {
  ++g_checks;
  if (!cond) {
    fprintf(stderr, "FAIL: %s (errno=%d)\n", msg, errno);
    throw std::runtime_error(msg);
  }
}

void WriteTextFile(const std::wstring& path, const std::string& content) {
  HANDLE h = CreateFileW(path.c_str(), GENERIC_WRITE,
                         FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                         CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
  Check(h != INVALID_HANDLE_VALUE, "CreateFileW for test fixture");
  DWORD written = 0;
  Check(WriteFile(h, content.data(), static_cast<DWORD>(content.size()), &written, nullptr) &&
            written == content.size(),
        "WriteFile for test fixture");
  CloseHandle(h);
}

void RemoveTree(const std::wstring& dir) {
  WIN32_FIND_DATAW fd;
  HANDLE h = FindFirstFileW((dir + L"\\*").c_str(), &fd);
  if (h != INVALID_HANDLE_VALUE) {
    do {
      if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0) continue;
      std::wstring child = dir + L"\\" + fd.cFileName;
      if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) {
        RemoveTree(child);
      } else {
        DeleteFileW(child.c_str());
      }
    } while (FindNextFileW(h, &fd));
    FindClose(h);
  }
  RemoveDirectoryW(dir.c_str());
}

void TestMapPcStoragePath() {
  const wchar_t* user_profile = L"C:\\Users\\alice";
  std::wstring out;

  Check(gesher::MapPcStoragePath("/storage/PC-USER", user_profile, &out) &&
            out == L"C:\\Users\\alice",
        "/storage/PC-USER maps to USERPROFILE");

  Check(gesher::MapPcStoragePath("/storage/PC-USER/Documents/notes.txt", user_profile, &out) &&
            out == L"C:\\Users\\alice\\Documents\\notes.txt",
        "/storage/PC-USER/Documents/notes.txt maps under USERPROFILE");

  Check(gesher::MapPcStoragePath("/storage/PC-USER/../../Windows/System32", user_profile, &out) &&
            out == L"C:\\Users\\alice\\Windows\\System32",
        "/storage/PC-USER clamps .. at USERPROFILE");

  Check(gesher::MapPcStoragePath("/storage/PC-USER/a:b", user_profile, &out) &&
            out == L"C:\\Users\\alice\\a\xF03A" L"b",
        "/storage/PC-USER encodes reserved characters");

  Check(gesher::MapPcStoragePath("/storage/PC-D", user_profile, &out) && out == L"D:\\",
        "/storage/PC-D maps to D:\\");

  Check(!gesher::MapPcStoragePath("/storage/PC-d/", user_profile, &out),
        "/storage/PC-d is not a PC volume (case-sensitive, like the StorageVolume)");
  Check(!gesher::MapPcStoragePath("/storage/PC-user", user_profile, &out),
        "/storage/PC-user is not a PC volume");
  Check(gesher::PcStorageVolumeTag("/storage/PC-USER/x") == "USER" &&
            gesher::PcStorageVolumeTag("/storage/PC-E") == "E" &&
            gesher::PcStorageVolumeTag("/storage/PC-e").empty() &&
            gesher::PcStorageVolumeTag("/storage/PC-DE").empty() &&
            gesher::PcStorageVolumeTag("/sdcard/PC-D").empty(),
        "PcStorageVolumeTag");

  Check(gesher::MapPcStoragePath("/storage/PC-D/Games/../Saves/./save.dat", user_profile, &out) &&
            out == L"D:\\Saves\\save.dat",
        "/storage/PC-D normalizes . and ..");

  Check(gesher::MapPcStoragePath("/storage/PC-D/../../../Windows", user_profile, &out) &&
            out == L"D:\\Windows",
        "/storage/PC-D clamps .. at drive root");

  Check(!gesher::MapPcStoragePath("/storage/PC-USER2", user_profile, &out),
        "/storage/PC-USER2 does not match");
  Check(!gesher::MapPcStoragePath("/storage/PC-1/foo", user_profile, &out),
        "/storage/PC-1 does not match");
  Check(!gesher::MapPcStoragePath("/storage/PC-USER", nullptr, &out),
        "/storage/PC-USER fails if USERPROFILE is unset");

  std::string long_rel = "/storage/PC-D/" + std::string(270, 'x');
  Check(gesher::MapPcStoragePath(long_rel, user_profile, &out) &&
            out.rfind(L"\\\\?\\D:\\", 0) == 0,
        "Long /storage/PC-D path gets \\\\?\\ prefix");
}

void TestIsBlockedPcSystemPath() {
  const std::wstring data_root = L"D:\\GesherData";

  // Blocked Windows root directories (case-insensitive, \\?\ and / normalized).
  Check(gesher::IsBlockedPcSystemPath(L"C:\\Windows", data_root), "C:\\Windows blocked");
  Check(gesher::IsBlockedPcSystemPath(L"c:/windows/system32/cmd.exe", data_root),
        "c:/windows/system32/cmd.exe blocked");
  Check(gesher::IsBlockedPcSystemPath(L"\\\\?\\C:\\Program Files\\App\\bin.exe", data_root),
        "Program Files blocked");
  Check(gesher::IsBlockedPcSystemPath(L"D:\\Program Files (x86)\\Tool", data_root),
        "Program Files (x86) blocked");
  Check(gesher::IsBlockedPcSystemPath(L"C:\\ProgramData\\Secret", data_root),
        "ProgramData blocked");
  Check(gesher::IsBlockedPcSystemPath(L"C:\\Recovery\\img", data_root), "Recovery blocked");
  Check(gesher::IsBlockedPcSystemPath(L"D:\\$Recycle.Bin\\S-1-5", data_root),
        "$Recycle.Bin blocked");
  Check(gesher::IsBlockedPcSystemPath(L"D:\\System Volume Information\\x", data_root),
        "System Volume Information blocked");
  Check(gesher::IsBlockedPcSystemPath(L"C:\\Boot\\BCD", data_root), "Boot blocked");
  Check(gesher::IsBlockedPcSystemPath(L"C:\\EFI\\Microsoft", data_root), "EFI blocked");
  Check(gesher::IsBlockedPcSystemPath(L"C:\\PerfLogs\\log", data_root), "PerfLogs blocked");
  Check(gesher::IsBlockedPcSystemPath(L"C:\\MSOCache\\All Users", data_root), "MSOCache blocked");

  // Blocked drive-root system files.
  Check(gesher::IsBlockedPcSystemPath(L"C:\\pagefile.sys", data_root), "pagefile.sys blocked");
  Check(gesher::IsBlockedPcSystemPath(L"C:\\hiberfil.sys", data_root), "hiberfil.sys blocked");
  Check(gesher::IsBlockedPcSystemPath(L"D:\\swapfile.sys", data_root), "swapfile.sys blocked");
  Check(gesher::IsBlockedPcSystemPath(L"C:\\bootmgr", data_root), "bootmgr blocked");
  Check(gesher::IsBlockedPcSystemPath(L"C:\\BOOTNXT", data_root), "BOOTNXT blocked");
  Check(gesher::IsBlockedPcSystemPath(L"C:\\bootmgr.efi", data_root), "bootmgr.efi blocked");

  // Blocked sensitive user profile entries.
  Check(gesher::IsBlockedPcSystemPath(L"C:\\Users\\alice\\AppData\\Local\\x", data_root),
        "AppData blocked");
  Check(gesher::IsBlockedPcSystemPath(L"C:\\Users\\alice\\.ssh\\id_rsa", data_root),
        ".ssh blocked");
  Check(gesher::IsBlockedPcSystemPath(L"C:\\Users\\alice\\.gnupg\\secring.gpg", data_root),
        ".gnupg blocked");
  Check(gesher::IsBlockedPcSystemPath(L"C:\\Users\\alice\\.aws\\credentials", data_root),
        ".aws blocked");
  Check(gesher::IsBlockedPcSystemPath(L"C:\\Users\\alice\\.kube\\config", data_root),
        ".kube blocked");
  Check(gesher::IsBlockedPcSystemPath(L"C:\\Users\\alice\\.azure\\accessTokens.json", data_root),
        ".azure blocked");
  Check(gesher::IsBlockedPcSystemPath(L"C:\\Users\\alice\\NTUSER.DAT", data_root),
        "NTUSER.DAT blocked");
  Check(gesher::IsBlockedPcSystemPath(L"C:\\Users\\alice\\ntuser.dat.LOG1", data_root),
        "ntuser.dat.LOG1 blocked");

  // Blocked $ANDROID_DATA internal directories.
  Check(gesher::IsBlockedPcSystemPath(L"D:\\GesherData\\system\\pc-storage.properties", data_root),
        "ANDROID_DATA\\system blocked");
  Check(gesher::IsBlockedPcSystemPath(L"D:\\GesherData\\data\\com.other.app\\files", data_root),
        "ANDROID_DATA\\data blocked");
  Check(gesher::IsBlockedPcSystemPath(L"D:\\GesherData\\user_de\\0\\com.other.app", data_root),
        "ANDROID_DATA\\user_de blocked");
  Check(gesher::IsBlockedPcSystemPath(L"D:\\GesherData\\app\\base.apk", data_root),
        "ANDROID_DATA\\app blocked");
  Check(gesher::IsBlockedPcSystemPath(L"D:\\GesherData\\dalvik-cache\\boot.art", data_root),
        "ANDROID_DATA\\dalvik-cache blocked");
  Check(gesher::IsBlockedPcSystemPath(L"D:\\GesherData\\media\\obb\\x", data_root),
        "any other ANDROID_DATA directory blocked");
  Check(gesher::IsBlockedPcSystemPath(L"D:\\GesherData", data_root), "ANDROID_DATA itself blocked");
  Check(gesher::IsBlockedPcSystemPath(L"C:\\Users\\alice\\.android\\adbkey", data_root),
        ".android blocked");
  Check(gesher::IsBlockedPcSystemPath(L"C:\\Users\\alice\\.docker\\config.json", data_root),
        ".docker blocked");
  Check(gesher::IsBlockedPcSystemPath(L"C:\\Users\\alice\\.config\\gh\\hosts.yml", data_root),
        ".config blocked");
  Check(gesher::IsBlockedPcSystemPath(L"C:\\Users\\alice\\.git-credentials", data_root),
        ".git-credentials blocked");
  Check(gesher::IsBlockedPcSystemPath(L"C:\\Users\\alice\\_netrc", data_root), "_netrc blocked");

  // Allowed non-system paths.
  Check(!gesher::IsBlockedPcSystemPath(L"C:\\Users\\alice\\Documents\\report.pdf", data_root),
        "User Documents allowed");
  Check(!gesher::IsBlockedPcSystemPath(L"C:\\Users\\alice\\Pictures\\photo.jpg", data_root),
        "User Pictures allowed");
  Check(!gesher::IsBlockedPcSystemPath(L"D:\\Games\\save.dat", data_root),
        "D:\\Games allowed");
  Check(!gesher::IsBlockedPcSystemPath(L"E:\\Media\\song.mp3", data_root),
        "E:\\Media allowed");

  // Custom USERPROFILE outside X:\Users\<name>.
  const std::wstring custom_profile = L"D:\\Profiles\\alice";
  Check(gesher::IsBlockedPcSystemPath(L"D:\\Profiles\\alice\\AppData\\Local\\x", data_root,
                                      custom_profile),
        "Custom profile AppData blocked");
  Check(gesher::IsBlockedPcSystemPath(L"D:\\Profiles\\alice\\.ssh\\id_rsa", data_root,
                                      custom_profile),
        "Custom profile .ssh blocked");
  Check(gesher::IsBlockedPcSystemPath(L"D:\\Profiles\\alice\\.gnupg\\secring.gpg", data_root,
                                      custom_profile),
        "Custom profile .gnupg blocked");
  Check(gesher::IsBlockedPcSystemPath(L"D:\\Profiles\\alice\\.aws\\credentials", data_root,
                                      custom_profile),
        "Custom profile .aws blocked");
  Check(gesher::IsBlockedPcSystemPath(L"D:\\Profiles\\alice\\.kube\\config", data_root,
                                      custom_profile),
        "Custom profile .kube blocked");
  Check(gesher::IsBlockedPcSystemPath(L"D:\\Profiles\\alice\\.azure\\tokens.json", data_root,
                                      custom_profile),
        "Custom profile .azure blocked");
  Check(gesher::IsBlockedPcSystemPath(L"D:\\Profiles\\alice\\NTUSER.DAT", data_root,
                                      custom_profile),
        "Custom profile NTUSER.DAT blocked");
  Check(gesher::IsBlockedPcSystemPath(L"D:\\Profiles\\alice\\ntuser.dat.LOG1", data_root,
                                      custom_profile),
        "Custom profile ntuser.dat.LOG1 blocked");
  Check(!gesher::IsBlockedPcSystemPath(L"D:\\Profiles\\alice\\Documents\\report.pdf", data_root,
                                       custom_profile),
        "Custom profile Documents allowed");
  Check(!gesher::IsBlockedPcSystemPath(L"D:\\Profiles\\alice\\Documents\\AppData\\notes.txt",
                                       data_root, custom_profile),
        "Custom profile Documents\\AppData allowed");
}

// Maps a guest path as path.cc's PcStoragePath does (exposure, mapping, then
// the thread's PC-mapping note) and runs the production policy check.
bool PcAccess(const std::string& guest, const std::wstring& user_profile, gesher::AccessKind kind) {
  std::wstring mapped;
  std::string_view volume = gesher::PcStorageVolumeTag(guest);
  if (volume.empty() || !gesher::PcStorageVolumeExposed(volume) ||
      !gesher::MapPcStoragePath(guest, user_profile.c_str(), &mapped)) {
    errno = ENOENT;
    return false;
  }
  gesher::NotePcStorageMapping(mapped);
  return gesher::CheckExternalStorageAccess(mapped, kind);
}

bool Denied(bool result) { return !result && errno == EACCES; }

// The object a PC name reaches is judged by the PC rules on its handle even
// when its canonical path is no longer the one checked (a junction replaced
// between the check and the open; here, a second name of the same file inside
// $ANDROID_DATA). Needs the test directory outside the blocked places: a
// temporary directory under Users\<name>\AppData skips this check.
void CheckHandleThroughPcName(const std::wstring& data_root) {
  const std::wstring root = data_root.substr(0, data_root.find_last_of(L'\\'));
  if (root.size() < 4 || root[1] != L':' || root[2] != L'\\' ||
      gesher::IsBlockedPcSystemPath(root, L"") || !gesher::PcStorageVolumeExposed(
          std::string(1, static_cast<char>(towupper(root[0]))))) {
    printf("SKIP: handle through a PC name (test directory blocked or its drive not selected)\n");
    return;
  }
  const std::wstring visible = root + L"\\pcfiles";
  const std::wstring hidden_dir = data_root + L"\\data\\com.other.app";
  CreateDirectoryW(visible.c_str(), nullptr);
  CreateDirectoryW((data_root + L"\\data").c_str(), nullptr);
  CreateDirectoryW(hidden_dir.c_str(), nullptr);
  const std::wstring hidden = hidden_dir + L"\\secret.txt";
  const std::wstring link = visible + L"\\link.txt";
  WriteTextFile(hidden, "secret");
  DeleteFileW(link.c_str());
  Check(CreateHardLinkW(link.c_str(), hidden.c_str(), nullptr) != 0, "CreateHardLinkW");

  std::string guest = "/storage/PC-";
  guest += static_cast<char>(towupper(root[0]));
  for (size_t i = 2; i < link.size(); ++i) {
    guest += link[i] == L'\\' ? '/' : static_cast<char>(link[i]);
  }
  Check(PcAccess(guest, L"", gesher::AccessKind::kRead), "MANAGER: PC name of a visible file");
  HANDLE h = CreateFileW(hidden.c_str(), GENERIC_READ,
                         FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                         OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
  Check(h != INVALID_HANDLE_VALUE, "open the second name");
  Check(Denied(gesher::CheckExternalStorageHandle(h, gesher::AccessKind::kRead)),
        "handle on the object a PC name reaches is judged by the PC rules");
  Check(gesher::CheckExternalStorageHandle(h, gesher::AccessKind::kRead),
        "the same handle in a later descriptor-only operation keeps the ordinary policy");
  CloseHandle(h);
  DeleteFileW(link.c_str());
}

int RunChildChecks(const std::string& mode, const std::wstring& data_root,
                   const std::wstring& user_profile) {
  gesher::InitializeExternalStoragePolicy();

  wchar_t win_dir[MAX_PATH] = {};
  UINT win_len = GetWindowsDirectoryW(win_dir, MAX_PATH);
  Check(win_len > 0 && win_len < MAX_PATH, "GetWindowsDirectoryW");
  const std::wstring windows_file = std::wstring(win_dir, win_len) + L"\\win.ini";

  Check(_wcsicmp(gesher::ExternalStorageUserProfile().c_str(), user_profile.c_str()) == 0,
        "ExternalStorageUserProfile returns frozen USERPROFILE");

  // Paths not reached through /storage/PC-* keep the ordinary policy: outside
  // shared storage nothing changes, whatever the setting.
  Check(gesher::CheckExternalStorageAccess(windows_file, gesher::AccessKind::kRead),
        "non-PC Windows path keeps the ordinary policy");
  Check(gesher::CheckExternalStorageAccess(L"D:\\file.txt", gesher::AccessKind::kWrite),
        "non-PC /mnt/d path keeps the ordinary policy");
  Check(gesher::CheckExternalStorageAccess(data_root + L"\\data\\com.other.app\\a",
                                           gesher::AccessKind::kRead),
        "non-PC ANDROID_DATA path keeps the ordinary policy");
  Check(gesher::CheckExternalStorageAccess(user_profile + L"\\AppData\\x",
                                           gesher::AccessKind::kRead),
        "non-PC profile path keeps the ordinary policy");

  if (mode == "DISABLED") {
    Check(!gesher::PcStorageVolumeExposed("USER"), "DISABLED: PC-USER not exposed");
    Check(!gesher::PcStorageVolumeExposed("D"), "DISABLED: PC-D not exposed");
    Check(!PcAccess("/storage/PC-USER/Documents/doc.txt", user_profile, gesher::AccessKind::kStat) &&
              errno == ENOENT,
          "DISABLED: /storage/PC-USER does not exist");
    return 0;
  }

  Check(gesher::PcStorageVolumeExposed("USER"), "PC-USER exposed");
  Check(gesher::PcStorageVolumeExposed("D"), "selected PC-D exposed");
  Check(!gesher::PcStorageVolumeExposed("E"), "unselected PC-E not exposed");
  Check(!gesher::PcStorageVolumeExposed("d"), "lower-case volume tag not exposed");

  const std::string user_doc = "/storage/PC-USER/Documents/doc.txt";
  const std::string user_pic = "/storage/PC-USER/Pictures/photo.jpg";
  const std::string drive_file = "/storage/PC-D/Games/save.dat";
  const std::string drive_pic = "/storage/PC-D/Photos/pic.png";

  // Blocked through a PC volume for every mode, MANAGER included.
  Check(Denied(PcAccess("/storage/PC-USER/AppData/Local/secret.txt", user_profile,
                        gesher::AccessKind::kRead)),
        "PC-USER AppData blocked");
  Check(Denied(PcAccess("/storage/PC-USER/.ssh/id_rsa", user_profile, gesher::AccessKind::kRead)),
        "PC-USER .ssh blocked");
  Check(Denied(PcAccess("/storage/PC-D/Windows/win.ini", user_profile, gesher::AccessKind::kRead)),
        "PC-D Windows blocked");
  Check(Denied(PcAccess("/storage/PC-E/Other/file.txt", user_profile, gesher::AccessKind::kRead)) ||
            errno == ENOENT,
        "unselected PC-E denied");

  // A pending PC handle check applies only to the object the PC name reaches:
  // an unrelated handle (a descriptor-only operation such as futimens on
  // another file) keeps the ordinary policy, before and after it is used.
  HANDLE win = CreateFileW(windows_file.c_str(), FILE_READ_ATTRIBUTES,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                           OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
  Check(win != INVALID_HANDLE_VALUE, "open win.ini handle");
  (void)PcAccess(user_doc, user_profile, gesher::AccessKind::kStat);
  Check(gesher::CheckExternalStorageHandle(win, gesher::AccessKind::kStat),
        "unrelated handle after a PC path check keeps the ordinary policy");
  Check(gesher::CheckExternalStorageHandle(win, gesher::AccessKind::kStat),
        "ordinary handle check keeps the ordinary policy");
  CloseHandle(win);

  // A PC mapping that was never checked does not apply to the same name
  // reached without /storage/PC-* (path.cc forgets it, as for /mnt/<drive>).
  const std::wstring stale = user_profile + L"\\AppData\\stale.txt";
  gesher::NotePcStorageMapping(stale);
  gesher::ForgetPcStorageMapping(stale);
  Check(gesher::CheckExternalStorageAccess(stale, gesher::AccessKind::kRead),
        "forgotten PC mapping keeps the ordinary policy");
  gesher::NotePcStorageMapping(stale);
  Check(Denied(gesher::CheckExternalStorageAccess(stale, gesher::AccessKind::kRead)),
        "a recorded PC mapping applies the PC rules");
  Check(gesher::CheckExternalStorageAccess(stale, gesher::AccessKind::kRead),
        "a PC mapping applies to one check only");

  if (mode == "MANAGER") {
    CheckHandleThroughPcName(data_root);
    Check(PcAccess(user_doc, user_profile, gesher::AccessKind::kRead), "MANAGER: PC-USER read");
    Check(PcAccess(user_doc, user_profile, gesher::AccessKind::kWrite), "MANAGER: PC-USER write");
    Check(PcAccess(drive_file, user_profile, gesher::AccessKind::kRead), "MANAGER: PC-D read");
    Check(PcAccess(drive_file, user_profile, gesher::AccessKind::kWrite), "MANAGER: PC-D write");
  } else if (mode == "SCOPED") {
    Check(Denied(PcAccess(user_doc, user_profile, gesher::AccessKind::kRead)),
          "SCOPED: PC-USER read denied");
    Check(Denied(PcAccess(user_doc, user_profile, gesher::AccessKind::kStat)),
          "SCOPED: PC-USER stat denied");
    Check(PcAccess("/storage/PC-USER", user_profile, gesher::AccessKind::kStat),
          "SCOPED: PC-USER volume root stat allowed");
    Check(Denied(PcAccess(drive_file, user_profile, gesher::AccessKind::kRead)),
          "SCOPED: PC-D read denied");
  } else if (mode == "MEDIA_RO") {
    Check(PcAccess(user_pic, user_profile, gesher::AccessKind::kRead), "MEDIA_RO: image read");
    Check(Denied(PcAccess(user_pic, user_profile, gesher::AccessKind::kWrite)),
          "MEDIA_RO: image write denied");
    Check(Denied(PcAccess(user_doc, user_profile, gesher::AccessKind::kRead)),
          "MEDIA_RO: document read denied");
    Check(PcAccess(drive_pic, user_profile, gesher::AccessKind::kRead), "MEDIA_RO: PC-D image read");
    Check(Denied(PcAccess(drive_file, user_profile, gesher::AccessKind::kRead)),
          "MEDIA_RO: PC-D non-media read denied");
  } else {
    return 2;
  }
  return 0;
}

void SpawnAndVerifyMode(const std::wstring& exe_path, const std::string& mode, int media_mask,
                        const std::wstring& data_root, const std::wstring& user_profile,
                        const std::string& policy_mode = "") {
  std::wstring policy_path = data_root + L"\\system\\storage-policy\\com.test.pcstorage";
  const std::string& effective_policy_mode = policy_mode.empty() ? mode : policy_mode;
  std::string body = "v=1\npkg=com.test.pcstorage\nuid=10001\nmode=" + effective_policy_mode +
                     "\nmedia_mask=" + std::to_string(media_mask) + "\n";
  WriteTextFile(policy_path, body);

  SetEnvironmentVariableW(L"GESHER_APP_PACKAGE", L"com.test.pcstorage");
  SetEnvironmentVariableW(L"GESHER_UID", L"10001");
  SetEnvironmentVariableW(L"ANDROID_DATA", data_root.c_str());
  SetEnvironmentVariableW(L"USERPROFILE", user_profile.c_str());

  std::wstring cmd = L"\"" + exe_path + L"\" --child " +
                     std::wstring(mode.begin(), mode.end()) + L" \"" + data_root + L"\" \"" +
                     user_profile + L"\"";
  STARTUPINFOW si{};
  si.cb = sizeof(si);
  PROCESS_INFORMATION pi{};
  std::vector<wchar_t> cmd_buf(cmd.begin(), cmd.end());
  cmd_buf.push_back(L'\0');
  Check(CreateProcessW(exe_path.c_str(), cmd_buf.data(), nullptr, nullptr, FALSE, 0, nullptr,
                       nullptr, &si, &pi),
        "CreateProcessW for child policy test");
  WaitForSingleObject(pi.hProcess, INFINITE);
  DWORD exit_code = 1;
  GetExitCodeProcess(pi.hProcess, &exit_code);
  CloseHandle(pi.hThread);
  CloseHandle(pi.hProcess);
  Check(exit_code == 0, ("child policy test passed for mode " + mode).c_str());
}

void TestCheckExternalStorageAccess() {
  wchar_t tmp[MAX_PATH];
  DWORD n = GetTempPathW(MAX_PATH, tmp);
  Check(n > 0 && n < MAX_PATH, "GetTempPathW");
  std::wstring root = std::wstring(tmp) + L"gesher_pc_storage_test_" +
                      std::to_wstring(GetCurrentProcessId());
  std::wstring data_root = root + L"\\android_data";
  std::wstring user_profile = L"C:\\Users\\gesher_test_user";

  CreateDirectoryW(root.c_str(), nullptr);
  CreateDirectoryW(data_root.c_str(), nullptr);
  CreateDirectoryW((data_root + L"\\system").c_str(), nullptr);
  CreateDirectoryW((data_root + L"\\system\\storage-policy").c_str(), nullptr);
  CreateDirectoryW((data_root + L"\\media").c_str(), nullptr);
  CreateDirectoryW((data_root + L"\\media\\0").c_str(), nullptr);

  // D (the drive the checks name) and the test directory's drive.
  std::string drives = "pc_storage_enabled=true\npc_drives=D";
  if (root.size() > 2 && root[1] == L':' && towupper(root[0]) != L'D' && towupper(root[0]) != L'E') {
    drives += ',';
    drives += static_cast<char>(towupper(root[0]));
  }
  WriteTextFile(data_root + L"\\system\\pc-storage.properties", drives + "\n");

  wchar_t exe_path[MAX_PATH];
  DWORD exe_len = GetModuleFileNameW(nullptr, exe_path, MAX_PATH);
  Check(exe_len > 0 && exe_len < MAX_PATH, "GetModuleFileNameW");

  SpawnAndVerifyMode(exe_path, "MANAGER", 0, data_root, user_profile);
  SpawnAndVerifyMode(exe_path, "SCOPED", 0, data_root, user_profile);
  SpawnAndVerifyMode(exe_path, "MEDIA_RO", 1, data_root, user_profile);

  // When pc_storage_enabled=false, no PC volume exists, even for MANAGER.
  WriteTextFile(data_root + L"\\system\\pc-storage.properties",
                "pc_storage_enabled=false\npc_drives=D\n");
  SpawnAndVerifyMode(exe_path, "DISABLED", 0, data_root, user_profile, "MANAGER");

  // When pc-storage.properties is missing, no PC volume exists either.
  DeleteFileW((data_root + L"\\system\\pc-storage.properties").c_str());
  SpawnAndVerifyMode(exe_path, "DISABLED", 0, data_root, user_profile, "MANAGER");

  RemoveTree(root);
}

}  // namespace

int main(int argc, char** argv) {
  try {
    if (argc == 5 && strcmp(argv[1], "--child") == 0) {
      auto widen_arg = [](const char* s) {
        int n = MultiByteToWideChar(CP_UTF8, 0, s, -1, nullptr, 0);
        std::wstring w(n > 0 ? n - 1 : 0, L'\0');
        if (n > 0) MultiByteToWideChar(CP_UTF8, 0, s, -1, w.data(), n);
        return w;
      };
      return RunChildChecks(argv[2], widen_arg(argv[3]), widen_arg(argv[4]));
    }
    TestMapPcStoragePath();
    TestIsBlockedPcSystemPath();
    TestCheckExternalStorageAccess();
    printf("PASS: %d checks\n", g_checks);
    return 0;
  } catch (const std::exception& e) {
    fprintf(stderr, "Exception: %s\n", e.what());
    return 1;
  }
}
