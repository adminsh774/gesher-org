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

// The volume of a /storage/PC-USER[/...] or /storage/PC-<X>[/...] path ("USER"
// or the drive letter), empty for any other path. Volume names are case
// sensitive, as Android's paths and the system server's StorageVolumes are:
// only upper-case drive letters name a PC volume.
inline std::string_view PcStorageVolumeTag(std::string_view path) {
  constexpr std::string_view kPrefix = "/storage/PC-";
  if (!path.starts_with(kPrefix)) return {};
  std::string_view rest = path.substr(kPrefix.size());
  std::string_view tag = rest.substr(0, rest.find('/'));
  if (tag == "USER") return tag;
  if (tag.size() == 1 && tag[0] >= 'A' && tag[0] <= 'Z') return tag;
  return {};
}

// Maps /storage/PC-USER[/<rest>] -> %USERPROFILE%[\<rest>] and
// /storage/PC-<X>[/<rest>] -> <X>:\[<rest>] with traversal clamped,
// reserved names encoded, and long-path prefixing applied. It does not decide
// whether the volume is exposed (PcStorageVolumeExposed, storage_policy.h).
inline bool MapPcStoragePath(std::string_view path, const wchar_t* user_profile,
                             std::wstring* windows) {
  std::string_view tag = PcStorageVolumeTag(path);
  if (tag.empty()) return false;
  std::string_view rest = path.substr(std::string_view("/storage/PC-").size() + tag.size());
  if (tag == "USER") {
    if (user_profile == nullptr || user_profile[0] == L'\0') return false;
    *windows = ClampPcRelativePath(user_profile, rest);
  } else {
    std::wstring base(1, static_cast<wchar_t>(tag[0]));
    base += L":\\";
    *windows = ClampPcRelativePath(std::move(base), rest);
  }
  LengthenWindowsPath(windows);
  return true;
}

}  // namespace gesher
