# PC Non-System Storage Access

Gesher can expose non-system Windows user folders and selected PC drives to Android
applications that hold storage access, while keeping Windows system and sensitive
directories blocked.

## Configuration (`data/system/pc-storage.properties`)

Settings are stored in `<data>/system/pc-storage.properties` and managed from the
**PC Storage** card in the Control Center (`tools/package/gesher-control-panel.ps1`):

| Key | Format | Default | Description |
| --- | --- | --- | --- |
| `pc_storage_enabled` | `true` \| `false` | `false` | Enables or disables exposing PC non-system storage to Android apps. |
| `pc_drives` | Comma-separated drive letters (e.g. `D,E`) | Empty | Pre-selected Windows fixed or removable drive letters to expose as `/storage/PC-<DRIVE>`. |

The Control Center writes updates atomically via a `.tmp` sibling file and
`Move-Item -Force` whenever `pc_storage_enabled` or any drive checkbox is toggled.

## Exposed Storage Volumes

When `pc_storage_enabled=true`:

- **`/storage/PC-USER`**: Exposes the Windows user profile's non-system folders
  (such as `Documents`, `Pictures`, `Music`, `Videos`, and `Downloads`).
- **`/storage/PC-<DRIVE>`**: Exposes each drive letter listed in `pc_drives`
  (for example, `D` becomes `/storage/PC-D`, `E` becomes `/storage/PC-E`).

## Always-Blocked System and Sensitive Paths

Even when PC storage access is enabled or a drive (such as `C:`) is selected,
Windows system and sensitive locations are always blocked from Android access,
including:

- `Windows`
- `Program Files` and `Program Files (x86)`
- `ProgramData`
- in the user profile (and in `<drive>:\Users\<name>`): `AppData`, `.ssh`,
  `.gnupg`, `.aws`, `.kube`, `.azure`, `.android`, `.docker`, `.config`,
  `.git-credentials`, `.netrc`, `_netrc` and `ntuser.dat*`
- `$Recycle.Bin`, `System Volume Information`, `Recovery`, `Boot`, `EFI`,
  `PerfLogs`, `MSOCache`, and the drive-root files `pagefile.sys`,
  `hiberfil.sys`, `swapfile.sys`, `bootmgr`, `BOOTNXT` and `bootmgr.efi`
- Gesher's data directory (`$ANDROID_DATA`) apart from shared storage and the
  app's own private directories; `$ANDROID_ROOT` is read-only

This list is not exhaustive protection. Other files in the profile and on a
selected drive stay writable to an app with all-files access (MANAGER or
LEGACY_RW), including files that Windows programs run or trust, such as scripts,
shortcuts, `Documents\WindowsPowerShell` profiles, `.gitconfig` or `.bashrc`.
Turn the setting on only for apps you trust with your Windows account's files.
