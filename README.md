# diatweaks

A minimal, personal stripped-down fork of [WinDiaTweaks](https://github.com/zioder/WinDiaTweaks) for Dia on Windows, featuring custom twists on the included tweaks.

## Included Tweaks

- **Toolbar**
  - **Toolbar height** (`Default` or `Short` — `Default` leaves Dia's native height untouched; `Short` sets `34 px` and vertically centers the address text)
  - **Toolbar in the title bar** (custom title bar / top-tabs integration, sidebar colors)
  - **Address bar** (`Toolbar (Dia)` or `Centered (Arc for Windows)` — keeps the sidebar toggle button in place in the toolbar)
- **Toolbar Items**
  - **Page loading animation** (`On (Dia)`, `Simplified`, `Off`)
  - **Chat button** (`Icon + Text`, `Icon`, `None`)
  - **Hide sidebar button**
  - **Bookmark in ⋯ menu**
  - **Downloads folder button**
- **Page**
  - **Still New Tab background**
  - **Floating New Tab** (off by default) — `Ctrl+T` opens a floating address box over the current page instead of a blank tab. Type a URL or search and press `Enter`; the tab opens instantly, skipping Dia's New Tab page. Type a site's name (`gpt`, `youtube`) and press `Tab` to search there, as in Arc; your own site shortcuts from Dia's settings work too. **Top and recent sites** (a switch of its own, off by default) lists the sites you visit most and your latest pages until you type (also on `Ctrl+L` with the Arc URL bar for Windows); the × on a row hides that site; they're read from Dia's history on your PC and never leave it. With no unpinned tabs left (you closed the last one, or Dia starts without any), you get an empty page with just the box instead of a pinned tab; it isn't in the sidebar until you open something in it.
- **Sidebar & Tab Bar**
  - **Chat icon on tabs with Chat open** — shows a subtle chat icon on sidebar tabs that have the Chat panel open.
- **Media Controls**
  - **Media Controls** + **Wait for Picture in Picture**
- **Opening Dia**
  - **Patch Dia however it's opened** (`normalLaunch`)
- **Disable tweaks**
  - Pauses all tweaks, restores Dia's default values, and steps out of the UI loop while remembering your enabled tweaks and options for when you re-enable them.

Everything else from upstream WinDiaTweaks (Peek, Tidy Tabs, Profile Emojis, Shortcuts, Lightbox, Arc Sidebar URL bar, History Suggestions, Window Material, Square Corners, etc.) has been stripped out to keep the patcher lean.

## Install / Update on Other Machines

Once a release tag is published, GitHub Actions builds `WinDiaTweaks.zip` and `install.ps1` automatically:

```powershell
irm https://github.com/moondling/diatweaks/releases/latest/download/install.ps1 | iex
```

From inside Dia, **Settings > Patches > Updates** checks `moondling/diatweaks` and offers a one-click **Update** button (or run `diatweaks update`).

## Build & Release

Requires Visual Studio 2022 (or Build Tools) with the C++ workload and Windows 10/11 SDK:

```cmd
build.cmd
build.cmd test-newtab   :: unit test for the Floating New Tab URL/search resolver
build.cmd test-media    :: unit test for the Media Controls state
```

`reload.ps1` rebuilds, then force-closes and restarts Dia with the new build.

To publish a new release:

```cmd
git tag v0.1.1
git push origin v0.1.1
```

## Source Layout

| File in `src` | What it holds |
|---|---|
| `diatweaks.cpp` | The `diatweaks.exe` command and the `DiaLauncher.exe` launcher |
| `tap.cpp` | The engine inside Dia: UI tree tracking, `tweaks.conf` and its property rules |
| `ui.cpp` | Core of the code-driven tweaks: the tick, window states, watched properties, probe |
| `ui_settings.cpp` | The Patches page in Dia's Settings, and Updates |
| `ui_look.cpp` | Toolbar and address field look, small tweaks (bookmark, downloads, chat, loading line) |
| `ui_arc.cpp` | Centered (Arc for Windows) address bar |
| `ui_newtab.cpp` | Command bar, New Tab page, Floating New Tab |
| `ui_window.cpp` | Toolbar in the title bar, window buttons |
| `ui_toolbar.cpp` | Hidden and short toolbar, window regions |
| `ui_common.h` | Helpers, types and declarations the `ui*.cpp` files share |
| `media.cpp` | Media Controls |
