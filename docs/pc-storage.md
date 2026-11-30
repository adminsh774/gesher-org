# PC storage volumes

Gesher can expose the Windows user folder and selected PC drives to Android
applications as additional storage volumes. This is a maintainer-approved
capability behind an explicit Control Center setting that is off by default
(maintainer decision, issue #702 / PR #719; see the examples in
[CONTRIBUTING.md](../CONTRIBUTING.md)).

## Configuration (`data/system/pc-storage.properties`)

Settings are stored in `<data>/system/pc-storage.properties` and managed from the
**PC Storage** card in the Control Center (`tools/package/gesher-control-panel.ps1`):

| Key | Format | Default | Description |
| --- | --- | --- | --- |
| `pc_storage_enabled` | `true` \| `false` | `false` | Exposes the PC volumes below. |
| `pc_drives` | Comma-separated drive letters (e.g. `D,E`) | Empty | Windows drives to expose as `/storage/PC-<DRIVE>`. The Control Center offers fixed and removable drives. |

The Control Center writes the file atomically (a `.tmp` sibling, then
`Move-Item -Force`) whenever the setting or a drive checkbox changes. The system
server and the native policy read it again when it changes; no restart is needed.

## Volumes

When `pc_storage_enabled=true`, `StorageManager.getStorageVolumes()` and
`StorageService.getVolumes()` list, after the primary shared storage:

- **`/storage/PC-USER`**, "PC User Files": the Windows user profile
  (`%USERPROFILE%`).
- **`/storage/PC-<DRIVE>`**, "PC Drive (<DRIVE>:)": each drive in `pc_drives`
  (for example `/storage/PC-D` for `D:`).

These are Gesher's PC volumes: public, non-primary, non-emulated volumes reported
as removable (Android has no other kind of secondary volume), whose UUID is the
volume name (`PC-USER`, `PC-D`). Volume names are case-sensitive: `/storage/PC-d`
is not a volume. When the setting is off, or a drive is not selected, its
`/storage/PC-*` path does not exist (`ENOENT`).

## Access rules

Only accesses made through a `/storage/PC-*` path follow these rules. Every
other path, including `/mnt/<drive>` (ADR 0045), UNC paths and Gesher's runtime
files, keeps its existing behaviour.

- The app's storage access applies as on shared storage: all-files access
  (`MANAGE_EXTERNAL_STORAGE`) and legacy write access may read and write;
  legacy read access may read; `READ_MEDIA_*` may read media files of the
  granted kinds; a scoped app may only see the volume's root.
- Each access is judged on the object actually reached: a junction or symbolic
  link inside a PC volume is checked where it leads, both before opening and on
  the opened handle.
- Always blocked, even with all-files access and even when the Windows drive is
  selected:
  - `Windows`, `Program Files`, `Program Files (x86)`, `ProgramData`
  - in the user profile (and in `<drive>:\Users\<name>`): `AppData`, `.ssh`,
    `.gnupg`, `.aws`, `.kube`, `.azure`, `.android`, `.docker`, `.config`,
    `.git-credentials`, `.netrc`, `_netrc` and `ntuser.dat*`
  - `$Recycle.Bin`, `System Volume Information`, `Recovery`, `Boot`, `EFI`,
    `PerfLogs`, `MSOCache`, and the drive-root files `pagefile.sys`,
    `hiberfil.sys`, `swapfile.sys`, `bootmgr`, `BOOTNXT` and `bootmgr.efi`
  - Gesher's data directory (`$ANDROID_DATA`, apart from shared storage and the
    app's own private directories), its install directory, `$ANDROID_ROOT`, the
    ART, ICU and time-zone roots and the logs directory

This list is not complete protection. Other files in the profile and on a
selected drive stay writable to an app with all-files access, including files
that Windows programs run or trust: scripts, shortcuts, programs in Downloads,
`Documents\WindowsPowerShell` profiles, `.gitconfig` or `.bashrc`. Turn the
setting on only if you trust the apps that have all-files access with your
Windows account's files.

## Limits

- `StorageService.mkdirs` refuses `Android/data/<package>` on the PC volumes, so
  `getExternalFilesDirs()` and similar give no usable directory for them.
- The PC volumes are not added to MediaStore's indexing by this change.
- The check that carries a PC access to its handle is per thread and per
  operation, and applies once, to a handle on the object the `/storage/PC-*`
  name reaches; an operation whose path was not reached through
  `/storage/PC-*` (a `/mnt/<drive>` name, a descriptor-only call on another
  file) keeps the existing policy.
- A name relative to a current directory or directory descriptor inside a PC
  volume is resolved as the Windows path it reaches and keeps the existing
  policy for such paths, as `/mnt/<drive>` does.
