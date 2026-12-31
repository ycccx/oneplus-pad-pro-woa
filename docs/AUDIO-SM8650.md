# 音频可行性评估（SM8650 / OPD2404，2027-01-01）

> 状态：**调研评估完成，尚未实施**（截至本文件写入时，本机音频未出声）。本文件只做可行性、路线、工作量与风险说明，不含任何实测出声结论。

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

## 4. 实施里程碑（尚未开始）

| 阶段 | 内容 | 验收 |
|---|---|---|
| M0 | Android 侧只读采集：ADSP 固件文件（`/vendor/firmware` 等）、AW882xx ACF/校准、功放芯片型号与在线数量、TDM/slot 配置、APPS-SMMU audio SID | 文件清单 + 日志归档 |
| M1 | 拉起 ADSP + GLINK/GPR 通道（移植 tb710batt 的 `\Device\TB710ADSP` IOCTL），`GET_SPF_STATE` 返回 0 | 驱动日志 `GlinkReady=1`、APM 应答 |
| M2 | 最小出声：AudioReach graph（WR_SHARED_MEM_EP→PCM_DEC→PCM_CNV→TDM_SINK）+ PRM 时钟 + I²S1 引脚 + 双 I²C 写 AW882xx，播 1 kHz | 扬声器实际出声 |
| M3 | PortCls WaveRT 端点（系统默认设备、音量/静音） | 设置→声音可见并可播放 |
| M4（可选） | WCD939x 麦克风 / 耳机（SoundWire） | 录音/耳机验证 |

## 5. 风险与结论

- 难度：**中高**（比 VPU 高——多了 ADSP 启动的固件/TZ 不确定性；比摄像头低——不需要 ISP/3A/AVStream 全新子系统，扬声器外放路径不依赖 SoundWire codec）。
- 最大风险集中在 ADSP 启动；功放部分有本机 Android 的 ACF/校准文件与 awinic 开源 HAL 可反推。
- 所有改动仍遵循项目约束：不动 Android 分区/数据、走测试签名与 ROOT\ 软节点、改前备份并留回滚路径、不破坏已修好的 GPU / Wi‑Fi / 蓝牙 / 触控。
