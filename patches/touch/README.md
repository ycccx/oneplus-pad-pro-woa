# caihongtouch 触控驱动补丁（dllimport 修复 + INT 门控空闲节流）

针对 [ABC9118/caihong-UEFI](https://github.com/ABC9118/caihong-UEFI) 的 `scripts/stage3-drivers/touch/`（`caihongtouch`，基线 v1.4.0.37）的两处修复。

| 编号 | 文件 | 内容 |
|---|---|---|
| 0001 | `wdm_arm64.h` | 给 `PsThreadType` 声明加 `__declspec(dllimport)`，修 bugcheck `0x1E (0xC0000005)` 开机必崩 |
| 0002 | `caihongtouch.c` | INT 门控空闲时真正的忙等（CPU7 恒 100%）→ 约 1.2 s 无 INT 后改为 `DelayMs(1)` + 单次 GPIO 采样；并加 12 字节 `TouchTextAlignPad()` 保 `.text` 8 字节对齐 |

## 0001 — `PsThreadType` 缺 dllimport → 开机 bugcheck 0x1E

**现象**：用 clang/lld（LLVM 21，`aarch64-pc-windows-msvc`，上游 `build.bat` 同参数 `-O0`）重编译的 `caihongtouch.sys` 每次开机在极早期崩掉（没有 `caihongtouch.log`、System 事件日志空白），随后自动重启回到别的系统。minidump + 事件 1001 显示：

```
0x0000001E (0xffffffffc0000005, <eip>, 0, 0xf9461e10f00001f0)
```

第 4 参数正好是 `PsThreadType` 那个 12 字节导入跳转 thunk 的头两条指令（`f00001f0` = `adrp x16`、`f9461e10` = `ldr x16,[x16,#…]`）。

**根因**：`wdm_arm64.h` 里

```c
extern POBJECT_TYPE *PsThreadType;      /* 没有 dllimport */
```

clang 把它当普通外部数据符号，生成 `adrp x8, PsThreadType; ldr x8, [x8, :lo12:PsThreadType]`；lld 把 `PsThreadType` 解析成 `.text` 末尾的 ARM64 导入跳转 thunk，于是这 8 字节 load 读出来的是**跳转 thunk 的机器码**（`0xf946xxxxf00001f0`），不是 `POBJECT_TYPE` 指针。`TouchLaunchThread()`（`TouchStartHw` 里 chip-id 读成功后必走）把它传给 `ObReferenceObjectByHandle(..., *PsThreadType, ...)` 解引用 → 访问违例 → `0x1E`。

**修复**：`__declspec(dllimport) extern POBJECT_TYPE *PsThreadType;` → clang 改走 `__imp_PsThreadType` IAT 槽（`PAGEOFFSET_12L __imp_PsThreadType`），读到的才是真正的 `POBJECT_TYPE` 指针。

> 注：上游 CI 用别的 clang/lld 版本编出的 305560 字节产物没有暴露这个问题，但用 LLVM 21 工具链按 README 的 `build.bat` 自编译就会触发。打上本补丁即可（对原产物无行为差异）。

## 0002 — INT 门控空闲忙等（CPU7 100%）→ 空闲 1 ms 睡眠节流

**现象**：屏幕亮着、不碰触屏时，`caihongtouch` 的轮询线程把一个核吃满（实测 `\Processor Information(0,7)\% Processor Time` 恒 100%，System 线程 120 Running，StartAddress 落在 `caihongtouch.sys`），导致 Geekbench 6 只有单核 1521 / 多核 5129（多核倒退到 8 Gen 2 水平）、且无谓发热。

**根因**：`NvtArmVoteStep()` 成功 arm 后 `IntGated=TRUE, IntIdleValid=TRUE`；主循环里 `gatedDense` 为真时**跳过 `DelayMs()`**，每轮做 16 次 `KeStallExecutionProcessor(125µs)` + GPIO162 电平采样，没有 INT 就 `continue`——永远空转（v1.4.0.28/29 引入的“INT 密集采样”副作用）。

**修复**（新增 `TOUCH_DENSE_IDLE_LIMIT 600`，即约 1.2 s）：
- 连续 600 个 gated-dense 轮次没有 INT 时进入 slow idle：每轮 `DelayMs(1)` + **单次** GPIO162 采样（去掉 16×125µs 忙等窗口）；
- 任何 INT 电平变化（`intHigh`）把 `IdleDenseRun` 清零、立即回到 dense 采样；gate arm、gate-off（anyDown）也清零；
- 新增 `TouchTextAlignPad()`（`__attribute__((used, noinline))`，2 条 nop → -O0 下 12 字节）保证 `-O0` 链接通过：lld 把导入跳转 thunk 贴 `.text` 末尾，代码里有 8 字节 `ldr …, :lo12:` 引用它，`.text` 末尾必须 8 字节对齐；补丁版 `.text` 原为 `0xADCC`，lld-link 会报 `misaligned ldr/str offset`，加 pad 后 `0xADD8` 正常。

**实测（OPD2404，Windows 11 ARM64 26H2 build 26300，RAM 引导）**：

| 指标 | 修复前（v1.4.0.37） | 修复后（v1.4.0.38-cputhrottle） |
|---|---|---|
| CPU7 `% Processor Time` | 恒 100% | 0–4.7%（静置采样） |
| 整机 `_Total` | — | 1.4–4% |
| 触控 | 正常 | 正常（点/拖有坐标 `EV tip=1 x=… y=…` 与 HID 上报，`int gate off/on`；松手 ~1.2 s 后回到 `dense-slow`） |
| 日志 | — | banner 变为 `T1 build v1.4.0.38-cputhrottle …`，出现 `T1 delay begin ms=0001 dense-slow` |

## 应用与编译

```sh
git clone https://github.com/ABC9118/caihong-UEFI.git caihong-uefi
cd caihong-uefi
git am /path/to/patches/touch/0001-*.patch /path/to/patches/touch/0002-*.patch
cd scripts/stage3-drivers/touch
# 用上游 build.bat 的方式：clang --target=aarch64-pc-windows-msvc -std=c11 -O0 …  + lld-link … ntoskrnl.lib hidclass.lib hal.lib
```

注意：**请用 `-O0`**（上游 `build.bat` 原参数）。若改动了 `caihongtouch.c` 后 `lld-link` 报 `misaligned ldr/str offset`，把 `TouchTextAlignPad()` 的 nop 数（0/1/2…）微调到 `.text` 大小为 8 的倍数即可（`llvm-readobj --sections` 看 `.text` 的 `RawDataSize`）。

## 回滚

保留原版 `caihongtouch.sys`（v1.4.0.37，305560 B）备份，用 Android 挂 sda19 或 Windows 管理员替换 `C:\Windows\System32\drivers\caihongtouch.sys` 后重启即可；或用设备管理器对 `ACPI\NVT36532\0` 回退驱动（**不要** `pnputil /restart-device ACPI\NVT36532\0`，该设备重启动作在这个平台上不可靠）。

## 许可与来源

`caihongtouch.c` / `wdm_arm64.h` 衍生自 [ABC9118/caihong-UEFI](https://github.com/ABC9118/caihong-UEFI)（BSD-2-Clause-Patent），本目录同样按 **BSD-2-Clause-Patent** 发布（见同目录 `LICENSE`）。

## ⚠️ 已知回归（2027-01-02 实机反馈）

- `0002`（cputhrottle）在空闲节流态（dense-slow）下每轮仅做 1 次 GPIO162 采样（`DelayMs(1)` 后再到下一轮，间隔约 1.5–2 ms）；原版 dense 态是 16×125 µs 连续采样窗口。**结果是静置几秒后的第一次单点容易漏检（需再点一次）**。
- 处理建议：在修复定位前，如需稳妥请只打 `0001`（回滚到上游 v1.4.0.37 原版，代价是 CPU7 回到 ~100% 忙等）。定位方向：节流态需要能覆盖短 INT 脉冲（缩短间隔/恢复采样窗口，或改用 GPIO 中断）。
