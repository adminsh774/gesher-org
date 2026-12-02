// Trusted process bootstrap for Android external-storage authorization.
#pragma once

#include <string>
#include <string_view>
#include <vector>

namespace gesher {

// Host paths are wide on Windows, narrow on Darwin.
#if defined(__APPLE__)
using StorageHostPath = std::string;
#else
using StorageHostPath = std::wstring;
#endif

// Call before ART/ELF application code or constructors can change environ.
// The immutable identity is shared by all gesher_posix copies in the process.
void InitializeExternalStoragePolicy();

// App aliases and policy checks use the same frozen launch data directory.
// System tools without an app identity retain their ordinary environment.
StorageHostPath ExternalStorageDataRoot();

// App aliases and policy checks use the same frozen launch user profile.
// System tools without an app identity retain their ordinary environment.
StorageHostPath ExternalStorageUserProfile();

// An application's ProcessBuilder/exec environment cannot change the child's
// storage identity. A trusted system process can still launch new identities.
#if defined(__APPLE__)
// The child environment as NAME=value entries: the identity entries of
// `envp` (or environ when null) replaced by the frozen identity.
std::vector<std::string> ExternalStorageChildEnvironment(char* const* envp);
#else
std::wstring ExternalStorageChildEnvironment(const wchar_t* environment);
#endif

// True when the PC storage setting is on and `volume` ("USER", or a volume
// listed in the PC storage config) is exposed as /storage/PC-<volume>.
bool PcStorageVolumeExposed(std::string_view volume);

// Records that `windows_path` was mapped from a /storage/PC-* path on this
// thread: the next policy check of that name applies the PC storage rules
// (docs/pc-storage.md). Other paths keep the ordinary policy.
void NotePcStorageMapping(const StorageHostPath& host_path);

// Records that `windows_path` was just mapped from a path other than
// /storage/PC-*: a stale PC mapping of the same name no longer applies.
void ForgetPcStorageMapping(const StorageHostPath& host_path);

// Returns true if `canon_path` is a blocked host system path or
// internal $ANDROID_DATA path that applications may never access.
bool IsBlockedPcSystemPath(const StorageHostPath& canon_path, const StorageHostPath& data_root);
bool IsBlockedPcSystemPath(const StorageHostPath& canon_path, const StorageHostPath& data_root,
                           const StorageHostPath& user_profile);

}  // namespace gesher
