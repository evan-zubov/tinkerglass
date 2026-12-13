# Changelog

What each version of the mod SDK and of the core modules adds, so a mod can require it in its
manifest's `sdk` and `requires` ([docs/mods.md](docs/mods.md)). Newest first.

## Unreleased

### SDK 1.2.0

- [tg.h](device/sdk/tg.h): display service version 3, overlay cards: a mod's BGRA picture over the
  UI's own layers (`overlay_open`, `overlay_draw`, `overlay_close`, called on the UI thread).

### SDK 1.1.0

- [tg_request.h](device/sdk/tg_request.h): launch requests, one file each.
- [tg_status.h](device/sdk/tg_status.h): a mod's status file.
- Manifest: the `home` and `page` blocks, and `kind` and `state` on a `menu` entry.
- Manifest: at most 32 settings, at most 6 of them `string` (limits `settings_fields`, `settings_strings`).
- Manifest: `page_label` on any `menu` entry that is not hidden (its row's label on the mod's page). It
  replaces `in_settings`, which was only for an app's row on the Settings page and is now ignored.
- UI toolkit: console panes, icons and the mono font; a pane's `pinned` rows stay at its foot.
- Removed from the UI toolkit: `tg_ui_list`, `tg_ui_note` and `TG_ITEM_LINK` (now `TG_ITEM_SUBMENU`). A
  mod that used them builds again only after porting; mods already built keep working.
- Mod release archives built with an older SDK of the same major are accepted.

### core.settings 1.3.0

- The console: Home with rows, cards and pills from `home`; Mods, in name order, one page per mod that starts with
  its `app`, `toggle` and `action` entries (`hidden` ones are not listed), then its status card (with
  `page`), its settings and, read-only, its `string` settings; Logs. The Apps and Settings categories are gone:
  nothing starts from the list itself.

### core.menu 1.1.0

- Launch requests through tg_request.h: several at once, none replacing another.
- The More menu lists only core entries.
- Requests from core.display's console key start the console as a tap does (`TG_LAUNCHED_BY=menu`).
- The More menu entries stay available during liveview (they no longer copy Wireless Streaming's
  enable rule).

### core.display 1.2.0

- Overlay cards (display service version 3): a mod's picture over the UI's layers, e.g. an OSD that
  stays on top of DJI's screen. The card is hidden while an app holds the display lease, the UI is
  busy or a popup shows, so DJI's menus stay unobstructed.

### core.display 1.1.0

- Status pills next to DJI's readouts, from `home.pills`, and the `status_icons` setting.
- The console key: LEFT on the home screen opens the console; LEFT anywhere else stays DJI's. The
  `console_key` setting turns it off.
- Popups slide in from the right edge.
- The `double_tap` setting: off, DJI's double tap no longer opens Real View (it still closes it).

### core.link 1.1.1

- `Launch` writes its request through tg_request.h.
