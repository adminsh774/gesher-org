// gesher-base: external storage path access policy (scoped storage &
// MANAGE_EXTERNAL_STORAGE enforcement).
#pragma once

#include <string>
#if !defined(__APPLE__)
#include <windows.h>
#endif
#include "../include/gesher/storage_policy.h"

namespace gesher {

enum class AccessKind {
  kStat,   // existence / metadata check (stat, lstat, fstatat, access(F_OK), realpath)
  kRead,   // read / list / readlink (O_RDONLY, opendir, readlink, access(R_OK|X_OK), chdir)
  kWrite,  // create / modify / delete (O_WRONLY/O_RDWR/O_CREAT/O_TRUNC/O_APPEND, mkdir, rmdir, unlink, rename, chmod, link, symlink, utimensat, access(W_OK))
};

// Checks whether the current process (identified at trusted launch) is
// allowed to perform `kind` on `host_path`.
// Returns true if allowed; returns false and sets errno = EACCES if denied.
bool CheckExternalStorageAccess(const StorageHostPath& host_path, AccessKind kind);

// Authorize the actual opened object, without reopening a mutable pathname.
// Use before a handle-based operation can read or change external storage.
#if defined(__APPLE__)
bool CheckExternalStorageHandle(int fd, AccessKind kind);
#else
bool CheckExternalStorageHandle(HANDLE handle, AccessKind kind);
#endif

}  // namespace gesher
