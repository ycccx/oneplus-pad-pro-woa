# tools/keys：OPD2404 电源键 / 音量键用户态 helper

`caihongkeys_daily.cs`（C#，.NET Framework 4.x `csc /target:winexe` 编译为 `caihongkeys_daily.exe`）
读取本机既有驱动 `caihongkeys.sys` 上报的按键事件（设备接口，PWR / VOLUP / VOLDOWN）：

- **音量 +/−** → `SendInput` 发送 `VK_VOLUME_UP (0xAF)` / `VK_VOLUME_DOWN (0xAE)`（带 EXTENDEDKEY 扫描码 0x2E/0x30），由系统调当前默认播放设备的音量（配合 `tb710aud` 的 `OPD2404 Speakers` 端点即调扬声器音量并显示 OSD）。
- **音量键长按**：按下即触发一次，按住超过 500 ms 后每 120 ms 自动连发（release 不再重复触发）。
- **电源短按** → 未锁屏：`LockWorkStation()` + `SC_MONITORPOWER 2`（熄屏）；已锁屏（`OpenInputDesktop` 判断）：`SC_MONITORPOWER -1` + 鼠标微动唤醒。

注意：必须运行在**交互会话 session 1**（explorer 所在会话）；从 SSH/WMI 直接拉起会落在 session 0，
`SendInput` 返回 0、`LockWorkStation` 返回 False。做法：注册计划任务 `ONLOGON` 再 `schtasks /run`。

真机验证（2027-01-02）：音量键正常（含长按连发，已部署）；电源键短按锁屏+熄屏成功；已锁屏唤醒分支未复测。
