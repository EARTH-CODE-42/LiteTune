# LiteTune Privacy Policy

English | [简体中文](PRIVACY.zh-CN.md)

Last updated: 2026-12-14

LiteTune is a portable, single-executable podcast and internet-radio player for
Windows. It has no user accounts, no telemetry, and no server of its own: the
developer does not receive, collect, or store any information about you. This
document describes exactly what the application writes to your device, what it
sends over the network, and how you can remove it.

This policy applies to the LiteTune desktop application, including builds
distributed through GitHub Releases, SourceForge, and WinGet. It describes the
current release; older versions may not include every optional feature (for
example chapters, chapter/subtitle views or the ListenBrainz upload), but they
handle data in the same way described here.

## 1. Information stored on your device

LiteTune is portable and writes nothing to the registry. It stores data in two
places only:

**Configuration** — either appended to the executable itself (single-file
portable mode) or in `feeds.ini` next to the executable (external mode). It may
contain:

- the podcast feeds you subscribed to (URLs and titles),
- per-feed playback position ("last heard" episode and time),
- playback position, volume, playback speed, theme, language, font size,
- window and desktop-subtitle-window position and size,
- favorites, unread badges, per-feed refresh intervals, cache settings,
- the ListenBrainz user token, if you connect an account (see section 3).

**Cache folder** — by default `%TEMP%\LiteTune\` (older versions may have used a
`cache` folder next to the executable); the location can be changed in Settings.
It may contain:

- downloaded episode audio (`podcasts\`),
- subtitles and chapters downloaded from feeds, or imported by you
  (`.vtt`, `.srt`, `.chapters.json`),
- cached feed documents and cover images,
- internet-radio recordings you started (`radio_rec\`),
- the radio song history (`radio_hist.txt`).

If the default location is kept, note that Windows and cleanup tools may empty
the temporary folder, which removes cached media as well.

When you import a local subtitle file, a copy is placed in the cache folder.
Files in the cache are not encrypted; anyone with access to your Windows user
account and disk can read them.

The only registry access is a **read** of
`HKCU\Software\Microsoft\Windows\CurrentVersion\Themes\Personalize\SystemUsesLightTheme`,
used to pick icon colors for the taskbar thumbnail buttons. Nothing is written.

## 2. Network connections

LiteTune uses WinHTTP and honors your Windows system proxy settings. It connects
to:

- the feed addresses you subscribe to (RSS, Atom, JSON Feed), to refresh
  episodes,
- the media, subtitle and chapter URLs published by those feeds, to play and
  cache episodes,
- the image hosts referenced by feeds, to show cover art,
- the iTunes Search API (`itunes.apple.com`), only when you search for a podcast,
- ListenBrainz, only if you connect an account (see section 3).

There is no analytics, telemetry, advertising, crash reporting, update pinging,
or "phone home" behavior. LiteTune does not have — and does not contact — any
server operated by the developer.

## 3. Optional ListenBrainz integration

If you enter a ListenBrainz user token in Settings, LiteTune sends "now playing"
and listened-track submissions to `api.listenbrainz.org`, using that token as
the `Authorization` header, as described by ListenBrainz's own privacy policy.
The token is stored locally in your configuration as plain text. Logging out
removes it from your configuration. No other data is sent, and the feature stays
off until you connect an account.

## 4. Optional phone remote (local network only)

Settings → phone remote starts a small HTTP server **on your PC**. It is off by
default and stops when you turn it off or exit LiteTune.

- The server listens on **all network interfaces of your PC** (`0.0.0.0`) and uses
  the first free port of **80, 8080, 17532**; the page lists the LAN addresses to
  type on the phone. Because it is not limited to one adapter, it is reachable
  from every network your PC is connected to (including VPN or public networks)
  as long as the firewall allows it.
- A phone on the same network opens `http://<your-pc-address>:<port>/` and gets a
  control page, podcast/radio lists, and the audio of the episode currently
  playing on the PC (HTTP `Range` requests are supported).
- Traffic stays inside your local network. There is no cloud relay, no account,
  and no TLS; nothing is sent to the developer.
- To be reachable from the phone, LiteTune asks Windows for administrator
  approval to add an inbound firewall rule named **"LiteTune Phone"** for all
  network profiles, scoped to this executable. The rule is **not removed
  automatically**: it remains in Windows Firewall after you turn the feature
  off. Delete it in Windows Defender Firewall, or run
  `netsh advfirewall firewall delete rule name="LiteTune Phone"`, if you no
  longer want it.
- **The local server has no authentication or password.** Anyone who can reach
  the port on your network — for example other devices on the same Wi-Fi — can
  control playback, read your podcast titles, and stream the current episode.
  Enable it only on networks you trust (such as your home Wi-Fi) and turn it off
  on public or shared networks.

## 5. Scheduled shutdown

The scheduled-shutdown feature runs the Windows component `shutdown.exe` with
`/s /t 60 /f`. It gives a 60-second countdown; during that minute the shutdown
can be cancelled from LiteTune's own menu or from the phone remote page (which
runs `shutdown /a`), and the window title shows the remaining time. It
force-closes applications that do not exit on their own, which can discard
unsaved work. LiteTune does not touch power settings or Windows services.

## 6. Retention and deletion

- Cached audio, subtitles, chapters and feed data stay until you delete them.
  Automatic cache cleanup is optional (off by default) and configurable in
  Settings by age.
- The app can delete the cache of one episode, one feed, or all of it. Cached
  files can also be deleted with File Explorer.
- To remove everything, delete the executable together with the cache folder
  (and `feeds.ini`, if you use external configuration). Nothing is installed
  elsewhere, and no uninstaller is needed.
- Deleting a podcast feed removes its subscription entry; downloaded files are
  removed only when you clear its cache.

## 7. Children and third parties

LiteTune does not knowingly collect any personal information from anyone,
including children, because it collects no information at all. Data reaches third
parties only through the connections listed in sections 2 and 3 (podcast hosts,
Apple's iTunes Search API, ListenBrainz), and each is governed by its own privacy
policy.

## 8. Security

LiteTune is a native Win32 program without network-facing services except the
optional local phone server described in section 4. Feed and media content is
treated as untrusted input (parsed defensively, no script execution). Local
configuration and cache files are plain files protected only by your Windows
user account permissions.

## 9. Changes to this policy

If the application's behavior changes in a way that affects this policy, this
document is updated in the same repository and the date at the top is revised.
The full edit history is available in the repository's commit log.

## 10. Contact

Questions or corrections: open an issue at
<https://github.com/EARTH-CODE-42/LiteTune/issues>.
