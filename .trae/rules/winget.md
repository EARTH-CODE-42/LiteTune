# winget 清单要点

- `ShortDescription` 与 `Description` 是两个字段，都要有。reviewer 的 suggestion 可能把前者
  整行换成后者：点「Commit suggestion」前先看 diff，拿不准就手动改，改完本地 `winget validate`。
- `Description` 必须披露所有改系统行为：监听局域网端口（手机遥控）、自动加一条入站防火墙规则
  （关服务不删）、定时关机 60 秒可取消。只写「播客播放器」会被打回。
- `LicenseUrl` 锁到该版本 tag（1.x 是 MIT，2.0 起 GPL-2.0-or-later），不要指向 main。
- `PrivacyUrl` 用 main 分支的 `PRIVACY.md`：本地存了什么、是否跨设备/局域网、如何删除。
- `InstallerSha256` 用当次构建值；`PackageVersion` 与 mans 目录名一致。
- 一次只解决被指出的问题，逐条回复已如何修改，减少 review 轮次。
