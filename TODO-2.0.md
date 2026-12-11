# LiteTune 2.0 开发待办

> **开工指南**：说"开工"时先读完本文件，按 P0 → P3 执行，完成打勾；新想法先进候选区讨论。
> 编译见 README，零警告才交付冒烟。源码主文件 `main.c`，按函数名 grep。
> 1.9 已发布（见 `release-notes-1.9.md`），1.8 及更早记录在 `TODO-1.8.md`。

## 已拍板的决策（不翻案）

- **许可**：MIT → **GPL-2.0**（2026-12-03 用户拍板；已发布的 1.x 保持 MIT，2.0 起为 GPL-2.0，不可逆）
- **引擎**：`miniaudio`（公有域）+ `FAAD2`（GPL-2.0）静态编入，**不引入第三方 DLL**
- **实测依据**：spike 已用 SomaFM missioncontrol（HE-AAC 128kbps）跑通——Icecast + ICY + ADTS + FAAD2 + miniaudio 全链路正常；增量 **+710 KB**（miniaudio 452 + FAAD2 258）
- **体积预期 ~1 MB**：README 的"约 300 KB""不依赖第三方 DLL"等卖点需重写口径
- **电台倍速**：2.0 用自建重采样实现（原"明确不做"作废）
- **缓冲 / 预缓冲 / 超时**：自建 HTTP 层后可调（原"不做"作废）
- **不做**：DSP / 均衡器（可再议）；本轮不承诺跨平台（架构不阻断，但不投入）

## P0 前置（不改变播放行为，可单独提交）

- [x] `LICENSE` 改为 GPL-2.0 全文，新增 `COPYING`；README 与关于框注明
- [x] `third_party/miniaudio/`（`miniaudio.h` v0.11.26；实现由 `main.c` 内 `MINIAUDIO_IMPLEMENTATION` 一次编译）入库
- [x] `third_party/faad2/`（`libfaad` 源码 + `include` + `COPYING`，v2.11.4）入库
- [x] 编译命令加入 third_party 源文件；确认 `-Os -s` 后体积
      （实测 916,480 字节，较 1.9 的 296,960 增加约 605 KB）
- [x] 修复 `main.c` 多个 UTF-8 BOM（9 字节 → 3 字节），GCC 才能正常编译
- [x] README 编译说明同步（中英双语：单 `main.c` + miniaudio 头 + `libfaad.a` + `-ldsound`）

## P1 播放层（实现已合并进 `main.c`，仓库不再有 `play_audio.c/.h`）

> 进度：引擎已接入 `main.c`（播客 / 电台 / 续播 / 暂停 / seek / 倍速 / 音量全部走新引擎），
> `-Wall -Wextra` 零警告编译通过；MF 仅保留给 `ProbeAudio` 做元数据探测。
> 修复：miniaudio 探测失败路径无条件调用 `onSeek`，直播流会崩溃——现在始终传 `DecSeek`
> （直播分支把“回起点/丢弃前向字节”实现为成功），MP3 显式指定编码，启动后不再闪退。

- [x] `PbPlayer`：Open（本地 / http / icecast）、Play / Pause / Stop / Seek / SetRate
- [x] HTTP 拉流：WinHTTP 流式读取（支持 https）、超时、断线重连（播客播放本地缓存，暂不需要 Range）
- [x] Icecast：ICY metaint、metadata 解析、曲目变化回调
- [ ] 解码：MP3（miniaudio/内置 dr_mp3）+ AAC/HE-AAC（FAAD2）+ ADTS 切帧已完成；OGG Vorbis 已接入 stb_vorbis v1.25，待用户用真实电台验证
- [x] 输出：WASAPI 主，DirectSound / WinMM 兜底（miniaudio 自带）
- [x] 环形缓冲 + 播放时钟 + underrun 处理
- [x] PCM 旁路：真电平表、录制、静音裁剪的公共入口
- [x] 倍速：WSOLA 变速不变调（播客与电台通用）
- [x] 替换 `main.c` 中全部 MFPlay 调用点（电台 / 播客 / 续播 / 探测；探测仍用 MF）
- [x] 播放设置弹窗（设置菜单 → 播放缓冲与重连）：缓冲容量 1–30 秒、预缓冲为容量百分比 5–95%、
      重连延迟 0–10 秒（0.5 步进）、重连次数 关/1–10 次/无限，全部滑块调节；
      配置键 `radiobuf` / `prebufpct` / `reconmax` / `recondelay`，旧 `prebuf` 毫秒值按 5 秒容量折算；
      重连参数立即生效，容量与预缓冲下次开台生效，仅电台使用

## P2 打磨（原 1.10 清单）

- [x] 过滤框文本偏上：`EM_SETMARGINS` / 字体度量调垂直居中
- [x] 简介区按钮行右对齐审计：按钮行贴面板右缘，与另两列工具按钮同一条右基线；
      列表为自绘滚动条带让出 8px。逐项核对后判定无需改动（2026-12-08）
- [ ] 音量滑块底部 2px 指示条（2.0 有 PCM 后可升级为真电平）
- [x] 电台进度条改为缓冲槽：蓝色填充=缓冲余量，细刻度=预缓冲阈值，右侧 `+x.xs`；
      余量 <0.5 秒转橙色；本地播客进度条逻辑不变
- [x] 电台曲目列表接入 `g_epFilter`
- [x] 点击电台曲目 → 简介显示曲目名 + 完整本地时间（年月日 时:分），右键复制
- [x] 重连去重：`RadioAppendCurrentTrack` 同曲目跳过
- [x] `radio_hist.txt` 7 天自动淘汰
- [x] ListenBrainz：设置菜单弹窗，User Token 连接 / 注销与状态显示，电台曲目、播客剧集、
      正在听 三个开关；电台听满 60 秒记 listen，播客半程或 4 分钟（至少 30 秒）；
      全部后台线程上传，配置键 lbtoken / lbuser / lbradio / lbpod / lbnow
- [x] 电台搜索（Radio-Browser，仿播客搜索）：电台页加号 → 输入名称搜出列表，
      选中即带出流地址与台名；也可直接粘 http(s) 流地址添加；无结果静默空列表
      （复用订阅搜索的 ListView / 自绘滚动条 / 悬停提示，mode 5）
- [x] 按钮 tooltip 裁字修复：`WM_SETFONT(g_font)` + `TTM_SETMAXTIPWIDTH(-1)`（按钮与标题栏 tooltip），
      解决"播放/暂停"按默认字体算宽被裁成"播放/暂"
- [x] 清理缓存窗口溢出（1.9 已修正）
- [x] ListenBrainz 上传白名单（已拍板）：仅勾选的电台 / 播客上传，listen 与 playing_now
      都遵循；**空名单 = 完全不上传**（无需兼容 1.9，1.9 无上传功能）；播客按 feed、电台按 url；
      列表多选右键批量切换（仿"收藏选中的 N 集"，如"取消 N 个播客上传到 ListenBrainz"）；
      弹窗只显示统计（已允许 N 个电台 / M 个播客）+ 清空白名单；取代原 lbradio/lbpod/lbnow 三开关语义
      （实现：配置键 `lbwradio`/`lbwpod`，多行十六进制哈希；判定在 `LbBeginTrack`）
- [x] 白名单列表视觉标记：电台右侧小蓝点、播客封面右侧下方（剧集数下方）小蓝点；
      电台正在播放保持原蓝条+蓝名不变；切换后立即重绘

## P3 功能（原 1.11 / 1.12 候选）

- [x] 电台录制到 `cache\radio_rec\`，整段一个文件：电台列表右键正在播放的台 →
      「录制当前电台 / 停止录制」；引擎新增原始压缩流旁路 `PbSetRawSink`，
      直接写 AAC/MP3/OGG 原流（已剥离 ICY 元数据），按编码给后缀，台名+时间戳命名；
      切台/停止自动结束录制，手动停止弹出保存路径
- [x] 录制视觉提示与兜底：录制中标题栏前缀 `● REC`、电台行右侧红色 `REC`、
      状态栏「正在录制：台名」；切台/停止/流断开/出错自动落盘并在状态栏提示保存路径，
      点关闭按钮退出时弹窗告知保存位置，系统关机走 WM_ENDSESSION 静默落盘
- [x] 手机遥控加电台：`/radios`（JSON 列表，`cur` 标记正在播放）+ `/radio?i=N`（手机选台→电脑播放），
      手机页面新增电台按钮列表；`/audio` 电台分支走 `Transfer-Encoding: chunked` 直播中继——
      引擎新增第二条原始流旁路 `PbSetRawRelay`（与录制 `rawSink` 独立，可同时录制+手机出声），
      把已剥离 ICY 的原流按编码推给手机 `<audio>`（MP3→audio/mpeg，OGG→audio/ogg，其余 audio/aacp）；
      客户端断开 / 切台 / 停止自动解绑并收尾 chunk，`g_pbGen` 代号防碰已销毁实例

- 桌面字幕 → 迷你播放器（`g_subBarKind=3`），±15 换成音量 / 收藏
- Last.fm scrobble（只存 `session_key`，听满 50% 才提交）
- 电台 m3u 导入 / 导出

## 候选区（讨论中，未排期）

- 电台当前曲目异步查 iTunes（简介显示艺人 / 封面）：简介是纯文本 EDIT，无封面位；
  封面需新增显示位，位置待定，先不做。

- 电台缓冲细粒度填充：`SrcFillRaw` 里 `WinHttpReadData` 是阻塞批量返回，导致 ring 余量阶梯式跳涨
  （与 XMPlay 小碎片平滑增长不同），网络抖动时更易跌破预缓冲触发卡顿。候选方案：改用
  `WinHttpQueryDataAvailable` 小步循环，有多少解多少，缓冲增长更平滑。需评估 CPU 与复杂度。
- ListenBrainz 上传前查 MusicBrainz / ListenBrainz 是否有条目，有才传：倾向**不做**。
  冷门/新音乐没条目会丢掉真实记录；解析错误应靠 `LbSplitTitle` 校准而非查询过滤；
  MB search 有速率限制。更可控的替代是本地"忽略曲目名单"（不上报匹配某关键词的曲目）。
- （来自 issue #1 第三方改版，解压于 %TEMP%\lt_mod）可借鉴的小改动，讨论后再排期：
  ① 剧集列宽自适应（日期/时长按字宽度量、标题吃剩余宽，手动拖宽记千分比；配置 cwauto/cwp）；
  ③ 已缓存视图 met_<hash>.txt 侧车元数据（无 ID3/订阅已删时也能显示播客名/标题/时长）；
  ④ 播客列表下沿残影（WM_PAINT 全量铺底 + DRAWITEM IntersectClipRect + 下沿窄带标脏）；
  ⑤ 字体 GetTextFace 回读校验 + 简介 EDIT 字体自愈。
  不吸收：财联社专用源（专用接口+md5/sha1，维护成本）、自定义分类 Tab（行号映射大改）、
  换 64 位工具链（破坏 32 位底线）。

## 风险与提醒

- **播放稳定性可能倒退**：新引擎与成熟 MFPlay 存在差距，建议保留"兼容模式（MFPlay）"开关或先灰度
- **体积口径**：约 300 KB → ~1 MB，宣传语与 badge 需同步
- **GPL 不可逆**：2.0 之后的版本都必须是 GPL-2.0
- **1.9 冒烟未闭环**：以下四项发布前请确认
  - 格式串、两级 tooltip、表头排序箭头及重启后保留
  - 缓存齐全时启动显示"就绪"，缺缓存才出现"正在加载订阅"
  - 禁用音频设备时播客 / 电台提示一致
  - 空闲 / 播放电台的内存与连续切台稳定性

## 明确不做

- **DSP（均衡器 / 音效）**：可再议，2.0 不排期
- **跨平台**：架构不阻断，但本轮不投入
- **边下边播**、**跳过片头片尾 / 按播客自动缓存 / 睡眠淡出**：用户暂缓
