# diatweaks

A minimal, personal stripped-down fork of [WinDiaTweaks](https://github.com/zioder/WinDiaTweaks) for Dia on Windows, featuring custom twists on the included tweaks.

## Included Tweaks

- **Toolbar**
  - **Toolbar height** (`32 px`, `36 px`, `40 px`)
  - **Toolbar in the title bar** (custom title bar / top-tabs integration, sidebar colors)
  - **Address bar** (`Toolbar (Dia)` or `Centered (Arc for Windows)`)
- **Toolbar Items**
  - **Page loading animation** (`On (Dia)`, `Simplified`, `Off`)
  - **Chat button** (`Icon + Text`, `Icon`, `None`)
  - **Hide sidebar button**
  - **Bookmark in ⋯ menu**
  - **Downloads folder button**
- **Page**
  - **Still New Tab background**
- **Media Controls**
  - **Media Controls** + **Wait for Picture in Picture**
- **Opening Dia**
  - **Patch Dia however it's opened** (`normalLaunch`)

Everything else from upstream WinDiaTweaks (Peek, Tidy Tabs, Profile Emojis, Shortcuts, Floating New Tab / Lightbox, Arc Sidebar URL bar, History Suggestions, Downloads tweaks, Window Material, Square Corners, etc.) has been stripped out to keep the patcher lean.

## Install / Update on Other Machines

Once a release tag (e.g. `v0.1.0`) is pushed, GitHub Actions builds and publishes `WinDiaTweaks.zip` and `install.ps1` automatically:

```powershell
irm https://github.com/moondling/diatweaks/releases/latest/download/install.ps1 | iex
```

From inside Dia, **Settings > Patches > Updates** checks `moondling/diatweaks` and offers a one-click **Update** button (or run `diatweaks update`).

## Build & Release

Requires Visual Studio 2022 (or Build Tools) with the C++ workload and Windows 10/11 SDK:

```cmd
build.cmd
```

To publish a new release:

```cmd
git tag v0.1.0
git push origin v0.1.0
```
