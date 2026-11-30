# 0098: App Widgets, with Gesher Widgets as the desktop's widget host

Status: accepted (maintainer decision 2026-11-29 to implement App Widgets; roadmap #56 A04).
The presentation below is the implementation's choice, open to the maintainer's review.

## Context

#618/#632 stopped advertising `android.software.app_widgets` because the `appwidget`
service answered empty queries and nothing could host a widget. Apps that ship widgets
then had no `AppWidgetManager` at all. A phone shows widgets on its launcher's home
screen; Windows has no home screen an Android widget can live on, and Gesher has no
launcher.

## Decision

1. **The service is Gesher's own** (`AppWidgetService`, ADR 0046's approach), following
   AppWidgetServiceImpl where apps observe it: provider discovery and parsing from the
   provider's resources, ids, hosts, bind permission and consent allowlist, updates,
   pending host updates, options, broadcasts, periodic updates, configuration, pinning,
   previews, persistence and package changes. Collections follow framework.jar's
   `remoteAdapterConversion` (converted in the provider's process).
2. **The host is an Android app of Gesher's, Gesher Widgets** (`app/gesher-widgets`),
   installed by the device like Gesher Camera. Its window is where the user places
   widgets; RemoteViews are applied by the framework's `AppWidgetHostView` in its process,
   so widgets render, click and scroll exactly as the framework does on a phone.
3. **Desktop presentation**: one Gesher Widgets window (one window per app, ADR 0088),
   widgets stacked in cards, as wide as the window allows within the widget's resize
   limits and as tall as the user chooses, each real size reported to its provider.
   It is named as Gesher's everywhere.
4. **The installed Gesher Widgets is the device's launcher** for widget permissions
   (bind, modify the bind allowlist, confirm pins), and only that installation. Other host
   apps bind with `BIND_APPWIDGET` or the user's consent (`ACTION_APPWIDGET_BIND`,
   answered by Gesher Widgets, as Settings answers it on Android).
5. **Configuration completion** is observed by the system server: the configure activity
   started from `createAppWidgetConfigIntentSender` ending completes the first
   configuration, which AOSP's proxy activity reports.

## Alternatives

- One always-on-top window per widget: closer to a home screen, but each widget would need
  a task and window of its own in the host process, against one window per app, and
  placement and lifecycle would be Gesher's invention rather than the framework's.
- Rendering widgets in the system server: it has no app windows or hwui surfaces; the
  host process is where Android applies RemoteViews.

## Consequences

- `FEATURE_APP_WIDGETS` is declared again; apps get `AppWidgetManager`.
- Widgets update only while the Gesher device runs; at each device start providers with
  widgets get ENABLED and UPDATE, as at boot.
- Widgets are not on the Windows desktop itself: the user opens Gesher Widgets.
- Not implemented: profiles, backup/restore, keyguard widgets, masking (docs/app-widgets.md).
