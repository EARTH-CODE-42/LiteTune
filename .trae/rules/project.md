# LiteTune 项目约定

## 开工

- 说「开工」→ 先读根目录 `TODO-2.0.md`，按 P0 → P3 做，完成打勾；新想法进「候选区」。
- 「已拍板 / 明确不做」不翻案，除非用户主动改。
- 编译命令在 `README.md` 顶部。全工程只有 `main.c` 一个自有源文件（播放引擎在文件末尾），
  按函数名 grep 定位，不记行号。第三方只允许 `.h` 或预编译静态库。

## 代码

- 中文注释；可选出参必须判空。
- 奥卡姆剃刀：不做无需求的抽象，可读性优先于省字节；精简体积先看 `size.exe` 的 text 段。
- 已知坑：隐藏原生滚动条会让 ListView 丢滚轮；owner-draw 按钮要挂 `SubclassForFontWheel`，
  否则暗色下闪白。

## 自测与提交

- 不自行运行程序、播放或截图；只做静态检查 + 零警告编译，冒烟交用户。
- 崩溃用用户给的事件日志偏移 + `objdump` 定位，最小复现也交用户执行。
- 不自行 commit / push；提交信息中文 `fix:` / `feat:` / `chore:` + 简短正文。

## 发版（默认用户自己发布）

1. **版本号 10 处**：main.c 关于框中英 2 处 + WinHTTP UA 2 处；resource.rc
   FILEVERSION/PRODUCTVERSION 2 处 + 两语系字符串 4 处。改完重新 `windres` 生成 `resource32.o`。
2. **零警告构建**，记下 exe 字节数与 SHA256。
3. **文案同步**：中英 README（版本徽章、首段、格式列表、官网链接）、当次 `release-notes-x.y.z.md`。
4. **GitHub Release**：commit → tag `vX.Y.Z` → 传 `LiteTune.exe` → 发布说明用 release-notes。
5. **SourceForge**：`-Version x.y.0` 指定目录；换资产先删后传。代理失效加 `-c http.proxy=`；
   无 `gh`，用 REST API + `git credential`（token 不回显）。
6. **官网统计**：`python "docs/update_litetune(更新统计数据).py"`（SF 403 时 `--offline`），
   提交 `docs/index.html` 与 `litetune-downloads.svg` / `litetune-sf-cache.json`。
7. **winget**：`winget/X.Y.Z.0/` 三份清单 → `winget validate` → 提 PR（要点见 `winget.md`）。
8. **收尾**：删本地 release-notes（历史以 GitHub Releases 为准），清临时文件；用户素材不删。

## 兼容底线

Win7–11 32/64、单个 32 位 exe、零第三方 DLL、2.0 约 1 MB、配置向下兼容。
