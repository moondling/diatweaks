# Arc-Style Floating Lightbox — Design & Implementation Handoff

## Context

- **Repo:** `F:\diatweaks` (`https://github.com/moondling/diatweaks`, personal stripped-down fork of `zioder/WinDiaTweaks` based on `v1.3.2`)
- **Latest release:** `v0.1.1` (green on GitHub Actions; `build.cmd` + `build.cmd test-media` both pass locally)
- **Active files:**
  - `src/tap.cpp` — XAML diagnostics tap (`IVisualTreeService2`), rule engine, `Disable tweaks` (`g_disabled` / `disabled.flag`)
  - `src/ui.cpp` — WinUI tweaks, Settings > Patches page, Updates section, `FindCommandBarInLayout` (O(1) walk-up check)
  - `src/media.cpp` + `src/media_state.h` — Media Controls card
  - `src/diatweaks.cpp` — CLI, installer, GitHub release updater (`moondling/diatweaks`)
  - `src/llhook.h` — Dedicated-thread low-level keyboard/mouse hook helper (already in repo)
  - `tweaks.conf` — Minimal tweak list (Toolbar height `Default`/`Short`, Toolbar in title bar, Address bar `Dia`/`Centered`, Page loading animation, Chat button, Hide sidebar button, Bookmark in ⋯ menu, Downloads folder button, Still New Tab, Media Controls, `normalLaunch`, `checkForUpdates`)
- **Reference implementation (do NOT copy blindly — see performance rules below):**
  - Upstream lightbox & SQLite suggestion code exists in `C:\Users\PC\Documents\vivaldi-zen\WinDiaTweaks\integration-v1.3.2\src\suggest.cpp` and `ui.cpp` (lines ~9420–10450).

---

## Goal

Build a **snappy, native, zero-stutter Arc-style floating lightbox** (`v0.2.0`) over Dia's command bar (`CommandBarContainerRoot` inside `PopoverLayoutRoot`) with four user-requested features:

1. **Switch to tab pill** — when a query matches an already-open tab in Dia's sidebar, rank it at the top with a right-aligned `Switch to tab` pill; selecting it switches to that tab instead of opening a duplicate.
2. **Instant shortcuts** —
   - Direct domain/alias prefix jumps (e.g., `cl` → `claude.ai` as top row so `cl` + `Enter` navigates immediately).
   - Site-search keywords (e.g., `yt` + `Tab` or `Space` → `Search YouTube` pill, `Enter` opens `https://www.youtube.com/results?search_query=...`), loaded from Chromium/Dia's `Web Data` (`keywords` table) + sensible defaults.
3. **Top visited sites when empty** — opening the lightbox with an empty query immediately shows the top ~6 most-visited sites (with favicons).
4. **Search + Ask Dia rows** — always present at the bottom of the list so the user can search the web or ask Dia directly.

---

## Non-Negotiable Performance & Architecture Rules

Upstream's lightbox caused noticeable UI lag and hitches because of three anti-patterns. **Do not reintroduce them:**

1. **Pre-allocated reusable row pool (ZERO per-keystroke XAML allocation):**
   - Create a fixed pool of `N = 8` WinUI row containers (`Grid` + favicon `Image`/`FontIcon` + title/URL `TextBlock` + right-aligned `Switch to tab` `Border`/`TextBlock`) **once** when the lightbox attaches.
   - On every keystroke, **never** call `Children().Clear()` or construct new XAML elements. Only update `.Text()`, `.Visibility()`, icon source, and selection highlight in place.
2. **Background in-memory cache (ZERO UI-thread SQLite / disk I/O):**
   - Query Chromium's `History` (top visited + frecency), `Bookmarks`, `Favicons`, and `Web Data` (`keywords`) **on a background worker thread** (copying locked SQLite files to temp if needed, or opening read-only immutable/snapshot) at startup and refreshing lazily (e.g., every 60 s or asynchronously when the box opens).
   - Store normalized items in an in-memory `std::vector` behind a lightweight mutex/snapshot swap. Keystroke filtering runs purely in memory (microseconds).
   - Note: `winsqlite3.lib` will need to be re-added to `build.cmd` if reading SQLite directly.
3. **Zero-polling trigger & GPU-only backdrop (ZERO HWND screenshots):**
   - **Never** poll `HookCommandBarPopovers(true)` on a 100 ms timer. Hook `PopoverLayoutRoot` once on `Ui_ElementAdded` / `Visibility` change, using `FindCommandBarInLayout(layout)` (walk *up* from tracked `CommandBarContainerRoot` nodes — O(1), zero cost for non-command-bar popups like the `⌄` tab list).
   - Use a pure WinUI/Composition translucent dark scrim (`rgba(0,0,0,0.28)` + `ThemeShadow`) behind `PopoverLayoutRoot` inside `DynamicPopoverRoot` — **no GDI/CPU screenshot blur** (`CaptureForEdit`), so `Ctrl+L` / `Ctrl+T` opens on the first frame (< 1 ms).
   - Clicking the dim scrim dismisses the lightbox cleanly.

---

## Feature Implementation Plan

### 1. New module: `src/lightbox.cpp` + `src/lightbox.h` (keep `ui.cpp` clean)
Keep the lightbox self-contained instead of bloating `ui.cpp`:
- **Data cache (background thread):**
  - `LightboxSite`: `{ title, url, host, visitCount, lastVisit, faviconBytes/stream }`
  - `SiteKeyword`: `{ keyword, name, searchUrlTemplate }` (from Dia's `Web Data` `keywords` + built-in fallbacks like `yt`, `g`, `gh`, `r`)
  - Optional user alias list in `tweaks.conf` or `shortcuts.conf` (e.g., `cl=https://claude.ai`) so short 2-letter jumps are deterministic.
- **Open-tab snapshot (UI thread, captured once on lightbox open):**
  - Walk Dia's sidebar tab rows (`RowsPanel` / tab items — see `media.cpp` for how Dia's sidebar tab rows are already discovered and activated via `TouchTap` or `ButtonAutomationPeer`).
  - Capture `{ title, weak_ref<UIElement> tabRow }` so matching a query to an open tab is an in-memory substring/prefix match, and activating "Switch to tab" clicks that exact row.
- **UI attachment (`PopoverLayoutRoot`):**
  - On `PopoverLayoutRoot` visible + `FindCommandBarInLayout(layout)`:
    - Center `PopoverLayoutRoot` horizontally (`~680–720 px` wide, `~22–28%` from top).
    - Show the GPU dim scrim behind `PopoverLayoutRoot`.
    - Hide Dia's `SuggestionsListView` and show our reusable 8-row `diatweaksLightbox` pool directly beneath `QueryTextBox`.
    - Bind `QueryTextBox::TextChanged` to filter the in-memory cache + open tabs + shortcuts and update the 8 pooled rows in place.
- **Keyboard handling (`llhook.h`, active ONLY while `g_lightboxOpen` is true):**
  - `Up` / `Down`: move selection index `t_lbSel` (update highlight brush only, no rebuild).
  - `Tab` / `Space` on an exact site-search keyword (`yt`): enter site-search pill mode (`Search YouTube`). `Backspace` on empty or `Esc` exits site-search mode.
  - `Enter`:
    - If selected row is an **open tab** → dismiss lightbox & switch to that sidebar tab.
    - If selected row is a **URL / alias / top site / site search** → navigate (in current tab for `Ctrl+L`, or new tab for `Ctrl+T`).
    - If selected row is **Search** or **Ask Dia** → hand off cleanly to Dia's native search/chat submission.
  - Respect `Engine_Disabled()` — when **Disable tweaks** is on, the lightbox hook and dim scrim do nothing.

### 2. Config (`tweaks.conf`)
Add under `Toolbar`:
- `[floatingLightbox] off` — **Arc-style floating lightbox** (`Ctrl+L` / `Ctrl+T` centered command bar with top sites, shortcuts, switch-to-tab, and search/chat).
- Optional sub-option for dim backdrop opacity or `Ctrl+T` behavior if desired.

### 3. Verification Checklist
- Open `⌄` tab list while lightbox tweak is ON → verify zero hover lag (confirm `FindCommandBarInLayout` does not walk the tab list).
- Open `Ctrl+L` on a heavy webpage → verify instant open (< 1 frame, no screenshot hitch).
- Type rapidly (`cl`, `yt hello`, etc.) → verify zero XAML allocations/stutter; row pool updates in place.
- Open a tab (e.g. Claude or YouTube), switch away, open lightbox, type its name → verify `Switch to tab` pill appears and activates the existing tab without duplicating it.
- Toggle **Disable tweaks** ON → verify `Ctrl+L` returns to stock Dia behavior and `llhook` is inactive.
- Run `build.cmd test-media` and `build.cmd` cleanly (Watch for newer MSVC variable-shadowing errors like `C2086` for GitHub Actions CI!).
