# winget 提交清单与经验教训

> 适用：向 `microsoft/winget-pkgs` 提交 LiteTune 清单（PackageIdentifier 形如 `Lincos.LiteTune`）。
> 经验来源：1.2.1.0 PR #456785 的 review 往返（reviewer：denelon）。每次发版前逐条核对。

## 0. 发版前的代码/文档核对（决定清单里写什么）

清单里的 `Description`、`PrivacyUrl` 内容必须与真实代码行为一致，提交前先核对：

- **默认缓存目录**：`%TEMP%\LiteTune\`（非 exe 同目录）；用户可在设置里改。
- **手机遥控**：绑定 `INADDR_ANY`（所有网卡），端口 80/8080/17532，**无鉴权**；首次启用会提权加一条入站防火墙规则（`netsh advfirewall`，`profile=any`），**关闭服务/退出程序都不会自动删规则**（设计如此，避免正常使用时弹 UAC）。
- **不写注册表**：只读一次 `SystemUsesLightTheme` 判断系统主题；不写 HKCU/HKLM。
- **无遥测、无联网上报**：ListenBrainz 上传是用户主动填 token 才发生，且只在白名单内。
- **定时关机**：`shutdown /s /t 60 /f`，60 秒内可取消（1.x 历史版本是 15 秒，属历史事实，旧包不改）。

这些事实同时是隐私政策（`PRIVACY.md` / `PRIVACY.zh-CN.md`）的口径，两边要同步。

## 1. 清单字段（每条都要 reviewer 挑不出毛病）

### LicenseUrl —— 必须指向不可变的版本 tag
- 当 `main` 分支的 LICENSE 与**正在提交的版本**的许可不同时，`LicenseUrl` 必须锁定到该版本的 tag，例如：
  `https://github.com/EARTH-CODE-42/LiteTune/blob/1.2.1/LICENSE`
- **不要**写 `/blob/main/LICENSE`：2.0 起 main 是 GPL-2.0-or-later，而 1.x 历史版本是 MIT，写 main 会让 1.x 包的许可指向错误内容。
- 提交前用 `curl -I` 或浏览器确认返回 200，且页面内容确实是该版本的许可文本。
- `License:` 字段保留人类可读名（如 `MIT License` / `GPL-2.0-or-later`），与 LicenseUrl 指向的内容一致。

### Description —— 必须披露所有"修改系统"的行为
winget 要求 `Description` 如实披露会改动系统状态的能力。对 LiteTune 至少写清：
- 监听局域网端口（手机遥控，入站连接）；
- 会添加一条 Windows 入站防火墙规则；
- 定时关机功能会调用系统关机（且有取消窗口）。

只写"播客播放器"会被 reviewer 打回。

### PrivacyUrl —— 处理本地数据的应用必填
- 只要应用持久化任何本地数据（缓存、配置、电台历史），就需要 `PrivacyUrl`。
- URL 必须稳定、返回 200，且内容覆盖：本地存了什么、是否跨设备/局域网传输、保留多久、如何删除、安全边界。
- 产品级隐私政策放 `main` 分支即可（它描述当前产品行为，不随某一版本 tag 变），例如：
  `https://github.com/EARTH-CODE-42/LiteTune/blob/main/PRIVACY.md`

### 不要丢字段：ShortDescription 与 Description 是两个不同字段
- `ShortDescription`（简短一行）与 `Description`（可多行）**都要有**，不能互相替代。
- reviewer 的 suggestion 可能只给了 `Description` 而删掉了 `ShortDescription`——见下条。

## 2. 流程教训：GitHub "Commit suggestion" 不要盲点

PR #456785 中，reviewer 的一条 suggestion 把 `ShortDescription` 整行替换成了 `Description`。如果直接点绿色 **Commit suggestion**，清单会变成：
- 缺少必填字段 `ShortDescription`；
- 出现重复/冲突的 key；
→ `winget validate` 失败，白跑一轮。

**规则**：点 suggestion 之前，先点开 "Files changed" 里那条建议的 diff，确认它没有误删相邻字段。拿不准就**手动改**：保留 `ShortDescription`，只替换 `Description` 的值，再单独加 `PrivacyUrl`。改完本地跑一遍 `winget validate`。

## 3. 本地校验命令

提交前在本地（装好 winget）跑：
```
winget validate <manifest.yaml>
```
有报错先修到全过，再 push。版本目录结构、InstallerUrl、InstallerSha256 都要对得上。

## 4. 2.0 发版提交时的专项核对

2.0 相对 1.x 有几处会牵动清单，发版前专门过一遍：

- **许可**：`License` → `GPL-2.0-or-later`；`LicenseUrl` 锁定到 2.0 的 tag（如 `/blob/2.0.0/LICENSE`），不要指向 main 以外的历史 MIT。
- **Description 关机口径**："15-second" → "60-second"（1.2.1 包仍写 15-second，那是历史事实，不回改旧包）。
- **版本号 10 处同步**：见 `release-hygiene.md`。清单 `PackageVersion` 与 manifests 目录路径一致。
- **PrivacyUrl**：保持产品级 main 链接（2.0 的隐私政策已覆盖新行为：缓存不落盘、手机遥控鉴权现状等）。
- **InstallerUrl / Hash**：指向 GitHub Release 资产的稳定直链，换资产后重新算 SHA256。
- **Description 披露**：确认 2.0 新增的系统行为（若有）都写进去了。

## 5. Review 迭代纪律

- reviewer 每条意见逐条核对并在回复里说明已如何修改，不要漏。
- 一次只解决被指出的问题，不夹带无关改动，减少 review 轮次。
- 被要求澄清时，用客观事实回复，不要在 PR 里讨论内部未拍板的决策。
