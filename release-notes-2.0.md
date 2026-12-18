# LiteTune 2.0.0

> **极简、绿色便携的 RSS 播客 + 网络电台播放器** —— 纯 C + Win32，单文件、约 1 MB，Win7–Win11 32/64 位通用。

## 下载

- [LiteTune.exe](https://github.com/EARTH-CODE-42/LiteTune/releases/download/v2.0.0/LiteTune.exe)（约 1 MB，绿色单文件，Win7–Win11 32/64 位通用）
- 使用说明见 [README.md](https://github.com/EARTH-CODE-42/LiteTune/blob/main/README.md)（[中文](https://github.com/EARTH-CODE-42/LiteTune/blob/main/README.zh-CN.md)）

---

## 主要改动

### 播放引擎（2.0 重写）
- Media Foundation 退出播放路径，改为自建引擎：miniaudio 输出（WASAPI 主，DirectSound / WinMM 兜底），
  dr_mp3 / FAAD2 / stb_vorbis 解码，支持 MP3、AAC / HE-AAC、OGG Vorbis
- 自建 HTTP 拉流层：Range 断点续传、环形缓冲、播放时钟与 underrun 处理、直播断线自动重连
- 播客与电台共用 WSOLA 倍速（0.5x–3.0x），切倍速不断音

### 边下边播（新）
- 与网页视频一致：**数据只进内存缓冲，不落盘**；只有右键「下载」才写缓存文件
- 进度条蓝色段标出已下载区间；**播放中定位不会清掉旧缓冲**，拖回看过的地方直接读内存
- 拖到未缓冲位置时按 `Range` 从该处补下载、对齐 MP3 帧头后重建解码器，重新出声
- 起播不等大封面 ID3（直接跳到音频起点）；总时长优先用 RSS 的 duration，探测到首帧后校正
- 续播直接跳到每集「上次听到」位置，未缓冲处同样走 Range 续拉，不再退化成从头播

### 自定义分类 Tab（新）
- 播客列表上方新增与剧集表头同高的 chip 条（全部 / 各分类 / +），两栏第一行齐平
- 空白处右键新建、双击改名、右键「重命名 / 清空 / 删除」，拖动 chip 调顺序（松手才落位）
- 播客右键「归入分类」或直接拖到 chip 上（多选批量）；拖出播客面板 = 从该分类移除；
  再点一次它已在的分类也等于移出
- chip 溢出时按鼠标横坐标映射滚动，拖动靠近边缘线性加速；悬停显示「名称 (播客数)」
- 退出后记住上次选中的分类（`feeds.ini` 的 `[tabs]` / `lastcat`）
- OPML 导入可问「放进当前分类」，导出可按分类分组为 `<outline text="分类名">`

### 界面
- 按钮扁平化 + 悬停反馈；页签激活改为底部 2px 强调条
- 进度条改 4px 细轨 + 6px 圆点（不再挡蓝色缓冲段），点轨道即跳、松手立即出声
- 音量条改 8px 无把手圆角实心条（仿 xmplay），电平条紧贴其下随声跳动
- 倍速改为 9 档下拉直选（当前档打勾，按钮带下拉箭头，状态行显示「倍速 1.5x」）
- 剧集日期列只显示 `YYYY/MM/DD`，完整时间走悬停提示；时长列按字体自适应，`01:51:36` 不再裁字
- 剧集拖动排序改为标准模型：拖动中只画插入线，松手才提交一次；列表边缘线性加速自动滚动
- 桌面字幕窗升级为迷你播放器控制条（扬声器 + 音量条 + ±15 秒 / 播放 / ★收藏 / 关闭）
- 修掉音量条与电平条在长时间播放后消失的 GDI 句柄泄漏

### 电台与手机遥控
- 新增 Radio-Browser 台库搜索；曲目历史 7 天自动过期；ListenBrainz 上传（需自己填 token）
- 电台录制：右键「录制当前电台」，录音列在电台列表虚拟项里，可回放
- 电台播放时，「章节」tab 与桌面字幕窗显示当前曲目的「艺术家 - 曲目」，随换曲自动刷新
- 播客 / 电台右键菜单统一：复制地址靠前，ListenBrainz 与删除类操作统一放在分隔线之后
- 电台列表 m3u 导入 / 导出（VLC / foobar2000 可直接打开）

### 系统与清理
- 定时关机改为提前 60 秒发出请求，期间可从菜单或手机遥控页取消（`shutdown /a`）
- 「清理缓存与程序痕迹」对话框：提供「删除 LiteTune Phone 防火墙规则」手动入口，
  以及「恢复出厂设置并退出」（清订阅 / 配置 / 缓存 / 防火墙规则后退出，删 exe 即无痕）
- 缓存布局调整：主动下载的播客音频与字幕 / 章节进 `cache\podcasts\`，电台录音进
  `cache\radio_rec\`；旧版留在根目录的字幕 / 章节启动时自动迁移
- 批量缓存计数跨批次累计；系统消息框按钮文字跟随界面语言

## 兼容与升级

- Windows 7 SP1 / 8 / 8.1 / 10 / 11，32 位与 64 位均可运行
- `feeds.ini` 向下兼容：配置键只增不改，旧配置直接可用；订阅、收藏、上次听到都会保留
- **缓存不保证兼容 1.x**：`cache\` 目录可以整目录删除后重建（只影响已下载音频）
- 用 winget 升级时，若配置是内嵌在 exe 尾部，便携 exe 会被整体替换并带走内嵌订阅——
  升级前请切到外挂 `feeds.ini` 模式或导出配置备份
- 许可自 2.0 起为 GPL-2.0-or-later（1.x 已发布版本仍为 MIT）；依旧零第三方 DLL

---

## What's New in 2.0.0

### Playback engine (rewritten)
- Media Foundation is out of the playback path: a built-in engine (miniaudio output, WASAPI first
  with DirectSound / WinMM fallback; dr_mp3 / FAAD2 / stb_vorbis decoding) handles MP3, AAC /
  HE-AAC and OGG Vorbis
- Own HTTP layer with Range resume, ring buffer, playback clock, underrun handling and
  auto-reconnect for live streams; podcasts and radio share WSOLA speed control (0.5x–3.0x)

### Stream-as-you-play (new)
- Episode data stays **in memory** while streaming — nothing is written to disk unless you
  right-click → Download
- The blue range on the progress bar shows downloaded segments and survives seeking;
  jumping to an un-buffered spot resumes with an HTTP `Range` request and rebuilds the decoder
- Startup skips huge cover-art ID3 tags; duration comes from the feed first, then the first frame
- Resume jumps straight to the saved position, even when that part is not buffered yet

### Custom category tabs (new)
- A chip strip above the podcast list: create from the empty area, double-click to rename,
  right-click to rename / clear / delete, drag chips to reorder
- File podcasts by context menu or by dragging them onto a chip (multi-select supported);
  drag them out of the pane to remove them; the strip scrolls itself near the edges
- Tooltip shows "name (episode count)"; the last selected category is remembered
- OPML import can drop new feeds into the current category; export can group by category

### UI
- Flat buttons with hover feedback; tabs use a 2px accent bar
- Minimal progress bar (4px track + 6px dot) that no longer hides the buffered range
- Handle-less 8px volume bar with a level meter hugging its bottom edge
- Speed picker with 9 presets in a drop-down; date column shows `YYYY/MM/DD`, duration column fits
- Episode reordering uses an insertion line and commits once on mouse-up
- Desktop subtitle window upgraded into a mini player bar (volume, ±15 s, play, favorite, close)
- Fixed a GDI handle leak that made the volume bar and level meter disappear after long playback

### Radio & phone remote
- Radio-Browser station search, 7-day track history, optional ListenBrainz scrobbling
- Record the current station; recordings show up as a virtual item in the radio list
- While a station plays, the Chapters tab and the desktop subtitle window show the live
  "artist - title", refreshed on every track change
- Podcast and radio context menus now follow the same order: copy URL near the top, with
  ListenBrainz and all delete actions grouped below the separator
- m3u import / export for the radio list

### System & cleanup
- Sleep timer now issues shutdown 60 seconds ahead with a cancellable grace period
- "Clean cache and app traces" dialog can remove the LiteTune Phone firewall rule manually and
  reset the app to factory state before quitting
- Cache layout split into `cache\podcasts\` and `cache\radio_rec\`; legacy subtitles / chapters
  are migrated on startup

## Compatibility

- Windows 7 SP1 – 11, 32-bit and 64-bit
- `feeds.ini` stays backward compatible (keys are only added, never renamed)
- **The cache is not guaranteed to be compatible with 1.x** — deleting `cache\` is safe
- Licence is GPL-2.0-or-later from 2.0 on (released 1.x builds stay MIT); still zero third-party DLLs
