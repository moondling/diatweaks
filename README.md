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
- **Page**
  - **Still New Tab background**
- **Media Controls**
  - **Media Controls** + **Wait for Picture in Picture**
- **Opening Dia**
  - **Patch Dia however it's opened** (`normalLaunch`)

Everything else from upstream WinDiaTweaks (Peek, Tidy Tabs, Profile Emojis, Shortcuts, Floating New Tab / Lightbox, Arc Sidebar URL bar, History Suggestions, Downloads tweaks, Window Material, Square Corners, etc.) has been stripped out to keep the patcher lean.

## Build

Requires Visual Studio 2022 (or Build Tools) with the C++ workload and Windows 10/11 SDK:

```cmd
build.cmd
```

Produces `bin\DiaTweaksTap.dll`, `bin\diatweaks.exe`, and `bin\DiaLauncher.exe`.
