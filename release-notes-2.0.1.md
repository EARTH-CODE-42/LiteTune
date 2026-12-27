# LiteTune 2.0.1

> 2.0 的修复版本：补充 M4A 播客与 HLS 电台支持，修正边下边播字幕同步、手机网页播放与多处界面问题。

## 下载

- [LiteTune.exe](https://github.com/EARTH-CODE-42/LiteTune/releases/download/v2.0.1/LiteTune.exe)（约 1 MB，绿色单文件，Win7–Win11 32/64 位通用）
- 使用说明见 [README.md](https://github.com/EARTH-CODE-42/LiteTune/blob/main/README.md)（[中文](https://github.com/EARTH-CODE-42/LiteTune/blob/main/README.zh-CN.md)）

## 修复与改进

- **M4A 播客**：支持常见 MP4/M4A 容器中的 AAC / HE-AAC，包含边下边播、定位与本地缓存播放；HTTP 301/302/307 重定向可正常跟随。已用喜马拉雅 `https://www.ximalaya.com/album/128487033.xml` 实测。
- **HLS 电台**：支持 `.m3u8` 播放列表（MPEG-TS 封装的 AAC / HE-AAC），直播列表播完自动重拉、从上次的分片接着放，不再“放不了”。已用 `https://ngcdn002.cnr.cn/live/gsgljtgb/index.m3u8` 实测；AES-128 加密与 fMP4 分片暂不支持（会明确提示格式不支持）。
- **电台录音**：录音列表（「已录制电台」）右键与播客「已缓存」对齐——「清理录制电台...」直接打开清理界面并只勾选「电台录音」、「打开缓存文件夹」进 `radio_rec`；单条录音右键可播放/暂停、复制缓存链接、删除录音、打开文件位置；本地 ADTS 录音现在**支持拖动进度条**（按首帧码率估算总时长，定位后重建解码器）。
- **清理缓存与痕迹**：新增「电台录音」勾选项，原「音频」改名为「播客音频」，去掉「电台历史」（占空间极小，不再单独清理）。
- **边下边播字幕同步**：定位时不再把片头 ID3v2（常含封面）计入音频字节映射，修复字幕比声音提前数秒的问题。
- **手机 Phone speaker**：打开网页会自动拉流并预缓冲，但只有用户点击播放按钮才出声；桌面换集后会重连新音频流。
- **手机网页**：修复剧集列表偶尔为空、Radio Stations 长列表不能滚动等问题。
- **界面提示**：外挂字幕开关增加 tooltip；倍速 tooltip 显示当前倍率并随语言切换更新；修复 tooltip 中 `g/q/p/y` 下伸部被裁切。
- **其他**：修复首次启动右侧提示偶发空白；默认预缓冲比例由 40% 调为 75%；空列表提示与播客页统一为「还没有××，右键空白处添加××」句式；「清理缓存与痕迹」窗口的标题栏在暗色模式下改为深色；清理界面默认只勾选可安全重新生成的内容（不勾「电台录音」）。

## 兼容与升级

- Windows 7 SP1 / 8 / 8.1 / 10 / 11，32 位与 64 位均可运行。
- `feeds.ini` 继续向下兼容；单文件、零第三方 DLL。
- 用 winget 升级时，若配置内嵌在 exe 尾部，便携 exe 会被整体替换并带走内嵌订阅；升级前请切到外挂 `feeds.ini` 模式或导出配置备份。
- 许可：GPL-2.0-or-later。

---

# LiteTune 2.0.1 (English)

A maintenance release for 2.0, adding M4A podcasts and HLS radio, and fixing streaming subtitle sync, phone playback and several UI issues.

## Download

- [LiteTune.exe](https://github.com/EARTH-CODE-42/LiteTune/releases/download/v2.0.1/LiteTune.exe) — portable single file, about 1 MB, Windows 7–11 (32/64-bit)

## Fixes and improvements

- **M4A podcasts**: plays common MP4/M4A files containing AAC or HE-AAC, including streaming, seeking and cached playback; HTTP redirects are followed. Verified with `https://www.ximalaya.com/album/128487033.xml`.
- **HLS radio**: plays `.m3u8` playlists (AAC / HE-AAC in MPEG-TS); the live playlist is reloaded and playback resumes after the last played segment. Verified with `https://ngcdn002.cnr.cn/live/gsgljtgb/index.m3u8`. AES-128 encrypted and fMP4 segments are not supported yet (reported as an unsupported format).
- **Radio recordings**: the "Recorded stations" row now has the same context menu as the podcast "Cached" row — "Clear recordings..." opens the cleanup dialog with only "Radio recordings" checked, and "Open cache folder" goes straight to `radio_rec`; a single recording can be played, copied as a path, deleted or revealed in Explorer, and local ADTS recordings can now be **seeked** (duration estimated from the first frame's bitrate, decoder rebuilt after seeking).
- **Clear cache and traces**: adds a "Radio recordings" option, renames "Audio" to "Podcast audio" and drops "Radio history" (it takes almost no space).
- **Streaming subtitle sync**: leading ID3v2 data (often cover art) is no longer counted as audio when mapping a seek position to a byte offset, fixing subtitles running several seconds ahead.
- **Phone speaker**: the web page connects and buffers automatically, but audio starts only after the user presses Play; switching episodes reconnects the stream.
- **Phone web UI**: fixes an occasionally empty episode list and scrolling in long Radio Stations lists.
- **UI hints**: adds a tooltip for the subtitle-window toggle, shows the current rate in the speed tooltip, updates it after language changes, and prevents clipped descenders in tooltip text.
- **Other**: fixes an occasionally blank first-run description pane, changes the default prebuffer level from 40% to 75%, makes the empty-list hints read consistently ("No … yet. Right-click the empty area to add …"), gives the cleanup window a dark title bar in dark mode, and only pre-checks safely regenerable content there (radio recordings stay unchecked).

## Compatibility and upgrading

- Windows 7 SP1–11, 32-bit and 64-bit; one executable with no third-party DLLs.
- Existing `feeds.ini` files remain supported.
- Before a winget upgrade, switch embedded configuration to external `feeds.ini` mode or export a backup: upgrading replaces the portable exe together with any configuration embedded in it.
- License: GPL-2.0-or-later.
