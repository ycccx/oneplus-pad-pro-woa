# 音频可行性评估（SM8650 / OPD2404，2027-01-01）

> 状态：**M0 采集完成；ADSP PIL 冷启动（M1）与 GLINK 通道 + GPR 控制查询（M2）已在 Windows 真机打通**（`PMIC_RTR_ADSP_APPS` READY → `adsp_apps` OPEN → `APM_CMD_GET_SPF_STATE` 固件应答 SPF ONLINE）；扬声器出声与 PortCls 端点尚未实现。本文不含任何“已出声”结论。

## 1. 本机硬件事实（来自 OPD2404 原厂设备树，只读解析）

| 项 | 值 |
|---|---|
| 声卡 | `pineapple-mtp-snd-card`（`qcom,pineapple-asoc-snd`），`qcom,tdm-audio-intf=[1]`，`tdm-max-slots=8` |
| Codec | `WCD939x`（`qcom,wcd939x-codec`，I²C 13-0e，SoundWire rx/tx slave，复位 TLMM gpio107） |
| 功放 | **6× Awinic `aw882xx`**（`awinic,aw882xx_smartpa`），两条 GENI I²C：`0x00990000` 与 `0x0099c000`，地址均为 0x34 / 0x35 / 0x37；`sound-channel` 0/1/2/3/5/6（对应 6 扬声器） |
| 数字音频口 | TLMM **gpio121 = sck / gpio123 = ws / gpio122 = data0 / gpio124 = data1**（`i2s1_*`，function 1）；`oplus,speaker-i2s-id=1` |
| 其他 | WSA 宏（`wsa-macro`/`wsa2-macro`）在 base DT 中为 `disabled`；`spkr_13_sd_n` = TLMM gpio77（疑似功放/扬声器使能，待确认） |
| ADSP | `remoteproc-adsp@03000000`；GLINK label `adsp`、remote-pid=2、`mboxes=[66,3,0]`；通道 `PMIC_RTR_ADSP_APPS`、`qcom,gpr`（`adsp_apps`，spf_core reg 3 / audio-pkt reg 23 / q6prm reg 7）、`IPCRTR` 等 |

## 2. 为什么不能直接复用现成方案

同 SoC 的 Lenovo TB710FU 有一套完整的 WoA 音频开源实现（UEFI 侧启动 ADSP + Windows 侧 `tb710batt` GLINK/GPR + `tb710audio` PortCls），但与本机有三处硬差异：

1. **ADSP 启动缺口（最关键）**：caihong UEFI 不含 Qualcomm 厂商二进制（无 `PILDxe` / `uefipil.cfg` / `FULL_ADSP` 加载），ADSP 目前没有启动者。AudioReach / GPR / GLINK 全在 ADSP 上，所以这是音频的第一前置条件，不是功放或引脚问题。
2. **功放不同**：TB710FU 是 4× AW88461（一条 I²C + 4 个复位 GPIO + 自带 ACF 寄存器表）；本机是 6× AW882xx（两条 I²C、DT 无 reset-gpios、型号与 ACF 需从本机 Android 固件采集）。寄存器表/校准/通道不能照抄。
3. **Codec 同族**：WCD939x 与 TB710FU 的 WCD9395 同族，麦克风/耳机（SoundWire）可二期借鉴。

## 3. ADSP 启动的两条路线

- **路线 A（优先验证）**：Windows 驱动里调用 SCM/PAS 自己加载并启动 ADSP（参考公开的 SM8550 WoA 实现：`s23-windows-11` 的 `BootAdspFresh` / `SharkyWoA/QcomAudio` 的 ADSP PIL 代码）。优点：不改 UEFI、不刷写、失败只是驱动加载失败；与现有 ROOT\ 软节点驱动模式一致。未知：Windows 内核态调用 SCM 的通道是否通用、本机 TZ 是否放行（固件必须用本机 Android 自带的厂商签名 `adsp.mbn` / `adsp_dtb.mbn`）。
- **路线 B（兜底）**：在 caihong UEFI 里补 PIL（照 TB710FU：`PILDxe` + `uefipil.cfg` 的 `FULL_ADSP`/`FULL_ADSP_DTB` + 时钟投票）。优点：已被 TB710FU 验证。缺点：涉及 Qualcomm 厂商二进制（不符合 caihong 上游「不含厂商二进制」的政策，只能本地/私有构建）且每次验证要重启 RAM-boot。

## 4. 实施里程碑（M0 已完成，M1 ADSP 启动已完成，GLINK/GPR 控制通道已完成，最小出声进行中）

| 阶段 | 内容 | 验收 |
|---|---|---|
| M0 | Android 侧只读采集：ADSP 固件文件（`/vendor/firmware` 等）、AW882xx ACF/校准、功放芯片型号与在线数量、TDM/slot 配置、APPS-SMMU audio SID | 文件清单 + 日志归档 |
| M1a | 拉起 ADSP（PIL 冷启动：`PAS_INIT_IMAGE` + `PAS_MEM_SETUP` + `AUTH_AND_RESET`，SMP2P/QMP/RPMh） | 固件 `slave-kernel=0x6`（kReady\|kHandover）— ✅ 已通过（§4.2） |
| M1b | GLINK 通道（先被动 `PMIC_RTR_ADSP_APPS` READY，再 `adsp_apps` OPEN）+ GPR 纯查询 `APM_CMD_GET_SPF_STATE` | PMIC READY、adsp_apps OPEN、固件应答 SPF state=1 ONLINE — ✅ 已通过（§4.3） |
| M2 | 最小出声：AudioReach graph（WR_SHARED_MEM_EP→PCM_DEC→PCM_CNV→TDM_SINK）+ PRM 时钟 + I²S1 引脚 + 双 I²C 写 AW882xx，播 1 kHz | 扬声器实际出声 — 进行中 |
| M3 | PortCls WaveRT 端点（系统默认设备、音量/静音） | 设置→声音可见并可播放 |
| M4（可选） | WCD939x 麦克风 / 耳机（SoundWire） | 录音/耳机验证 |

## 4.1 M0 只读采集结果（2027-01-01，Android 侧）

- **ADSP 固件**：`/vendor/firmware_mnt/image/adsp.mdt` + `adsp.b00..b56`（缺 b24/b55）、`adsp_dtb.mdt` + `adsp_dtb.b00..b02`；离线校验 41 个 LOAD 段落在 `adspslpi` 预留 `0x9df00000+0x5280000` 内，dtb 段落在 `0x9de80000+0x80000` 内，段文件齐全、无重定位。Android 运行态 ADSP 正常运行（`remoteproc-adsp state=running`），GPR 域 spf_core/audio-pkt/q6prm 齐全。
- **功放**：6 只 **AW88261**（dmesg chip id 0x2113）全部在 Android 上 probe 成功 —— `i2c-7`（GENI `0x990000`）34/35/37 → `sound-channel` 0/2/6；`i2c-4`（GENI `0x99c000`）34/35/37 → 1/3/5；**无复位 GPIO、无中断脚**；校准检查关闭，re/f0 用默认值（6000 mΩ / 900）。
- **ACF**（`/odm/firmware/aw882xx_acf.bin`，4,976 B）：8 通道 music profile，每通道 57 对寄存器；通道间仅 `0x06/0x07/0x08` 不同，`0x07` 编码 TDM slot（0..7），`0x06/0x08` 分两组（ch0/1/4/5/7 与 ch2/3/6）。
- **拓扑**：声卡 `pineapple-mtp-snd-card`，扬声器后端 `TDM-LPAIF-RX-SECONDARY`（PCM 23，multicodec），TLMM gpio121/123/122/124 = `i2s1_*`，6 个 slot 为 {0,1,2,3,5,6}。
- **路线 A 静态验证通过**：公开的 SM8550 Windows 驱动 `s23-windows-11`（MIT）与 `QcomAudio`（AGPL-3.0）都在 Windows 内核里用 `smc #0` 调 SCM/PAS 自启 ADSP（PAS_ID: ADSP=1、ADSP_DTB=36；先 dtb 后主镜像；`PAS_INIT_IMAGE`/`PAS_AUTH_AND_RESET` 等），S23 真机实测播放通过，可直接作为 M1 改板底座（改 SM8650 的 carveout 地址/投票/SMP2P 等）。
- **内存前提**：当前启动镜像（ramfix-v3 变体）把 `PIL_Reserved` 截到 `0x9B000000` 并在高段放开，ADSP carveout（`0x9de80000..0xA3180000`）不在 Windows 内存图内，不会被 Windows 分配。

## 4.2 M1 ADSP PIL 启动实机验证（2027-01-01）

- **结果**：在 Windows 11 ARM64 26H2 桌面，通过分阶段 IOCTL 驱动（PnP 空闲，不动硬件；测试签名 ROOT 软节点 `ROOT\TB710ADSP`）依次执行 stage 1–9，全部返回 `0`，随后读 SMP2P `slave-kernel` 得到 **`0x6` = `kReady(0x2) | kHandover(0x4)`**，`kFatal(0x1)` 为 `0`，连续多次轮询稳定，过程无蓝屏。
- **修正 M0 两处误记**：① 离线细查 ELF phdr，`adsp` 实际有 **55 个 PT_LOAD 段**（`ph[1]..ph[55]`，含 2 个纯 BSS 零填充段）而非 41 个，与 `.b01..b55` 一一对应；② 所有 PT_LOAD 段 `p_flags` 均带 **`0x08000000`（`QCOM_MDT_RELOCATABLE`）**，因此 `INIT_IMAGE` 后必须调用 **`PAS_MEM_SETUP`**（本阶段已补上并在 PAS 36 与 PAS 1 上均返回 `0`）。
- **QMP/RPMh/SMP2P 实测细节**：AOSS QMP 位于 `0x0C300000`（magic `0x4D41494C`），邮箱 `DOWN` 状态值为 `0xFFFF0000`（不是 0）、`UP` 为 `0x0000FFFF`（Linux `qcom_aoss.c` 定义）；握手完成后 `load_state adsp on` 约 5 ms 被 AOP 取走。RPMh 在 RSC `drv@2`（`0x17A20000`，TCS 偏移 `0xD00`、stride `0x2A0`）的 **TCS1** 投票，`level_index(0x180)` 对应 `lcx` 索引 7、`lmx` 索引 4，`xo` 数据值为 3，投票后 TCS1 done 位正常置位。
- **踩坑：SMEM 跨分区 XPU 保护导致 `0x124` 蓝屏**：排查阶段 `status` 曾连续触发 `0x124 (0x11)`（WHEA / ARM64 SError）重启，最终用逐步写盘检查点锁定为遍历全部 SMEM 分区查 item 423 时读取了其它子系统的 XPU 保护私有分区。改为只查 APPS↔ADSP 和 GLOBAL（`0xFFFE`）后彻底解决。另外 SMEM item 423 中的历史崩溃字符串在热重启后不会自动清零，不能仅凭非空文本判断本次启动失败。
- **复现源码与说明**：见 [`tools/adsp_pil_probe/`](../tools/adsp_pil_probe/)。
- **当前边界与下一步**：ADSP 报告 `kHandover`（请求主机接管/服务其通道），必须在就绪后**立即接管 GLINK**，不宜长期无人服务地空转。（2027-01-01 晚更新：当天 17:19 的 Wi-Fi 掉卡已查明为网卡固件发送卡死触发 PLDR 自救、原版中断桥在复位窗口强行重开 MSI 导致驱动卸载，与 ADSP/GLINK 无关，见 [`docs/WIFI-WCN7850.md`](WIFI-WCN7850.md) 的 `tb710wcn` 补丁。GLINK 通道随后已按规则在真机接通，见 §4.3。）

## 4.3 GLINK 通道与 GPR 控制查询实机验证（2027-01-01 晚，驱动 v1.0.0.15）

- **结果**：在全新 RAM boot 的 Windows 上先按 stage 1–10 冷启 ADSP（`slave-kernel=0x6`），再依次执行：
  - stage 14：GLINK 初始化（SMEM 478 描述符 d[1]/d[0]/d[3]/d[2] 指向 FIFO 479/480；`QcomGlink` 状态机）并**只注册被动通道 `PMIC_RTR_ADSP_APPS`**（initiator=0）→ 日志 `glink state PMIC_RTR_ADSP_APPS UP lcid=1 rcid=8`，`sent=1 ack=1 rem=1 up=1 rint=6`（收到 6 个 remote intents），`ver=1/1`。
  - stage 15：确认 PMIC READY（up 且 remote intents>0）后才注册 `adsp_apps`（initiator=1）→ 日志 `late ack adsp_apps rcid=6` → `glink state adsp_apps UP lcid=2 rcid=6`，`rint=48`。
  - stage 16：在 `adsp_apps` 上发 GPR 纯查询 `APM_CMD_GET_SPF_STATE`（`opcode=0x01001021`，24 B 头，`src_port=0x2000`，`dest_port=1`，`token=0x77`）→ 固件回 `len=28 tok=0x77 op=0x02001007 w[0]=0x1`，即 `APM_CMD_RSP_GET_SPF_STATE`，**SPF state = 1（ONLINE）**，token 原样配对。
- **两条对移植者重要的固件行为**：
  1. ADSP 冷启后会在 GLINK 上**主动发 VERSION**（本机 RX FIFO 首帧即 `cmd=0 ver=1 features=7`）并**主动广播一批通道 OPEN**（实测 `pcie_drv`、`mhi_sat`、`IPCRTR`、`LOOPBACK_CTL_LPASS`、`fastrpcglink-apps-dsp`、`adsp_apps`、`PMIC_LOGS_ADSP_APPS`、`PMIC_RTR_ADSP_APPS`）。因此 `adsp_apps` 的远端 OPEN 可能早于我们的注册：若当时被当作 unknown 丢弃，之后 AP 主动 OPEN 只会得到 OPEN_ACK 而等不到对端 OPEN（`ack=1 rem=0` 永久半开）。修复：记录 unknown OPEN 的 `name→rcid`，通道注册后用该 rcid 补发 `OPEN_ACK`（`tools/adsp_pil_probe/QcomGlink.c` 的晚到 ACK 扩展）。
  2. 驱动重装/重跑时必须**避免在 ADSP 仍在运行时重跑 PAS `INIT_IMAGE`/`AUTH_AND_RESET`**：实测会令整机硬挂（SCM/TZ 不返回，无 bugcheck dump）。重启设备、重新 RAM boot 一个全新的 Windows 后从 stage 1 顺序执行即可；stage 9 在 `AUTH_AND_RESET(1)` 前（DSP halted）清零 SMEM 478 的 GLINK 索引，保证 ADSP 重启后 ring 从 0 开始。
- **边界**：本阶段没有配置任何 audio 端口、没有触碰功放；M2（最小出声）尚未开始。源码与更多踩坑见 [`tools/adsp_pil_probe/`](../tools/adsp_pil_probe/)。

## 5. 风险与结论

- 难度：**中高**（比 VPU 高——多了 ADSP 启动的固件/TZ 不确定性；比摄像头低——不需要 ISP/3A/AVStream 全新子系统，扬声器外放路径不依赖 SoundWire codec）。
- 最大风险集中在 ADSP 启动；功放部分有本机 Android 的 ACF/校准文件与 awinic 开源 HAL 可反推。
- 所有改动仍遵循项目约束：不动 Android 分区/数据、走测试签名与 ROOT\ 软节点、改前备份并留回滚路径、不破坏已修好的 GPU / Wi‑Fi / 蓝牙 / 触控。

## 4.4 M3/M4：扬声器出声验收（2027-01-02）

- **M3**：I2C 初始化 6 颗 AW88261（i2c-7=0x990000 → 0x34/0x35/0x37 = ch0/2/6；i2c-4=0x99c000 → 0x34/0x35/0x37 = ch1/3/5；仅 0x06/0x07/0x08 三对寄存器按通道不同，ACF 取自本机 `/odm/firmware/aw882xx_acf.bin`），TDM-LPAIF-RX-SECONDARY（TLMM gpio121/123/122/124，8 slot，6 slot {0,1,2,3,5,6}），1kHz 测试音逐颗验证 6 个扬声器均有声。
- **M4（pull-DMA + CPU-DSP）**：`tb710adsp` v1.0.0.31 — AudioReach `SH_MEM_PULL_PUSH_CFG` pull 硬件 DMA 环（122880 B = 8×15360 B，10 ms/块）+ `pad_dsp`（BSD-2-Clause，源自 xin1104/oneplus-pad-pro-macos `PadAudioDsp`，改写为内核 freestanding）在 CPU 上做分频/保护 DSP；泵线程 2 ms 轮询，首块 fade-in，停播后 2 块零排空再下电。`tb710aud` v1.0.0.5 — PortCls WaveRT + Topology 端点（`ROOT\TB710AUDIO\0000` = `OPD2404 Speakers`），`IOCTL_ADSP_STREAM_*` 桥接 `tb710adsp`。
- **实机结果**：全新 RAM boot 后 `adsp_ctl.exe run 1..10,13..20`（`dm=0x001FC3FE sv=0x6`）→ 端点 Enabled / Status OK / 默认播放设备；CoreAudio 音量可读写（4%→25%）；Edge 播放视频**有声音**。用户听感：**整体听感正常可接受，低概率出现异常（偶有噪音/短暂破音）；起播瞬间可能较差（疑与当时 GPU 卡顿相关，kmd_0017 修复后待复验）**。
- 源码：`tools/adsp_pil_probe/`（tb710adsp.c / pad_dsp.c / aw88261_acf_table.h / adsp_ctl.c，stage 1–25）、`tools/adsp_pil_probe/aud_m4/`（tb710aud.cpp / tb710aud.inf）。
