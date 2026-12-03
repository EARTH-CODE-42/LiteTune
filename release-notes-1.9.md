# LiteTune 1.9.0

> **极简、绿色便携的 RSS 播客播放器** —— 纯 C + Win32，单文件、约 300 KB，Win7–Win11 32/64 位通用。

## 下载

- [LiteTune.exe](https://github.com/EARTH-CODE-42/LiteTune/releases/download/v1.9.0/LiteTune.exe)（约 300 KB，绿色单文件，Win7–Win11 32/64 位通用）
- 使用说明见 [README.md](https://github.com/EARTH-CODE-42/LiteTune/blob/main/README.md)

---

## 主要改动

### 网络收音机（全新）
- 左侧新增「电台」分类，与播客并列；点击电台即播，进度区显示「直播中」
- 每个电台使用**独立播放会话**，切台不打断界面、不阻塞操作
- 解析 ICY 元数据，显示电台名、当前曲目、真实码率
- 支持 Icecast / Shoutcast 直连流（MP3、AAC）

### 曲目历史
- 自动记录每首曲目的播放时间；中间列表即曲目历史，可点列头排序
- **同一列再点一次切换升/降序**，方向与排序方式重启后保留
- 时间列显示为「周X/时:分」，七字符等宽，一眼看清什么时候播过
- 悬停可看完整曲名

### 配置瘦身：曲目历史搬去缓存
- 曲目历史不再写进 `LiteTune.ini`，改为独立文件 `cache\radio_hist.txt`
- 配置从此只装「私人数据的最小集合」：电台地址、名称、收藏、上次播放
- 旧版本 ini 里的 `hist=` 行会被自动忽略，升级无需手动清理

### 缓存清理
- 清理对话框新增「电台历史」类型
- 选「全部缓存文件」时会一并清掉电台曲目历史

### 内存与性能
- Media Foundation 改为**延迟初始化**：不播放时空闲私有内存从约 94 MB 降到 20–26 MB
- 封面按实际显示尺寸解码（列表 / tooltip 各自取最长边等比缩放），大幅减少位图占用

### 界面修复
- 电台曲目表头原先只能升序，现支持升降切换
- 排序后绿色播放标记跑到旧位置 —— 改为按 URL 重新定位
- 启动续播时进度条为空、总时长缺失 —— 修复延迟初始化导致的音频探测失败
- tooltip 缩略图被压扁 —— 改回等比缩放
- 电台切到播客时 tooltip 被缩得很小 —— 每次显式设定窗口尺寸
- 列表封面被压扁 —— 保持原比例居中绘制
- 清理缓存窗口内容溢出边界 —— 保持窗口尺寸不变，改为紧凑两列排布

---

## 兼容

- Windows 7 SP1 / 8 / 8.1 / 10 / 11，32 位与 64 位均可运行
- 配置文件格式向下兼容，直接覆盖 exe 升级即可，订阅、缓存、收藏都保留
- 依赖系统自带的 msvcrt / Media Foundation / WinHTTP，**不引入任何第三方 DLL**

---

## What's New in 1.9.0

### Internet Radio
- New **Radio** section beside podcasts; click a station to play, the progress area shows "LIVE"
- Each station uses an isolated playback session, so switching never blocks the UI
- Parses ICY metadata to show station name, current track and the real bitrate
- Works with Icecast / Shoutcast direct streams (MP3, AAC)

### Track History
- Every played track is recorded with its timestamp; the centre list is the track history
- **Click the same column again to flip ascending / descending**, and the direction persists across restarts
- Timestamps render as "Weekday/HH:MM" for a fixed-width, at-a-glance view
- Hover to see the full title

### Slimmer Config
- Track history moved out of `LiteTune.ini` into `cache\radio_hist.txt`
- The config now holds only the essentials: station URLs, names, favourites, last played
- Legacy `hist=` lines in the ini are ignored automatically — no manual cleanup needed

### Cache Cleanup
- The cleanup dialog gains a "Radio history" item
- "All cache files" now removes the track history too

### Memory & Performance
- Media Foundation is now initialised lazily: idle private memory drops from ~94 MB to 20–26 MB
- Artwork is decoded at its displayed size (episode list / tooltip each scale to their own longest edge), cutting bitmap memory sharply

### UI Fixes
- Radio track header could only sort ascending — now toggles both directions
- Playing-row marker jumped to a stale index after sorting — now re-located by URL
- Resumed playback showed an empty progress bar and missing duration — fixed the lazy-init probe failure
- Tooltip thumbnails were squashed — restored proportional scaling
- Switching from a radio to a podcast shrank the tooltip — the size is now set explicitly every time
- List artwork was squashed — now drawn centred with its original aspect ratio
- The cleanup dialog overflowed its bounds — kept the window size, rearranged into a compact two-column layout

---

## Compatibility

- Windows 7 SP1 / 8 / 8.1 / 10 / 11 (32-bit and 64-bit)
- Config format stays backward compatible — just replace the exe; subscriptions, cache and favourites are kept
- Uses only built-in msvcrt / Media Foundation / WinHTTP — **no third-party DLLs required**
