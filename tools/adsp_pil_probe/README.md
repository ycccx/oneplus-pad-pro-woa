# adsp_pil_probe：OPD2404（SM8650）ADSP PIL 分阶段启动验证工具（M1）

> 实测状态：在一加平板 Pro（OPD2404，Windows 11 ARM64 26H2，caihong UEFI）上完成 stage 1–9 冷启动，ADSP 固件通过 SMP2P 报告 `slave-kernel = 0x6`（`kReady | kHandover`，`kFatal = 0`）。**仅完成 ADSP 启动与固件存活验证，尚未打通 GLINK/GPR 或扬声器出声。**
> 驱动设计：PnP 启动**完全不碰 ADSP 硬件**，所有动作只由用户态 `adsp_ctl.exe run <stage>` 按步触发，前一步失败拒绝进入下一步；每步落盘 checkpoint。

## 前置条件
1. 固件：从本机 Android `/vendor/firmware_mnt/image/` 取出原厂 `adsp.mdt`、`adsp.b00..b56`、`adsp_dtb.mdt`、`adsp_dtb.b00..b02`，放到 `C:\caihong\adsp\fw\`（必须使用该设备自己的厂商签名固件）。
2. 头文件/依赖：`QcomScm.h`、`QcomRpmh.h`、`QcomRpmh.c` 取自 UniXNU `UniXNU/UniXNU-sm8550-common`（BSD-2-Clause-Patent）；最小 ntoskrnl 声明（`win_nt_min.h` / `winsheng_klog.h`，或使用仓库 `QcomIris` 工具链中的同类最小头）。用 `build.sh` 交叉编译 `tb710adsp.sys` 与 `adsp_ctl.exe`。
3. 开启 `testsigning`，自签 `tb710adsp.sys` 和 `tb710adsp.cat` 后通过 `pnputil /add-driver` + 软节点 `ROOT\TB710ADSP`（硬件 ID `ROOT\TB710ADSP`）安装，再用 `UpdateDriverForPlugAndPlayDevices`（FORCE）或重启绑定。
4. 每次重装/重启 PnP 驱动会使驱动内 `done_mask` 归零，需重新按 `1 -> 2 -> 3 -> 4 -> 5 -> 6 -> 7 -> 8 -> 9` 顺序执行。

## 阶段说明与实测记录（2027-01-01）
| Stage | 动作 | 实测结果 |
|---|---|---|
| `status` | 只读 SMEM（仅查 APPS↔ADSP 和 GLOBAL `0xFFFE` 两个安全分区） | `rc=0` |
| `run 1` | 在 APPS↔ADSP SMEM 分配/初始化 item 429 SMP2P（`master-kernel`），IPCC `0x00030002` kick | `rc=0` |
| `run 2` | AOSS QMP（`0x0C300000`）通道 OPEN（从 `0xFFFF0000` DOWN 握手到 OPEN），发送 `{class: image, res: load_state, name: adsp, val: on}` | `rc=0`，5 ms 内被 AOP 取走 |
| `run 3` | RPMh TCS1（RSC base `0x17A20000` + `0xD00`，stride `0x2A0`）投票 `lcx`/`lmx`（`level_index(0x180)`）与 `xo=3` | `rc=0`，TCS1 done 位置位 |
| `run 4` | PAS 36（`adsp_dtb`）`INIT_IMAGE` + `MEM_SETUP`（base `0x9DE80000`，span `0xE000`） | `x0=x1=0`（可重定位镜像必须 `MEM_SETUP`） |
| `run 5` | 写 DTB `.b01` 段到 `0x9DE80000`（WriteCombined） | 首字回读 `0x4C474643`（`CFGL`） |
| `run 6` | `PAS_AUTH_AND_RESET(36)` | `x0=x1=0` |
| `run 7` | PAS 1（`adsp`）`INIT_IMAGE` + `MEM_SETUP`（base `0x9DF00000`，span `0x5280000`） | `x0=x1=0` |
| `run 8` | 写 55 个 PT_LOAD 段（`ph[1]..ph[55]` ↔ `.b01..b55`，纯 BSS 段清零）到 `0x9DF00000` | 首字 `0x5800C00E` 与本地固件一致 |
| `run 9` | `PAS_AUTH_AND_RESET(1)`（ADSP 上电解复位） | `x0=x1=0` |
| `run 10` | SMP2P 特性协商 / restart ACK 并读取 `slave-kernel` | `ex0 = 0x00000006`（`kReady(0x2)\|kHandover(0x4)`，无 Fatal） |
| `run 12` | 只读 QMP 探针（独立诊断用） | `rc=0` |
| `run 13` | 只读检查 APPS↔ADSP SMEM 分区 item 与 GLINK 描述符 | `rc=0`（启动后可见 ADSP 分配了 item 443 和 RX FIFO 480） |

## 重要踩坑记录（对其它移植者也有参考价值）
1. **SMEM 跨分区读取触发 `0x124`（`WHEA_UNCORRECTABLE_ERROR`，参数 `0x11`）**：SMEM 里其它子系统私有分区受 XPU 硬件保护，遍历全部 TOC 分区读数据会触发 External Abort（SError）直接蓝屏。只能查本机 APPS↔ADSP 和 GLOBAL（host id `0xFFFE`）等明确授权的分区。
2. **可重定位镜像必须调 `PAS_MEM_SETUP`**：本机 `adsp.mdt` 和 `adsp_dtb.mdt` 的 PT_LOAD 段 `p_flags` 均含 `0x08000000`（`QCOM_MDT_RELOCATABLE`），在 `INIT_IMAGE` 后必须调 `PAS_MEM_SETUP(pas, base, span)`，否则可信固件认证/启动上下文不完整。段放置地址按 `base + (pa - minPa)`（relocatable）规则。
3. **用户态程序要用标准 CRT 工具链编译**：ARM64 上手工 freestanding msvc clang 链出的 EXE 若缺 `.pdata`/`.reloc` 节会直接报 `0xC000007B` 无法加载；用 `llvm-mingw` 的 `aarch64-w64-mingw32-clang` 编标准 `main()` 最稳妥。
4. **NT 文件读 EOF**：`ZwReadFile` 读到文件末尾返回 `STATUS_END_OF_FILE (0xC0000011)`（`NT_SUCCESS` 为假），不要把已读字节当失败丢弃；先 `ZwQueryInformationFile(FileStandardInformation)` 取文件精确大小。
