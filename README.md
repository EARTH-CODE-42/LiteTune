# LiteTune

English | [简体中文](README.zh-CN.md)

**Minimalist, portable RSS podcast & internet radio player** — pure C + native Win32 API, a single 32-bit executable (~1 MB), works on Windows 7–11 (32/64-bit). Plays podcasts (including M4A) and internet radio (Icecast / Shoutcast streams and HLS playlists: MP3, AAC, HE-AAC, OGG Vorbis, MPEG-TS). No installation, no third-party DLLs, no registry writes — delete the exe and it's fully uninstalled.

![version](https://img.shields.io/badge/Version-2.0.1-blue)
![size](https://img.shields.io/badge/Size-~1%20MB-brightgreen)
![deps](https://img.shields.io/badge/Deps-none-success)
![registry](https://img.shields.io/badge/Registry-untouched-lightgrey)
![platform](https://img.shields.io/badge/Platform-Win%207--11%2032%2F64-0078D6)
![license](https://img.shields.io/badge/License-GPL--2.0-orange)

![language](https://img.shields.io/badge/Language-pure%20C-00599C)
![ui](https://img.shields.io/badge/UI-native%20Win32-0078D6)
![audio](https://img.shields.io/badge/Audio-miniaudio%20%2B%20FAAD2-7B2FBE)
![http](https://img.shields.io/badge/HTTP-WinHTTP-0F7B6C)
![compiler](https://img.shields.io/badge/Compiler-GCC%2015.2-FA7343)

![feed](https://img.shields.io/badge/Feed-RSS%20subscribe-E34F26)
![search](https://img.shields.io/badge/Search-iTunes-orange)
![cache](https://img.shields.io/badge/Cache-batch%20download-009688)
![clean](https://img.shields.io/badge/Cache-auto%20clean-4B0082)
![resume](https://img.shields.io/badge/Playback-resume-blueviolet)
![remote](https://img.shields.io/badge/Control-phone%20web-red)
[![Ask DeepWiki](https://deepwiki.com/badge.svg)](https://deepwiki.com/EARTH-CODE-42/win32-podcast)

**Website:** [earth-code-42.github.io/LiteTune](https://earth-code-42.github.io/LiteTune/) — downloads, changelog and live download stats.
[![LiteTune on AlternativeTo](https://alternativeto.net/static/badges/badge-compact-dark.svg)](https://alternativeto.net/software/litetune/about/?utm_source=badge&utm_medium=referral)
[![winget](https://img.shields.io/winget/v/Lincos.LiteTune?label=winget&style=for-the-badge&color=0078D6)](https://github.com/microsoft/winget-pkgs/tree/master/manifests/l/Lincos/LiteTune)
[![Thaiware](https://img.shields.io/badge/Thaiware-listed-blue?style=for-the-badge)](https://www.thaiware.com/software/9748/)
<a href="https://opendeer.net/en/repo/earth-code-42/litetune" target="_blank">
  <picture>
    <source media="(prefers-color-scheme: dark)" srcset="https://opendeer.net/badge/earth-code-42/litetune.svg?theme=dark" />
    <img alt="OpenDeer Achievement" src="https://opendeer.net/badge/earth-code-42/litetune.svg?theme=light" />
  </picture>
</a>

[![SourceForge Downloads](https://img.shields.io/sourceforge/dt/litetune.svg?style=for-the-badge&label=SourceForge%20Downloads&color=FF6600)](https://sourceforge.net/projects/litetune/)
[![GitHub Downloads](https://img.shields.io/github/downloads/EARTH-CODE-42/LiteTune/total.svg?style=for-the-badge&label=GitHub%20Downloads&color=181717)](https://github.com/EARTH-CODE-42/LiteTune/releases)

![LiteTune interface: desktop (dark theme) and phone remote web page](screenshot.png)

> Left: desktop (dark theme) · Right: the phone remote page opened in a mobile browser

## Demo video

Portable setup, phone remote and offline caching in action:

https://github.com/user-attachments/assets/e0595a50-6e5e-40c9-91ec-232fd2d9ec43

## Install

Grab `LiteTune.exe` from [Releases](https://github.com/EARTH-CODE-42/LiteTune/releases/latest) and run it — no installer, no DLLs, no registry writes. Also available on [SourceForge](https://sourceforge.net/projects/litetune/) and [AlternativeTo](https://alternativeto.net/software/litetune/about/).

Or through Windows Package Manager (manifest [merged into winget-pkgs](https://github.com/microsoft/winget-pkgs/tree/master/manifests/l/Lincos/LiteTune)):

```powershell
winget install --id Lincos.LiteTune -e
```

> **Upgrading with winget**: if your config is *embedded in the exe*, a winget upgrade replaces the portable executable and takes the embedded subscriptions with it. Switch to the external `feeds.ini` mode (Settings → Config Storage) or export a config backup before upgrading.

## Features

- RSS podcast subscription management (add / delete / reorder / refresh), single-instance
- **Custom category tabs**: a chip strip above the podcast list — right-click the empty area to create a category, double-click a chip to rename, drag chips to reorder, right-click a chip to rename / clear / delete; file a podcast into a category from its context menu or by dragging it onto a chip, and drag it out of the pane to remove it from that category. The strip auto-scrolls (linearly, faster near the edge) while you drag, its tooltip shows name + episode count, the last selected category is remembered across restarts, and OPML import / export can be grouped per category
- **Context menus**: right-click a podcast to refresh / delete / clear its cache; right-click the Cached row to clear all cache or open the folder; right-click an episode to play / download / delete its cache / open its location (right-click also selects the row); with a multi-selection the menu also offers "Delete cache of N selected", wiping the audio of every selected episode at once
- Episode list (title, date, duration; sortable by column headers); the cached view adds a sortable Podcast column
- **Collapsible description pane**: a slim floating handle appears at the middle of the pane's left edge only on hover — click it to hide the description on the right and let the episode list fill the space; once hidden, the handle moves to the episode list's right edge (its arrow flips to `‹`) to bring it back. The collapsed state is remembered in the config, with matching handles in both light and dark themes
- **Transcript subtitles**: automatically reads `podcast:transcript` from the feed (VTT / SRT), or set a custom URL per episode via the right-click menu; the description pane switches to a "Subtitles" view with one click (state remembered), the list highlights and follows playback, click any line to jump to that sentence, hover shows the full text, and a custom horizontal bar handles long lines
- **Chapters (Podcasting 2.0)**: the description pane offers Notes / Chapters / Subtitles tabs; chapters come from the feed's `podcast:chapters` JSON — click any chapter to jump, and a friendly placeholder shows when an episode has none
- **Local subtitles**: right-click an episode → "Import subtitles…" (or drop a `.vtt` / `.srt` file onto its row) to bind your own subtitle file; it is copied into the cache and picked up automatically
- **Desktop subtitle window**: an always-on-top overlay shows the current sentence (keeps the previous one during gaps, no flicker); drag anywhere to move, resize from the edges; position and size are remembered across restarts; hover reveals play-pause / ±15 s / close buttons; the font size follows window height ("exactly two lines" baseline) and long sentences shrink instead of being cut off; left-click replays from the current sentence, wheel switches sentences, right-click pauses/resumes; a close × appears on hover to dismiss it; unaffected when the main window is minimized
- Online playback and local caching: audio auto-downloads to the cache folder, listen offline without network
- **Local cache view**: the last row of the podcast list, “Cached (N)”, opens a browsable list of every downloaded episode — no network involved, ideal offline
- **Feed cache**: RSS and cover art cached locally — instant startup from cache (no network needed), browse feeds offline; manual refresh fetches the latest and falls back to cache on failure (list is never cleared)
- **Feed compatibility**: auto-reads the system proxy (e.g. Clash); FeedBurner, BBC, Buzzsprout and similar feeds now parse correctly; all 2xx response codes accepted
- **JSON Feed support**: besides RSS / Atom, [jsonfeed.org](https://jsonfeed.org) feeds can be subscribed directly
- Loading progress: status bar shows "loaded x/n" while loading/refreshing feeds
- **New-episode badges**: after a refresh, podcasts with new episodes show a red unread count on the right (99+ when higher); opening the podcast clears it, and unopened badges survive a restart
- **Scheduled auto-refresh**: choose Off / 30 / 60 / 120 / 360 minutes in Settings to update all feeds automatically while idle (skipped during playback, downloads and batch caching so listening is never interrupted)
- **Batch caching**: drag or Ctrl+click to multi-select episodes, hit the download button to cache them all (already-cached ones are skipped, playback is never interrupted)
- **Streaming downloads with resume**: audio is written to disk as it arrives instead of being buffered in memory, interrupted downloads continue with an HTTP `Range` request, and the duration column shows live percentage while downloading
- Resume memory: remembers the episode and position on exit, resumes automatically next launch; if it was paused at exit, it reopens paused at the saved position (nothing is written after a manual stop)
- Per-podcast "last heard" marker: each feed remembers its latest played episode (orange highlight); double-click to resume right where you left off
- **Double-click a podcast** to play its orange ("last heard") episode and resume from the saved position; falls back to the first episode when there's no record
- **Download first, switch later**: double-clicking an uncached episode downloads it in the background while the current episode keeps playing, and only then does playback switch over (audio finished during a cache-folder change still lands in the new folder)
- **Episode favorites**: right-click an episode to favorite it (a ★ prefix appears in the list); multi-select favorites in bulk; the star toggle above shows favorites only; favorites are saved in the config and survive restarts
- **Instant episode filter**: type in the box above the episode pane to filter titles live (case-insensitive), stackable with "favorites / cached only"
- **New-episode sound**: a chime plays when a refresh finds new episodes, and the tray icon gets a numeric badge; can be turned off in the Settings menu
- **Per-feed refresh interval**: a podcast's right-click menu can override the global auto-refresh interval (follow global / off / 30–360 min)
- Right-click copies the episode audio URL / feed URL to the clipboard
- **Drag & drop**: drop an `.opml` / `.ini` / `.m3u` onto the window to import subscriptions, a full config, or radio stations (the config takes effect after a restart); drop a subtitle file onto an episode row to bind it
- Import / export: export the subscription list as OPML (interoperates with other podcast apps); import / export the full config (.ini) for backup and migration
- **Radio playlists (m3u)**: export the radio list as a standard `.m3u` playlist that opens in VLC / foobar2000, or import one through the Import menu (radio names come from `#EXTINF`, duplicates are skipped)
- **Podcast search**: type a keyword (plain text, no `://`) in the "Add Subscription" box and press Enter or hit OK — results from iTunes appear below. A single click fills the RSS URL back into the edit box (press Enter again to add); a double-click adds it immediately
- **Internet radio**: add any Icecast / Shoutcast / HTTP stream URL or an HLS playlist (`.m3u8`), play it alongside your podcast library; MP3, AAC, HE-AAC, OGG Vorbis and HLS (MPEG-TS + AAC) auto-detected
- **ICY metadata**: reads `icy-name`, `icy-description`, `icy-genre`, `icy-br` (bitrate), `icy-sr` (sample rate) and `icy-url` (station homepage); station name is auto-fetched from the stream when not known
- **Now-playing history**: each radio keeps a rolling list of past tracks (title, timestamp), sortable by time or name; click a track to see its full `YYYY-MM-DD HH:MM` time in the description pane; duplicate consecutive tracks are filtered out
- **Auto-expiring history**: radio track history older than 7 days is pruned on startup, both in memory and on disk — the `radio_hist.txt` file is rewritten in place so stale entries never accumulate
- **Shared episode filter**: the filter box above the episode pane filters both podcast episode titles and radio track titles live (case-insensitive, stackable with favorites / cached only)
- Playback controls: previous / play-pause / next / stop / mute / volume
- Play modes: sequential / shuffle / repeat one / play once (stop after this episode)
- Playback speed: 0.5x–3.0x (quick presets 0.75 / 1 / 1.25 / 1.5 / 2)
- Seekable progress bar; green while playing, yellow when cached, orange for "last heard" (green stays while paused)
- **"Locate playing" button**: when the green row scrolls out of view and the mouse is over the episode pane, a small round button appears at the bottom-right (its arrow points toward the row); click it to scroll that row into the middle of the list
- **Phone playback / remote**: enable in the Settings menu, open the LAN page in your phone browser — playback controls, seekable progress bar, volume, episode picker, play mode & speed, sleep timer; lock-screen media controls supported
- System tray: click × to exit directly; minimize to tray; hovering the tray icon pops a mini control flyout (prev / play-pause / next / shuffle, auto-hides when the cursor leaves), double-click restores the main window
- **Tray balloon notice**: while the window sits in the tray, a refresh that finds new episodes shows the total in a balloon tip (silent when the window is visible)
- Multimedia keyboard media keys (play/pause, previous, next, stop)
- Arrow-key shortcuts: ←/→ seek back / forward 15 s, ↑/↓ previous / next episode; lists, edit boxes, sliders and scroll bars keep their own arrow-key behavior
- Light / dark theme (switched at runtime; title bar, settings menu, context menus and tooltips share the same palette)
- Bilingual UI, English & Chinese (chosen on first run, switchable in the Settings menu, remembered)
- Sleep timer (presets 15–120 min or custom 1–600 min, countdown in the title bar; shutdown is requested in advance with a 60-second grace period you can still cancel from the menu)
- Auto-clean old cache at startup: 30 days by default, adjustable in the settings menu (Off / 7 / 30 / 90 days; only files generated by the app itself are removed, so custom folders are equally safe)
- **Readable cache names**: files are named `Podcast_Episode_<hash>.mp3` (subtitles, chapter data, feed and artwork cache likewise), easy to recognise in Explorer; legacy hash-only names still work
- **Cache cleanup dialog**: shows how many stale / orphaned files exist and their total size, lets you pick the scope (failed feeds / current feeds / everything) and what to delete (audio / subtitles / chapters / artwork / feed data)
- Three UI font sizes (Ctrl + mouse wheel)
- Custom cache folder (open / change / move existing cache); the switch is refused when the target folder holds same-named files so your data is never overwritten, and audio finished during a switch lands in the new folder
- **Dual-mode config storage**: embed it in the exe (single-file portable — copying the exe takes it along) or keep it as an external `feeds.ini` next to the exe (easy upgrades / backups / manual editing); chosen on first run, switchable anytime in the Settings menu (see "Config storage")
- Taskbar thumbnail toolbar: previous / play-pause / next / shuffle-next (icons adapt to the light / dark system taskbar theme)
- Tooltips: button hints, full episode text, podcast cover (enlarged) + title + author
- Original crescent-moon app icon (window / taskbar / Explorer)

## Keyboard

| Key | Action |
|------|------|
| `Space` | Play / pause |
| `←` / `→` | Seek back / forward 15 s (when focus is not on a list, edit box, slider or scroll bar) |
| `↑` / `↓` | Previous / next episode (same condition) |
| `Media keys` | Play/pause, previous, next, stop |
| `Ctrl+Wheel` | Switch font size |
| `ESC` | Quit the app (closes the add-feed dialog only when it's open) |

## Files

| File | Description |
|------|------|
| `LiteTune.exe` | Main program (portable single file; the config is either embedded in the exe tail or kept as an external `feeds.ini` next to it — see "Config storage") |
| `main.c` | All source code |
| `feeds.ini` | (optional) External config file, same format as the legacy one. Present only in "external" mode (or when chosen on first run); absent in embedded mode |
| Cache folder | Downloaded audio (`Podcast_Episode_<hash>.mp3`), subtitles and chapters (`…_<hash>.vtt/.srt/.json`), feed and cover cache (`Podcast_<hash>.xml`, cover as `.jpg/.png/…`). Defaults to `%TEMP%\LiteTune\`; stored in the ini if you pick a custom folder. Deleting a feed cleans its feed/cover cache (audio is kept) |
| `resource.rc` / `app.manifest` / `app.ico` | Build resources (DPI-aware manifest, icon) |
| `screenshot.png` | Screenshot for the README (desktop + phone web) |
| `litetune-demo.mp4` | Demo video (portable / phone remote / offline cache) |
| `LICENSE` | GPL-2.0 license; includes miniaudio (public domain) and FAAD2 (GPL-2.0) |
| `tools\make_ico.ps1` | Icon generator (run after changing the icon, then rebuild) |

## Config storage

The config and feed list can be **embedded in the exe tail** or kept as an **external `feeds.ini` next to the exe**. Which mode is used is not decided by any config key — only by what's on disk — and is auto-detected at startup in this order:

1. A `feeds.ini` exists next to the exe → **external** config is used (an embedded tail, if any, is ignored);
2. Otherwise the exe has an embedded config in its tail → **embedded** config is used;
3. Neither exists (first run) → a first-run dialog asks you to pick the UI language and the storage mode (closing the dialog = quit the app).

You can switch anytime under **Settings → Config Storage**; the current mode is shown with a check mark:

- **Embedded in program**: the config is written into the exe tail (PE overlay, magic `LTST`). Truly single-file portable — copy the exe to a USB stick or another PC and the config comes along. Switching asks for confirmation first, then deletes the `feeds.ini` next to the exe.
- **External `feeds.ini`**: the config is saved as `feeds.ini` next to the exe, convenient for upgrades, backups, and manual editing. Switching strips the embedded tail so your subscriptions aren't shipped along with the exe.

Both modes use exactly the same config format (identical to the legacy `feeds.ini`):

```ini
[settings]
sort=date:desc        ; sort column: title/date/duration, direction: asc/desc
w1=323                ; podcast column width (per-mille)
w2=383                ; episode column width (per-mille)
deschide=1            ; description pane collapsed (1 = hidden, written only when collapsed)
subon=0               ; subtitles switched off (default on, written only when off)
subview=1             ; description pane shows the subtitle list (default description, written only in subtitle view)
cw0=110               ; episode list column widths in pixels
cw1=88
cw2=44
vol=80                ; volume 0-100
speed=100             ; playback speed (percent, 100 = 1.0x, 50-300)
font=0                ; font size level 0/1/2
dark=0                ; dark mode 0/1
lang=zh               ; UI language zh/en
winw=480              ; window size (client area)
winh=360
winx=100              ; window position (remembered across runs)
winy=100
cachedir=             ; cache folder (empty = default %TEMP%\LiteTune)
cachedays=30          ; cache auto-clean days (0 = off; default 30, written only when non-default)
autorefresh=60        ; auto-refresh interval in minutes (0 = off; default 60, written only when non-default)
traysound=0           ; new-episode chime off (default on, written only when off)
podrefresh=1a2b3c4d,60 ; per-feed refresh interval (hash,minutes; -1 = follow global, 0 = off), one line per feed
fav=1a2b3c4d,https://... ; favorited episode (feed URL hash,episode URL), one line per episode
seenep=1a2b3c4d,0,20250812 ; per-feed "seen" watermark (hash,hi,lo) for the new-episode badge, one line per feed
resume=1234           ; last playback position in seconds (for auto resume)
resumeplay=1          ; playing at exit? (0 = paused; reopens paused at the saved position)
resumeurl=...         ; URL of the episode playing at last exit
lastep=1a2b3c4d,567,  ; per-feed "last heard" (hash,seconds,episode URL), one line per feed

[transcripts]
trans=1a2b3c4d,https://example.com/ep1.vtt ; manually set per-episode transcript URL (episode URL hash,transcript URL), one line per episode

[feeds]
https://example.com/feed1.xml
https://example.com/feed2.xml
```

> The config is read at startup and saved at exit only; nothing is locked while running. Resume / last-heard records are written at exit; stale entries of deleted feeds are cleaned at startup.
>
> Save flow: saved according to the current mode — external mode overwrites `feeds.ini` directly; embedded mode writes the config into the exe tail and reads it back for verification (a running exe can't be rewritten, so the new image is written to exe.new, the old image is renamed into the temp folder, then exe.new is atomically renamed over — the exe folder stays clean). If the embedded write fails (read-only media), it falls back to overwriting `feeds.ini`.

## Phone remote

After enabling "Phone playback / remote" in the Settings menu, the status bar shows the address (the first time, Windows asks about firewall permission — click "Yes"). Open it in your phone browser:

- Shows the current title and progress, drag to seek, drag the volume slider
- Play/pause, previous, next, stop, ±15 s
- Episode picker: choose a podcast in the dropdown, click any episode to play it on the PC
- Play mode (sequential/shuffle/repeat/once) and speed presets
- Sleep timer: presets 15/30/60 minutes, custom minutes, or cancel

## Build

The primary build is **32-bit** (one exe for Windows 7–11, 32/64-bit). The repo ships a portable toolchain `mingw32\` (winlibs i686-msvcrt gcc 15.2.0; the msvcrt runtime is built into Windows 7, no extra DLLs needed):

The whole application is a single C file, `main.c` (the audio engine implementation is at the end of the same file). Third-party code lives in `third_party\`: miniaudio and stb_vorbis are header-only (compiled into `main.c`), and FAAD2 is a prebuilt static library (`build\faad\libfaad.a`).

```powershell
.\mingw32\bin\windres.exe resource.rc -O coff -o resource32.o
.\mingw32\bin\gcc.exe -Os -s -mwindows -municode -std=gnu17 -Wall -Wextra `
    '-D_WIN32_WINNT=0x0601' '-fno-unwind-tables' '-fno-asynchronous-unwind-tables' `
    '-Wl,--subsystem,windows:6.01' `
    -o LiteTune.exe main.c build\faad\libfaad.a resource32.o `
    -lwinhttp -lwinmm -lole32 -luuid -lshlwapi -lcomctl32 -lshell32 `
    -lpropsys -lws2_32 -liphlpapi -lgdiplus -ladvapi32 -lcomdlg32 `
    -lmf -lmfplat -lmfreadwrite -ldsound
```

Any other MinGW-w64 32-bit toolchain works with the same flags (make sure it uses the msvcrt runtime, not ucrt — otherwise ucrtbase.dll is missing on Windows 7 and the exe won't start).

## Requirements

- Windows 7 or later (32/64-bit, single portable exe)
- Minimum window size 480×360 (client area)
- Phone remote requires the same LAN

## About AI-assisted development

This project was developed with the help of an AI coding assistant (Trae):

- **Code**: UI layout, control owner-draw, RSS parsing, WinHTTP downloads, the built-in playback engine (miniaudio + stb_vorbis + dr_mp3 + FAAD2), phone remote service modules were written collaboratively by the author and AI
- **Troubleshooting**: build errors, dark-theme repaint, control subclassing, icon quantization
- **Code hygiene**: string table extraction, dead code cleanup, comments and docs

The overall design and feature decisions (ESC to quit, single-file with zero dependencies, portable, no registry, default language) were made by the author; all code was reviewed by the author. The source contains no telemetry, statistics, or network reporting (the phone remote only listens on the local LAN, it never contacts external servers).

## Privacy

LiteTune collects nothing: no accounts, no telemetry, no server of its own.
Everything it stores locally, every network connection it makes, the optional
LAN phone remote and the optional ListenBrainz upload are documented in
[PRIVACY.md](PRIVACY.md).

## License

[GPL-2.0](LICENSE) © 2026 Lincos

Third-party components bundled in `third_party/`:

| Component | License |
|-----------|---------|
| [miniaudio](https://github.com/mackron/miniaudio) | Public domain / CC0 |
| [FAAD2](https://github.com/pulseaudio/faad) | GPL-2.0 (for AAC / HE-AAC decoding) |

Full GPL-2.0 text is in [COPYING](COPYING). The original codebase was released under MIT before v2.0 — history prior to the GPL migration is preserved in git.
