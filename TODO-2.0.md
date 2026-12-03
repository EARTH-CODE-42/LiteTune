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

- [ ] `LICENSE` 改为 GPL-2.0 全文，新增 `COPYING`；README 与关于框注明
- [ ] `third_party/miniaudio.h` + `miniaudio.c` 入库（记录版本号）
- [ ] `third_party/faad2/`（`libfaad` 源码 + `include` + `COPYING`）入库
- [ ] 编译命令加入 third_party 源文件；确认 `-Os -s` 后体积
- [x] 修复 `main.c` 多个 UTF-8 BOM（9 字节 → 3 字节），GCC 才能正常编译
- [ ] README 编译说明同步（资源 + third_party + 链接库）

## P1 播放层（新文件 `play_audio.c` / `play_audio.h`）

- [ ] `PbPlayer`：Open（本地 / http / icecast）、Play / Pause / Stop / Seek / SetRate
- [ ] HTTP 拉流：**用 WinHTTP 流式读取**（spike 为求快用了裸 socket，仅支持 http；正式版必须走 WinHTTP 才支持 https 电台）+ Range 续传 + 超时 + 断线重连
- [ ] Icecast：IFY metaint、metadata 解析、曲目变化回调
- [ ] 解码：MP3（dr_mp3）/ AAC + HE-AAC（FAAD2）/ OGG（stb_vorbis）；ADTS 切帧
- [ ] 输出：WASAPI 主，DirectSound / WinMM 兜底（老机、XP 目标）
- [ ] 环形缓冲 + 播放时钟 + underrun 处理
- [ ] PCM 旁路：真电平表、录制、静音裁剪的公共入口
- [ ] 倍速：WSOLA 变速不变调（播客与电台通用）
- [ ] 替换 `main.c` 中全部 MFPlay 调用点（电台 / 播客 / 续播 / 探测）
- [ ] 设置项：自动重连、重连延迟、最多重试、缓冲秒数

## P2 打磨（原 1.10 清单）

- [ ] 过滤框文本偏上：`EM_SETMARGINS` / 字体度量调垂直居中
- [ ] 简介区按钮行右对齐审计，与下方列表左右边距一致
- [ ] 音量滑块底部 2px 指示条（2.0 有 PCM 后可升级为真电平）
- [ ] 电台曲目列表接入 `g_epFilter`
- [ ] 点击电台曲目 → 简介显示曲目名 + 完整本地时间（年月日 时:分），右键复制
- [ ] 重连去重：`RadioAppendCurrentTrack` 同曲目跳过
- [ ] `radio_hist.txt` 7 天自动淘汰
- [ ] 电台当前曲目异步查 iTunes，命中则简介显示封面 / 艺人
- [x] 清理缓存窗口溢出（1.9 已修正）

## P3 功能（原 1.11 / 1.12 候选）

- 电台录制到 `cache\radio_rec\`，整段一个文件
- Radio-Browser 按名称搜索电台
- 手机遥控加电台：`/radios` + `/radio?i=N`，`/audio` 改 chunked
- 桌面字幕 → 迷你播放器（`g_subBarKind=3`），±15 换成音量 / 收藏
- Last.fm scrobble（只存 `session_key`，听满 50% 才提交）
- 电台 m3u 导入 / 导出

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
