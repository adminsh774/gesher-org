# App Widgets

Design: [ADR 0098](decisions/0098-app-widgets-gesher-widgets-host.md). Roadmap: issue #56,
row A04. Maintainer decision (2026-11-29): implement App Widgets.

Android apps that provide widgets (an `AppWidgetProvider` receiver with
`android.appwidget.provider` metadata) can have them placed and used on the Windows
desktop. Gesher declares `android.software.app_widgets` again: `AppWidgetManager`
exists for every app, finds the installed providers and binds, updates and removes
widgets for hosts.

## Pieces

| Piece | Where |
| --- | --- |
| `appwidget` service (IAppWidgetService) | `app/java/com/gesher/server/AppWidgetService.java`, registered in `Services.java` |
| Gesher Widgets, the device's host | `app/gesher-widgets` (`com.gesher.widgets`), installed at every device start by `WidgetHostApp.java` |
| Configuration completion | `ActivityTaskManagerService.onActivityEnded` (the configure activity ending) |
| Feature | `PackageManagerService.FEATURES` (`FEATURE_APP_WIDGETS`) |
| Tests | `tests/dex-services/com/gesher/server/AppWidgetServiceRuntimeTest.java` (track 99), `tests/apps/widgetapp` + `tests/apps/widgethost` + `WidgetBindGrantSetup` (track 50, on the device) |

## What apps see

- **Providers** are the enabled receivers that handle `ACTION_APPWIDGET_UPDATE` and carry
  `android.appwidget.provider` metadata. The service parses the `<appwidget-provider>`
  XML from the provider's own APK resources, as AppWidgetServiceImpl does (dimensions stay
  raw complex values; `AppWidgetManager` converts them with the host's display).
  `getInstalledProviders*` lists them by category and package, filtered by package
  visibility. Installing, updating, enabling or disabling a component re-reads a package's
  providers; a host is told (`providersChanged`, `providerChanged`) and the provider gets an
  UPDATE. Uninstalling removes its providers, widgets and hosts, and its bind consent.
- **Hosts** (`AppWidgetHost`) allocate ids (at most 20 hosts per package and 200 widgets
  per host, as AOSP), listen for updates, and get what they missed when they start
  listening again (`PendingHostUpdate`).
- **Binding** needs `BIND_APPWIDGET` or the user's consent. `bindAppWidgetIdIfAllowed`
  answers false otherwise, and the host starts `ACTION_APPWIDGET_BIND`: Gesher Widgets'
  `BindWidgetActivity` asks "Create widget and allow access?", with "Always allow" (the
  service's allowlist, `setBindAppWidgetPermission`). Only Create binds; a plain start
  without a calling package is canceled.
- **Broadcasts**: `APPWIDGET_ENABLED` with a provider's first widget, `APPWIDGET_UPDATE`
  at bind and every `max(updatePeriodMillis, 30 min)` while the device runs,
  `APPWIDGET_OPTIONS_CHANGED` when the host reports sizes, `APPWIDGET_DELETED` and,
  with the last widget, `APPWIDGET_DISABLED`. At each device start, providers that have
  widgets get ENABLED and UPDATE, as at a phone's boot. ENABLED and UPDATE are separate
  broadcasts (AOSP's form when the combined broadcast is off).
- **Updates**: `updateAppWidget`, `partiallyUpdateAppWidget` (merged into the cached
  views), `updateAppWidget(ComponentName, …)`, `notifyAppWidgetViewDataChanged`. RemoteViews
  URIs are checked as AOSP does: `content:` the provider can read, `android.resource:`,
  nothing else. Views over the bitmap limit are refused.
- **Collections**: framework.jar's `remoteAdapterConversion` flag is on, so
  `setRemoteAdapter(int, Intent)` is converted in the provider's process (it binds its own
  `RemoteViewsService`) and hosts receive `RemoteCollectionItems`; item clicks use the
  template PendingIntent with each item's fill-in intent. `bindRemoteViewsService` throws
  `UnsupportedOperationException`, as AOSP with the flag. That conversion runs on a
  background thread after `onUpdate`/`onReceive` returned; on Android the process stays
  cached meanwhile, while Gesher ends an idle process at once. A package with bound widgets
  (`AppWidgetService.hasBoundWidgets`, AOSP's `isBoundWidgetPackage`) therefore keeps its
  idle process 15 s after its last work (`ActivityManagerService.WIDGET_PROVIDER_LINGER_MS`),
  then it ends as before.
- **Configuration**: a provider with `android:configure` (and no
  `configuration_optional`) has its first configuration pending after the bind.
  `createAppWidgetConfigIntentSender` (what `startAppWidgetConfigureActivityForResult`
  uses) is a one-shot system IntentSender for the configure activity; when that activity
  ends, the configuration is complete and the provider gets an UPDATE (AOSP's
  AppWidgetConfigActivityProxy reports the same through `setConfigActivityComplete`).
- **Pinning**: `isRequestPinAppWidgetSupported` is true while Gesher Widgets is installed.
  `requestPinAppWidget` (the provider's own app, in the foreground; otherwise
  `IllegalStateException`) sends Gesher Widgets `LauncherApps.ACTION_CONFIRM_PIN_APPWIDGET`
  with a real `PinItemRequest`, as ShortcutService sends it to the launcher. The user adds
  or declines; on Add the widget is bound and the app's success IntentSender gets
  `EXTRA_APPWIDGET_ID`. Declining sends nothing.
- **Generated previews** (`setWidgetPreview` and friends) are kept while the device runs,
  with AOSP's rate limit (two calls an hour per provider); they are not persisted.
- **Widget events** a host reports (`reportWidgetEvents`) are kept in memory for the
  provider's `queryAppWidgetEvents`.

## Gesher Widgets (the desktop presentation)

Gesher Widgets is Gesher's widget host, named as Gesher's wherever it appears (Start menu
"Gesher Widgets", its window title, the bind and pin screens). It is an ordinary
desktop app window (one window per app, ADR 0088):

- **Add widget** lists every installed app's widgets (home-screen category, not
  `hide_from_picker`), by name and app. Choosing one binds it (Gesher Widgets, as installed
  by the device, holds the launcher's bind permission: the choice in its picker is the
  user's), then starts the widget's first configuration if it needs one; a canceled
  configuration gives the id back.
- Widgets are shown one under another, each in a card with its name and a menu: Taller,
  Shorter (within `minResizeHeight`/`maxResizeHeight` when the widget resizes vertically),
  Widget settings (reconfigurable widgets), Remove.
- A widget is as wide as the window (or its `maxResizeWidth`, or its fixed `minWidth` when
  it does not resize horizontally) and as tall as chosen (its `minHeight` by default).
  Whenever the size it is shown at changes, `AppWidgetHostView.updateAppWidgetSize`
  reports that one real size (`OPTION_APPWIDGET_MIN/MAX_WIDTH/HEIGHT`,
  `OPTION_APPWIDGET_SIZES`), so responsive RemoteViews and providers see the real size.
- The widget content is the provider's RemoteViews, applied by the framework's
  `AppWidgetHostView` in Gesher Widgets' process; clicks run the provider's
  PendingIntents. A widget's lists take part in nested scrolling, so they scroll inside the
  window.
- The host listens while its window is shown (`onStart`/`onStop`), as a launcher does;
  updates in between are delivered when it is shown again.

The order and heights are Gesher Widgets' own preferences; widgets and bind consents are
the service's (`<data>/system/appwidgets.xml`).

## Trust of the built-in host

`WidgetHostApp` installs `gesher-widgets.apk` from the runtime directory at every device
start and gives `AppWidgetService.trustBuiltInHost` that installation. While it is the
installed package (the same `ApkPackage` object), it has what a phone's launcher and
Settings hold: `BIND_APPWIDGET`, `MODIFY_APPWIDGET_BIND_PERMISSIONS` and the pin
confirmation. Another APK installed under `com.gesher.widgets` does not inherit it.

## Not implemented

As on a device without them: work profiles and cross-profile providers, backup and
restore (`APPWIDGET_RESTORED`, `APPWIDGET_HOST_RESTORED`), keyguard widgets,
stopped/suspended-package masking, usage-stats and AppOps widget visibility. With the
AppContainer sandbox experiment (docs/sandbox.md), a host process would also need read
access to provider APKs to apply their RemoteViews; that is not granted yet.

## Validation

- `AppWidgetServiceRuntimeTest` (Windows/ART, track 99): the production service over the
  real `widgetapp.apk`, `widgethost.apk`, `gesher-widgets.apk` and `lifecycle.apk` with the
  real PackageManagerService and Binder marshalling. Identity, broadcasts, activity
  starts, IntentSenders and the timer are recorded at the `Environment` boundary.
- Track 50 (Windows/ART, the persistent device): `widgethost.apk` hosts `widgetapp.apk`'s
  widgets end to end after `WidgetBindGrantSetup` records the bind consent through the
  live Binder (the counterpart of AOSP's `appwidget grantbind`).
- Gesher Widgets' window, picker, menus and the bind and pin screens are not exercised by
  automated tests (they need UI interaction).
