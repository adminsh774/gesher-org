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

  Check(gesher::MapPcStoragePath("/storage/PC-d/", user_profile, &out) && out == L"D:\\",
        "/storage/PC-d/ maps to D:\\");

  Check(gesher::MapPcStoragePath("/storage/PC-d/Games/../Saves/./save.dat", user_profile, &out) &&
            out == L"D:\\Saves\\save.dat",
        "/storage/PC-d normalizes . and ..");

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

int RunChildChecks(const std::string& mode, const std::wstring& data_root,
                   const std::wstring& user_profile) {
  gesher::InitializeExternalStoragePolicy();

  const std::wstring user_doc = user_profile + L"\\Documents\\doc.txt";
  const std::wstring user_pic = user_profile + L"\\Pictures\\photo.jpg";
  const std::wstring user_appdata = user_profile + L"\\AppData\\Local\\secret.txt";
  const std::wstring allowed_drive_file = L"D:\\Games\\save.dat";
  const std::wstring allowed_drive_pic = L"D:\\Photos\\pic.png";
  const std::wstring disallowed_drive_file = L"E:\\Other\\file.txt";
  const std::wstring windows_file = L"C:\\Windows\\win.ini";
  const std::wstring own_private = data_root + L"\\data\\com.test.pcstorage\\files\\a.txt";
  const std::wstring other_private = data_root + L"\\data\\com.other.app\\files\\a.txt";
  const std::wstring sys_prop = data_root + L"\\system\\pc-storage.properties";
  const std::wstring app_apk = data_root + L"\\app\\base.apk";
  const std::wstring dalvik_art = data_root + L"\\dalvik-cache\\boot.art";
  // Outside %TEMP% (which the policy admits on its own); never created.
  const std::wstring android_root_prop = L"C:\\gesher_pc_storage_test_root\\system\\build.prop";
  wchar_t win_dir[MAX_PATH] = {};
  UINT win_len = GetWindowsDirectoryW(win_dir, MAX_PATH);
  Check(win_len > 0 && win_len < MAX_PATH, "GetWindowsDirectoryW");
  const std::wstring system_font = std::wstring(win_dir, win_len) + L"\\Fonts\\arial.ttf";

  Check(_wcsicmp(gesher::ExternalStorageUserProfile().c_str(), user_profile.c_str()) == 0,
        "ExternalStorageUserProfile returns frozen USERPROFILE");

  // Always allowed for own private data; always blocked for system/other-app paths.
  Check(gesher::CheckExternalStorageAccess(own_private, gesher::AccessKind::kWrite),
        "app own private data allowed");
  Check(!gesher::CheckExternalStorageAccess(other_private, gesher::AccessKind::kRead) &&
            errno == EACCES,
        "other app private data blocked");
  Check(!gesher::CheckExternalStorageAccess(sys_prop, gesher::AccessKind::kRead) &&
            errno == EACCES,
        "ANDROID_DATA\\system blocked");
  Check(!gesher::CheckExternalStorageAccess(windows_file, gesher::AccessKind::kRead) &&
            errno == EACCES,
        "C:\\Windows blocked");
  Check(!gesher::CheckExternalStorageAccess(user_appdata, gesher::AccessKind::kRead) &&
            errno == EACCES,
        "AppData blocked");

  // Read/stat allowed for app APKs, dalvik-cache, and SystemRoot\Fonts; writes denied.
  Check(gesher::CheckExternalStorageAccess(app_apk, gesher::AccessKind::kRead),
        "ANDROID_DATA\\app read allowed");
  Check(gesher::CheckExternalStorageAccess(app_apk, gesher::AccessKind::kStat),
        "ANDROID_DATA\\app stat allowed");
  Check(!gesher::CheckExternalStorageAccess(app_apk, gesher::AccessKind::kWrite) &&
            errno == EACCES,
        "ANDROID_DATA\\app write denied");
  Check(gesher::CheckExternalStorageAccess(dalvik_art, gesher::AccessKind::kRead),
        "ANDROID_DATA\\dalvik-cache read allowed");
  Check(!gesher::CheckExternalStorageAccess(dalvik_art, gesher::AccessKind::kWrite) &&
            errno == EACCES,
        "ANDROID_DATA\\dalvik-cache write denied");
  Check(gesher::CheckExternalStorageAccess(system_font, gesher::AccessKind::kRead),
        "SystemRoot\\Fonts read allowed");
  Check(gesher::CheckExternalStorageAccess(system_font, gesher::AccessKind::kStat),
        "SystemRoot\\Fonts stat allowed");
  Check(!gesher::CheckExternalStorageAccess(system_font, gesher::AccessKind::kWrite) &&
            errno == EACCES,
        "SystemRoot\\Fonts write denied");
  Check(gesher::CheckExternalStorageAccess(android_root_prop, gesher::AccessKind::kRead),
        "ANDROID_ROOT read allowed");
  Check(!gesher::CheckExternalStorageAccess(android_root_prop, gesher::AccessKind::kWrite) &&
            errno == EACCES,
        "ANDROID_ROOT write denied");

  if (mode == "DISABLED") {
    std::wstring mapped_user;
    std::wstring mapped_drive;
    Check(gesher::MapPcStoragePath("/storage/PC-USER/Documents/doc.txt", user_profile.c_str(),
                                   &mapped_user),
          "MapPcStoragePath /storage/PC-USER");
    Check(gesher::MapPcStoragePath("/storage/PC-D/file.txt", user_profile.c_str(), &mapped_drive),
          "MapPcStoragePath /storage/PC-D");
    Check(!gesher::CheckExternalStorageAccess(mapped_user, gesher::AccessKind::kRead) &&
              errno == EACCES,
          "DISABLED: /storage/PC-USER denied even for MANAGER");
    Check(!gesher::CheckExternalStorageAccess(mapped_drive, gesher::AccessKind::kRead) &&
              errno == EACCES,
          "DISABLED: /storage/PC-D denied even for MANAGER");
    Check(!gesher::CheckExternalStorageAccess(L"D:\\file.txt", gesher::AccessKind::kRead) &&
              errno == EACCES,
          "DISABLED: D:\\file.txt denied even for MANAGER");
    return 0;
  }

  if (mode == "MANAGER") {
    Check(gesher::CheckExternalStorageAccess(user_doc, gesher::AccessKind::kRead),
          "MANAGER: USERPROFILE doc read allowed");
    Check(gesher::CheckExternalStorageAccess(user_doc, gesher::AccessKind::kWrite),
          "MANAGER: USERPROFILE doc write allowed");
    Check(gesher::CheckExternalStorageAccess(allowed_drive_file, gesher::AccessKind::kRead),
          "MANAGER: D: drive read allowed");
    Check(gesher::CheckExternalStorageAccess(allowed_drive_file, gesher::AccessKind::kWrite),
          "MANAGER: D: drive write allowed");
    Check(!gesher::CheckExternalStorageAccess(disallowed_drive_file, gesher::AccessKind::kRead) &&
              errno == EACCES,
          "MANAGER: E: drive (not in pc_drives) denied");
  } else if (mode == "SCOPED") {
    Check(!gesher::CheckExternalStorageAccess(user_doc, gesher::AccessKind::kRead) &&
              errno == EACCES,
          "SCOPED: USERPROFILE doc read denied");
    Check(!gesher::CheckExternalStorageAccess(user_doc, gesher::AccessKind::kStat) &&
              errno == EACCES,
          "SCOPED: USERPROFILE doc stat denied");
    Check(!gesher::CheckExternalStorageAccess(allowed_drive_file, gesher::AccessKind::kRead) &&
              errno == EACCES,
          "SCOPED: D: drive read denied");
  } else if (mode == "MEDIA_RO") {
    Check(gesher::CheckExternalStorageAccess(user_pic, gesher::AccessKind::kRead),
          "MEDIA_RO: USERPROFILE image read allowed");
    Check(!gesher::CheckExternalStorageAccess(user_pic, gesher::AccessKind::kWrite) &&
              errno == EACCES,
          "MEDIA_RO: USERPROFILE image write denied");
    Check(!gesher::CheckExternalStorageAccess(user_doc, gesher::AccessKind::kRead) &&
              errno == EACCES,
          "MEDIA_RO: USERPROFILE non-media doc read denied");
    Check(gesher::CheckExternalStorageAccess(allowed_drive_pic, gesher::AccessKind::kRead),
          "MEDIA_RO: D: image read allowed");
    Check(!gesher::CheckExternalStorageAccess(allowed_drive_file, gesher::AccessKind::kRead) &&
              errno == EACCES,
          "MEDIA_RO: D: non-media file read denied");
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
  SetEnvironmentVariableW(L"ANDROID_ROOT", L"C:\\gesher_pc_storage_test_root\\system");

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

  WriteTextFile(data_root + L"\\system\\pc-storage.properties",
                "pc_storage_enabled=true\npc_drives=D\n");

  wchar_t exe_path[MAX_PATH];
  DWORD exe_len = GetModuleFileNameW(nullptr, exe_path, MAX_PATH);
  Check(exe_len > 0 && exe_len < MAX_PATH, "GetModuleFileNameW");

  SpawnAndVerifyMode(exe_path, "MANAGER", 0, data_root, user_profile);
  SpawnAndVerifyMode(exe_path, "SCOPED", 0, data_root, user_profile);
  SpawnAndVerifyMode(exe_path, "MEDIA_RO", 1, data_root, user_profile);

  // When pc_storage_enabled=false, even MANAGER is denied PC storage.
  WriteTextFile(data_root + L"\\system\\pc-storage.properties",
                "pc_storage_enabled=false\npc_drives=D\n");
  SpawnAndVerifyMode(exe_path, "DISABLED", 0, data_root, user_profile, "MANAGER");

  // When pc-storage.properties is missing, even MANAGER is denied PC storage.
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
