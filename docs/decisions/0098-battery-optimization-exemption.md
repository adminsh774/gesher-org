# 0098: Battery optimization exemptions, decided in the Control Center

Status: proposed, 2026-11-28. Extends ADR 0087 (Settings screens and special access).

## Context

Aurora Store 4.8.4 (`com.aurora.store`, its onboarding `PermissionProvider`) offers
"Background downloads": it opens `Settings.ACTION_REQUEST_IGNORE_BATTERY_OPTIMIZATIONS` for
`package:com.aurora.store` and reads `PowerManager.isIgnoringBatteryOptimizations` back.
Its update worker installs updates in the background only when that answers true.
`SettingsIntents` already sent the request to the app's details in the Control Center,
but there was no switch, and `DeviceIdleController` answered false for every package, so
the user could not grant it.

Android 16 sources (android-16.0.0_r4):

- `PowerManager.isIgnoringBatteryOptimizations` is
  `PowerExemptionManager.isAllowListed(pkg, true)`, i.e.
  `IDeviceIdleController.isPowerSaveWhitelistApp`.
- Settings' `RequestIgnoreBatteryOptimizations` asks the user for an app that holds
  REQUEST_IGNORE_BATTERY_OPTIMIZATIONS, writes the user allowlist (`BatteryOptimizeUtils`
  MODE_UNRESTRICTED) and sets no activity result.
- The user allowlist is keyed by package name, survives updates and is removed on a
  non-replacing `ACTION_PACKAGE_REMOVED`. Changes broadcast
  `ACTION_POWER_SAVE_WHITELIST_CHANGED` to registered receivers. Package-name queries
  are filtered by the caller's package visibility (`filterAppAccess`); app id arrays are
  not.
- `AlarmManagerService.isExemptFromExactAlarmPermissionNoLock` exempts allowlisted app ids
  (`isAppOnWhitelist`) from the exact-alarm permission, and Settings hides their
  "Alarms & reminders" switch.
- Writes require DEVICE_POWER.

## Decision

1. **A Control Center switch that is not an app-op.** `SpecialAccess` gains
   `settings:ignore_battery_optimizations`, shown for an app requesting
   REQUEST_IGNORE_BATTERY_OPTIMIZATIONS (or already allowlisted, so the user can undo it).
   It uses the existing host-shell-only `special-access` command, rows, panel dialog and
   visit flow. As in Android 16, the request answers no RESULT_OK: the app reads its state
   back when the details close.
2. **The user power allowlist** (`PowerAllowlist`): on puts the installation on the list.
   `DeviceIdleController` reports it through the membership checks, the user and full
   lists and the app id arrays; registered receivers hear
   `ACTION_POWER_SAVE_WHITELIST_CHANGED`; `ExactAlarmAccess.exempt` covers the member's app
   id. There is no system or temporary allowlist. Apps still cannot write the allowlist.
3. **What it does not claim.** A PC applies no Doze, App Standby or background restriction,
   so an app's background work already runs. The switch changes what Android ties to the
   allowlist and nothing is reported that does not hold.
4. **Storage** (`PackageChoiceStore`): rows bound to the installation's enabled-state
   owner, so an update keeps the choice and an uninstall drops it: the uninstall's
   capability revocation removes the row before the removal commits and reports
   `ACTION_POWER_SAVE_WHITELIST_CHANGED` for a member, and a reinstall's new owner never
   matches an old row. A package that is only absent (skipped at boot) keeps its row.
   Writes accept only the host shell or the server as the caller. Commits are atomic and
   synced; an unreadable file grants nothing; standalone in-process services keep the
   choice in memory only.

## Consequences

- Aurora Store's "Background downloads" can be granted and revoked from its own permission
  screen, and its automatic update follows the user's choice.
- An allowlisted app may schedule exact alarms without SCHEDULE_EXACT_ALARM, as on Android;
  its exact-alarm request screen is not editable while it is a member.
- Not in this change: Settings' "Open by default" switch for app links (Aurora's second
  missing permission). PR #668 adds domain verification records and Android 12+ link
  resolution without a Control Center screen; the user's switch can be added on top of it.

## Verification

- `tools/test_package_choice_store.py`: the production store over real files (round trips,
  rejected and failed writes leave file and memory unchanged, damaged files grant nothing).
- `BatteryOptimizationAccessTest` (tests/dex-services, track 94): real PM, SpecialAccess and
  DeviceIdleController read through Android's `PowerExemptionManager` over generated Binder
  parcels; exact-alarm exemption, refused app writes, stale package generations and
  persistence bound to the installation.
- `ControlPanelSpecialAccessChecks.ps1`: the panel's label, row parsing and validation.
- Not run by the author: the Windows/ART tracks (CI) and a manual check with Aurora Store.
