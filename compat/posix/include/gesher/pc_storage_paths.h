// PC non-system storage path mapping (/storage/PC-USER and /storage/PC-<X>).
#pragma once

#include <windows.h>

#include <string>
#include <string_view>
#include <vector>

#include "reserved_names.h"

namespace gesher {
namespace detail {

inline std::wstring Utf8ToWide(std::string_view utf8) {
  if (utf8.empty()) return {};
  int n = MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), nullptr, 0);
  if (n <= 0) return {};
  std::wstring out(n, L'\0');
  MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), out.data(), n);
  return out;
}

inline bool IsAsciiDriveLetter(char c) {
  return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z');
}

inline bool IsWideDriveLetter(wchar_t c) {
  return (c >= L'A' && c <= L'Z') || (c >= L'a' && c <= L'z');
}

}  // namespace detail

// Normalizes `base` to Windows backslashes, appends `suffix` with '.' and '..'
// clamped so traversal cannot escape `base`, and encodes Windows-reserved
// filename characters via reserved_names::Encode.
inline std::wstring ClampPcRelativePath(std::wstring base, std::string_view suffix) {
  for (wchar_t& c : base) {
    if (c == L'/') c = L'\\';
  }
  while (!base.empty() && base.back() == L'\\') {
    if (base.size() == 3 && detail::IsWideDriveLetter(base[0]) && base[1] == L':') break;
    base.pop_back();
  }
  if (base.size() == 2 && detail::IsWideDriveLetter(base[0]) && base[1] == L':') {
    base.push_back(L'\\');
  }

  std::vector<std::string_view> parts;
  while (!suffix.empty()) {
    size_t sep = suffix.find_first_of("/\\");
    std::string_view part =
        sep == std::string_view::npos ? suffix : suffix.substr(0, sep);
    suffix.remove_prefix(sep == std::string_view::npos ? suffix.size() : sep + 1);
    if (part.empty() || part == ".") continue;
    if (part == "..") {
      if (!parts.empty()) parts.pop_back();
      continue;
    }
    parts.push_back(part);
  }

  std::wstring out = std::move(base);
  for (std::string_view part : parts) {
    if (!out.empty() && out.back() != L'\\') out.push_back(L'\\');
    out.append(detail::Utf8ToWide(part));
  }
  reserved_names::Encode(&out);
  return out;
}

// Converts `path` to \\?\ form when it approaches or exceeds MAX_PATH.
inline void LengthenWindowsPath(std::wstring* path) {
  if (path->rfind(L"\\\\?\\", 0) == 0) return;
  const bool drive_absolute =
      path->size() >= 3 && detail::IsWideDriveLetter((*path)[0]) && (*path)[1] == L':' &&
      ((*path)[2] == L'\\' || (*path)[2] == L'/');
  const bool unc_absolute = path->rfind(L"\\\\", 0) == 0 || path->rfind(L"//", 0) == 0;
  if (path->size() < MAX_PATH - 12 && (drive_absolute || unc_absolute)) return;
  DWORD n = GetFullPathNameW(path->c_str(), 0, nullptr, nullptr);
  if (n == 0 || (path->size() < MAX_PATH - 12 && n <= MAX_PATH - 12)) return;
  std::wstring full(n, L'\0');
  n = GetFullPathNameW(path->c_str(), n, full.data(), nullptr);
  if (n == 0 || n >= full.size()) return;
  full.resize(n);
  *path = full.rfind(L"\\\\", 0) == 0 ? L"\\\\?\\UNC\\" + full.substr(2) : L"\\\\?\\" + full;
}

// Maps /storage/PC-USER[/<rest>] -> %USERPROFILE%[\<rest>] and
// /storage/PC-<X>[/<rest>] -> <X>:\[<rest>] with traversal clamped,
// reserved names encoded, and long-path prefixing applied.
inline bool MapPcStoragePath(std::string_view path, const wchar_t* user_profile,
                             std::wstring* windows) {
  constexpr std::string_view kUserPrefix = "/storage/PC-USER";
  if (path.starts_with(kUserPrefix) &&
      (path.size() == kUserPrefix.size() || path[kUserPrefix.size()] == '/')) {
    if (user_profile == nullptr || user_profile[0] == L'\0') return false;
    *windows = ClampPcRelativePath(user_profile, path.substr(kUserPrefix.size()));
    LengthenWindowsPath(windows);
    return true;
  }

  constexpr std::string_view kDrivePrefix = "/storage/PC-";
  if (path.size() >= kDrivePrefix.size() + 1 && path.starts_with(kDrivePrefix)) {
    char drive = path[kDrivePrefix.size()];
    if (detail::IsAsciiDriveLetter(drive) &&
        (path.size() == kDrivePrefix.size() + 1 || path[kDrivePrefix.size() + 1] == '/')) {
      wchar_t upper = static_cast<wchar_t>(
          drive >= 'a' && drive <= 'z' ? drive - 'a' + 'A' : drive);
      std::wstring base(1, upper);
      base += L":\\";
      *windows = ClampPcRelativePath(std::move(base), path.substr(kDrivePrefix.size() + 1));
      LengthenWindowsPath(windows);
      return true;
    }
  }

  return false;
}

}  // namespace gesher
