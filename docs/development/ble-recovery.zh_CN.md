<p align="right">
  <strong>简体中文</strong> · <a href="ble-recovery.md">English</a>
</p>

# 常驻 BLE Recovery

AI Passport 会把 8 MB Flash 的最后 1 MB（`0x700000`–`0x7fffff`）永久保留给 Recovery。定制的二级 bootloader 会在开机时检测 GPIO 0（上键）；持续按住五秒后，bootloader 会直接加载固定地址上的 Recovery，不依赖当前分区表。因此，即使升级中断或分区表损坏，仍可重新进入恢复模式。

第一次迁移需要使用数据线，把 `FoloToy-AI-Passport-BLE-Recovery-full.bin` 从 `0x0` 刷入一次。之后通过官方小程序和 BLE 更换玩法，不会覆盖 bootloader 或 Recovery 区域。

## 兼容现有 `0x0` 固件

社区作者继续上传普通的 ESP 合并固件，并保持从 `0x0` 刷入的格式，不需要额外制作 OTA 版本。小程序会：

1. 从官方 API 下载原始合并固件；
2. 校验 SHA-256 和 ESP 应用镜像 checksum；
3. 读取 `0x8000` 的分区表；
4. 选择可启动应用，并保留非系统数据分区的名称、subtype、flags 与实际资源内容；
5. 自动把这些分区重排到 `0x700000` 以下，加入永久 Recovery 分区，并生成新的分区表；
6. 通过带确认的 BLE 写入逐分区传输，每个分区都再次校验 SHA-256；
7. 最后提交分区表，然后重启。

如果应用与实际资源内容无法放入 Recovery 之前的空间，小程序会拒绝刷入。使用 ESP-IDF 分区名称查找数据的固件可以自动兼容；如果某个固件绕过分区 API、直接硬编码 Flash 绝对地址，仍可能需要单独的兼容规则。

## 恢复操作

1. 关闭 AI Passport。
2. 按住上键，同时开机。
3. 持续五秒，屏幕显示 `READY` 后松开。
4. 在小程序中进入任意玩法，选择“通过蓝牙安装”，扫描并选择 `AI-Passport-OTA`。
5. 保持手机靠近并确保设备不断电，直到设备重启。

Recovery 不启用 Wi-Fi，也不接收账号凭证。生产环境的来源可信度仍依赖 HTTPS 和官方 API 返回的固件摘要；本功能不会自动启用 Secure Boot。
