# 电源管理：电池电量显示 + CPU 调频/温控（SM8650 / OPD2404）

状态（2027-01-02，OPD2404 实机验证）：只读电池电量与 PEP 原生调频/温控均已生效。

## 1. 只读电池（`tools/tb710batt/`）

- 目标：像笔记本一样在 Windows 显示电量百分比（不需要电压/电流/温度细节）。
- 做法：独立 Battery-class minidriver `tb710batt.sys` v1.0.0.1，通过现有 `tb710adsp` 的 `IOCTL_ADSP_RUN_STAGE(stage=23, arg=0)` 每 5 秒只读查询 ADSP battmgr（owner 0x800A / opcode 0x30）：`ex0` = 容量 0.01%，`ex1` = 状态（1 充电 / 2 放电 / 3 未充电 / 4 满）。
- 安全边界：只读。`SetInformation` 返回 `STATUS_NOT_SUPPORTED`，不发任何充电/控制命令，不修改 ADSP 驱动。
- 容量换算：设计容量 9492 mAh × 3890 mV = 36923 mWh（`FullChargedCapacity`/`DesignCapacity`）。
- 结果：PnP `OnePlus Pad Pro Battery (ADSP battmgr, read-only)`（`ROOT\TB710BATT`）OK，`Win32_Battery` 返回 `OPD2404 Battery` 与实时百分比，重启自启正常；日志 `C:\Windows\tb710batt.log`。
- 安装：`pnputil /add-driver tb710batt.inf /install` 后按 `install_batt` 流程创建 `ROOT\TB710BATT` 设备（需先在设备上信任测试签名证书）。
- 注意：`tb710adsp` 的 GLINK/stage 调用是单线程串行的（`g_Busy`），本驱动复用其 IOCTL，不与其并发抢通道。

## 2. CPU 调频 / 异构调度 / 温控（`tools/tb710pep/`）

### 2.1 这是什么

`tb710pep.sys` 是注册到 Windows PoFx 的 **PEP（Platform Extension Plugin）**：由系统自带 FxPPM 下发处理器性能请求，PEP 直接写 SM8650 EPSS 硬件（4 个 CPU 域 + L3 域），并读取 TSENS 做闭环温控；不再需要用户态轮询调频驱动。

### 2.2 本机拓扑（重要）

OPD2404 是**标准 8 核 SM8650（1+3+2+2，A720 分高低两个簇）**，不是 6 核版：

| 域 | 核心 | 最大频率 | 备注 |
|---|---|---|---|
| DOM0 (0x17D91000) | c0,c1 | 2266 MHz | 2× Cortex-A520 |
| DOM1 (0x17D92000) | c5,c6 | 2957 MHz | 2× Cortex-A720-L（低频 A720） |
| DOM2 (0x17D93000) | c7 | 3302 MHz | 1× Cortex-X4 |
| DOM3 (0x17D94000) | c2,c3,c4 | 3149 MHz | 3× Cortex-A720-H（高频 A720） |

- 核心归属/频率表**运行时从 MPIDR 与 EPSS LUT 读取**，不写死；启动日志会打印 `Active CPUs=8: c0(hw0->d0) ...` 与每个域 `states ... MHz perf=...`。
- 参考代码（TB710FU）只作为起点，其域标签与相对性能刻度不能直接用于本机 8 核分裂簇；本仓库版本（v1.2.5-opd2404）已按本机拓扑修正注释并重新调刻度。

### 2.3 相对性能刻度（HeteroScale）

`pep_logic.h: PepDomainTopPerf()` 默认：

| 域 | 核心 | 默认 Perf | 说明 |
|---|---|---|---|
| DOM0 | 2× A520 | 500 | 能效簇 |
| DOM1 | 2× A720-L | 780 | 低配 A720 |
| DOM2 | 1× X4 | 1000 | 最高容量 |
| DOM3 | 3× A720-H | 840 | 高配 A720 |

可通过注册表 `HKLM\SYSTEM\CurrentControlSet\Services\tb710pep\Parameters` 的 `PerfD0..PerfD3`（100..1000，0=用默认值）覆盖，无需重编译。`HeteroScale=0` 则全部归一为 1000。

实测观察（Geekbench 6 CPU，Windows 11 26H2 build 26300）：
- 未装 PEP + 触摸忙等时：1521 / 5129（历史值）。
- PEP v1.2.3（未调刻度）v1.2.4 调刻度后：**1913 单核 / 6628 多核**（Geekbench Browser `19666105`）；同代 Android 8 Gen 3 参考约 1930 / 6139（OnePlus 13R），属于原生同级水平。
- 把 A720/A520 的 Perf 压到 100 可强制单线程基准落到 X4，但单核仅 1845、多核降到 6417 —— 说明单纯"把大核拉满"没有收益，保持区分度的真实刻度最好。
- GB6 单线程在调刻度后仍可能被 Windows 放到 A720-H 簇上运行（单核分数与 X4 实测同量级），这是 Windows 调度器根据当前 P-state 有效性能选核的行为，不是频率没拉起。

### 2.4 关键参数与加载方式

- 服务：`sc create tb710pep type= kernel start= system error= ignore group= Base binPath= "System32\drivers\tb710pep.sys"`，**必须 `start=system` 且 `group=Base`**（`demand` 启动时 FxPPM 不再向 PEP 派发处理器通知，日志 `prep=0/...`，且会把四域 park 在最低频）。
- Parameters（REG_DWORD）：`Disable=0`、`ScaleL3=1`、`ScaleDdr=0`（**必须 0**，与 ADSP GLINK / Iris 的 RPMh TCS2 冲突）、`ThermalCap=1`、`MaxTempC=80`、`TouchBoost=1`、`LaunchBoost=1`、`HeteroScale=1`、`PerfD0..3=0`。
- ACPI CPU 设备名：`PepParseAcpiCpuDeviceId()` 同时接受 `\_SB.CPU0..7`（本机极简 ACPI，9 字符）与 `\_SB.SYSM.CLUS.CPUx`（≥10 字符）。
- 温控：TSENS 三路采样 + 3 点中值 + 热预算滑窗（1000→下限 350），`MaxTempC` 默认 80°C；超过 96°C 热点保护会快速降预算，回落到阈值以下自动恢复；`PEP_NOTIFY_PPM_PERF_CONSTRAINTS` 上报热限制，`PEP_NOTIFY_PPM_QUERY_DISCRETE_PERF_STATES` 上报离散频点。
- 触摸/启动提频：`TouchBoost` / `LaunchBoost` 在注册的 WNF/IOCTL 通知时短时抬高 A720/L3 下限。
- L3：`UpdateL3FromDomains()` 按活跃域最高频率 × 比例投票，显示关闭时回落到最低档。

### 2.5 构建与安装

- 源码：`tools/tb710pep/{tb710pep.c, pep_logic.h, wdm_pep.h, test_pep_math.c}`（源自 TB710FU-WOA，MIT，见同目录 LICENSE）。
- 构建（Linux / clang-21 + lld-link + WDK 26100 ARM64 libs；`ntoskrnl.lib hal.lib libcntpr.lib bufferoverflowfastfailk.lib`）：
  ```sh
  clang --target=aarch64-pc-windows-msvc -std=c11 -O2 -Wextra -Werror -ffreestanding \
        -fno-stack-protector -fno-exceptions -mno-outline-atomics -mgeneral-regs-only \
        -c tb710pep.c -o tb710pep.obj
  lld-link /DRIVER /SUBSYSTEM:NATIVE,10.0 /ENTRY:DriverEntry /NODEFAULTLIB /MACHINE:ARM64 \
        /DYNAMICBASE /RELEASE /OUT:tb710pep.sys tb710pep.obj <wdk-libs>/ntoskrnl.lib ...
  osslsigncode sign -certs cert.pem -key key.pem -h sha256 -in tb710pep.sys -out tb710pep_signed.sys
  cc -std=c11 -O2 test_pep_math.c -o test_pep_math && ./test_pep_math   # ALL PASSED
  ```
- 部署：替换 `C:\Windows\System32\drivers\tb710pepN.sys` 并 `sc config tb710pep binPath= ...`（或直接从设备管理服务配置），确认签名 Valid、`sc qc` 为 SYSTEM_START/Base，重启后看 `C:\Windows\tb710pep.log`：`TB710PEP v1.2.5-opd2404 starting`、`Active CPUs=8 ...`、每域 `states=..MHz`、`PoFxRegisterPluginEx: OK`、`STAT ... prep=8/.. reg=8 qCap=8 qPerf=8 ... err=0`。

### 2.6 排障速查

- `prep=0/..`：服务不是 system start，或 ACPI CPU DeviceId 没被解析（看日志 `SEEN[]`，本机应为 `\_SB.CPU0..7`）。
- 四域长时间锁 365/499/480 MHz：CPU 设备被拒 + PEP 空闲 park 兜底；检查 `SEEN` 与 `prep`。
- 蓝屏 0xA0/0x605：PEP 未遵守 `PEP_DPM_PREPARE_DEVICE` 必须返回 TRUE 的契约；本版本已按该契约处理。
- 想临时停用不卸载：`Parameters\Disable=1` 后重启（服务会返回配置错误，FxPPM 走默认 ACPI 路径）。
