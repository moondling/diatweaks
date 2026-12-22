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
  - **Floating New Tab** (off by default) — `Ctrl+T` opens a floating address box over the current page instead of a blank tab. Type a URL or search and press `Enter`; the tab opens instantly through Dia's own launch path, without the white flash of Dia's new tab page. Closing your last unpinned tab opens Dia's normal New Tab instead of jumping to a pinned tab.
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
```

To publish a new release:

```cmd
git tag v0.1.1
git push origin v0.1.1
```
