# GPU 零拷贝直翻（补丁 0013）与固件层自适应刷新 AutoDfps（补丁 0014）

均已在 OPD2404（SM8650 + Adreno 750，3000×2120 LTPS 144Hz）Windows 11 ARM64 上实测。

## 1. 补丁 0013：零拷贝直翻 `!Contiguous` 修复

### 现象与定位
- `DispTryImmediateDirectFlip` 的 m0 预检长期返回 `bad0=0xc80`，零拷贝 fast path 命中 0 次，每帧仍走 CPU 扫描输出（约 2.3 ms/帧）。
- 诊断构建把 `bad0` 的 OR 位拆成每 bit 独立计数 + 不同 mask 首次快照：
  - 稳态主因是 **bit11 `!Contiguous`**（不是 `Bo==NULL`，也不是 `DisplayBlank`）；
  - DWM 的 3000×2120 primary 实际 `Desc.pitch=12032`（3008 px 对齐），
    `alignedSize = ROUND_TO_PAGES(12032*2120) = 25,509,888 B`；
  - 旧 `wantContig` 上界 `ROUND_TO_PAGES(3000*2120*4) = 25,440,256 B`，只差 69,632 B 就落到非连续 BO → 每帧被 m0 拒绝。

### 修复
`drivers/tb710gpu/src/msm.c` `GemNew()`：
- 上界放宽到 `ROUND_TO_PAGES(3008u * 2120u * 4u)`；
- 增加一次性的 `msm: GEM_NEW primary-size size=... crit=... wantContig=... flags=... asid=...` 日志（最多 16 条）。

### 实测
- `GEM_NEW primary-size size=25509888 crit=1 wantContig=1`；
- `ZERO-COPY MDP direct flip` 日志：fast（DIRQL）≈62% / slow（PASSIVE 零拷贝）≈38%，不再每帧 CPU 拷贝；桌面截图正常；
- 注意：同一轮实验里移植的 TB710FU `999bb4e`（preempt IRQ-lost 补丁）与我们的 `FencePollMode=1` 设计冲突，会周期性触发 `HwRecover`（画面闪回 UEFI 后恢复）。**不要原样合入 999bb4e**；本仓库的 0013/0014 均在移除 999bb4e 后验证。

## 2. 补丁 0014：固件层自适应刷新（AutoDfps）

### 面板事实
- OPD2404 为 CSOT NT36532 **LTPS** 屏，不支持 LTPO/1Hz；可用速率 7 档：30/48/50/60/90/120/144 Hz。
- `120/60/30` 同属一组 DCS 参数（VFP-only 切换，不重新发 DCS），90/50/48 一组，144 单独一组；`DispHwSetRefreshHz()` 已验证 7 档双向切换。

### 设计
参考 macOS UniXNU 的 ProMotion 自动刷新策略，在 KMD `disp.c` 内实现，不依赖 Android 侧任何刷新率模块：
- 参数（`HKLM\SYSTEM\CurrentControlSet\Services\Adreno750\Parameters`，启动时读取一次）：
  - `AutoDfps`（默认 0 关，1 开）
  - `AutoDfpsMaxHz`（0=跟随系统目标 `g_TargetHz`，或 90/120/144）
  - `AutoDfpsMidHz=60`、`AutoDfpsMinHz=30`
  - `AutoDfpsIdleMidMs=400`、`AutoDfpsIdleMinMs=2000`
- 线程：PASSIVE 线程每 100 ms 检查一次（也可被活动事件 kick）。
  - 空闲 ≥400 ms → 降到 mid（60Hz）；空闲 ≥2 s → 降到 min（30Hz）。
  - 真正交互（连续 ≥4 次 present 且相邻间隔 ≤150 ms）才算活动：刷新空闲计时并立即升回 max；单次光标闪烁/桌面心跳不会误触发（避免锁在低刷）。
  - 切换通过 `DispHwSetRefreshHz()` 完成，复用其 `g_DfpsInProgress` / `g_ScanLock` / `g_DirectFlipBusy` 互斥；在 blank / asleep / 模式切换 hold 期不切。
- 初始 `AutoDfps=0`，需要手动开；实测设置 `AutoDfps=1` 后：
  - 静止：`144 → 60 → 30Hz` 后保持；
  - 窗口动画/鼠标运动：约 16 ms 内 `30 → 144Hz`，停止后回 60→30；
  - 全程 `HwRecover=0`，显示内容正常。

### 文件与补丁
- `patches/gpu/0013-gpu-wantcontig-3008-widen-zero-copy.patch`
- `patches/gpu/0014-gpu-firmware-auto-dfps.patch`
- 应用顺序：在 `patches/gpu/0001`–`0012` 之后 `git am 0013 0014`。

### 未做
- 视频帧率节奏检测（24/25/30 fps → 48/50/60Hz）未实现（可作为后续增强）。
- 真 LTPO/1Hz 在硬件上不存在。
