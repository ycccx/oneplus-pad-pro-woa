# 技术发现与修复说明（摘要）

本文档记录 OnePlus Pad Pro (OPD2404) 上 Windows 11 ARM64 下 Adreno 750 GPU 驱动与 caihong UEFI 高段内存修复的根因与验证结论。

## 1. 高段内存与 `0x124 (P1=0x11)` 蓝屏

- 现象：未修复前 Windows 可见内存仅约 1.6 GB；启动约 15 秒出现 `0x124 WHEA_UNCORRECTABLE_ERROR`，参数 `P1=0x11`（Arm 同步外部中止 SEA）。
- 根因：上游 `caihong-UEFI` 的 `MemoryMapLib.c` 中 `OS_HighMem_Lo/Mid/Hi` 三段高段内存保持历史 `Reserv`（因旧版 IORT 有格式问题，曾有 UFS 直址 DMA 触发 `Check Condition` 的风险）。此外 PEI 的 `PIL_Reserved` 诊断回收项覆盖了 `0x8BC00000–0xA3180000` 的整段区域，把其中包括 `gpu_microcode_region`（`0x9B09A000`，受 TZ/XPU 保护、不属于任何 `System RAM`）在内的保留空洞错误地暴露为普通内存。
- WHEA CPER（`WHEA_SEA_SECTION`）显示多次 `0x124` 的物理地址 `PAR` 均为 `0x9B09A000`，`ESR=0x96000010/0x92000010`（读、DFSC=0x10 同步外部中止），证明确为 CPU 读取受保护物理页触发 SEA。
- 修复：在 `iter3.81` 已修复 IORT（SMMU-500，`_SB.UFS0` SID 0x60 → SMMU）的前提下：
  1. 将 `OS_HighMem_Lo/Mid/Hi` 恢复为 `Conv`（`patches/uefi/0001`）；
  2. 将 `PIL_Reserved` 收缩到 `0x8BC00000–0x9B000000`（不覆盖保留空洞）。
- 结果：Windows 可见内存从约 **1.60 GB → 15.38 GB**，DWM/Explorer 稳定，无 `0x124`/`0x1A` 蓝屏。
- 备注：内存容量恢复成功，但**内存频率/带宽未验证**；调频属于后续工作。

## 2. GPU 驱动蓝屏与崩溃修复

- `0x1A (0x1233) MEMORY_MANAGEMENT`：
  - 补丁 0005：删除 `UPDATE_PAGE_TABLE` 中对 dxgmms2 物理页的伪造 MDL 映射；
  - 补丁 0008：aperture 映射从 `MmWriteCombined` 改为 `MmCached`，并修复 partial MDL 生命周期（这是 `0x1A(0x1233)` 的主因）。
- `0x889800B4`（DWM 设备创建失败）相关：
  - 系统缺少用户态 UMD（`adreno740_d3d11umd.dll` / `adreno740_d3d12umd.dll`）时 DWM 报此错；补齐 UMD 后 D3D11 设备创建成功（Feature Levels 12_1–1_0_CORE）。
  - 补丁 0006：`GEM_NEW` 拒收 `TOPAZGPU_GEM_F_VIDMM_SHELL (0x40000000)`，让 UMD 回退到 KMD 分配的普通 BO 路径，避免 UMD/KMD 不一致。
  - 补丁 0009：QSEED 预热池 24→4，释放约 124 MB 低段内存，缓解低段内存紧张导致的 25 MB 全屏 BO 分配失败。
- 设备显示适配（0001–0004）：OPD2404 3000×2120 面板几何、DFPS 档位表、原厂初始化序列/DSC PPS、双 KTZ8866 背光。

## 3. 验证数据（GravityMark 1.90 ARM64）

- 环境：Windows 11 build 26300 ARM64，UEFI 内存修复 RAM 启动镜像，KMD 补丁 0001–0009，原生 ARM64 GravityMark 1.90（官方 MSI 解包）。
- 系统缺 `VCRUNTIME140.dll` 的问题已通过在 `GravityMark/bin` 放置 ARM64 VC++ 运行库 DLL 解决（应用本地部署）。
- Vulkan ICD（Turnip）通过 `HKLM\SOFTWARE\Khronos\Vulkan\Drivers` 注册 `freedreno_icd.aarch64.json` 后，Vulkan 可初始化到 `GravityMark 1.90 Vulkan is Ready in 14.7 s`，但创建场景时出现 `VK_ERROR_DEVICE_LOST`，未出分。
- **Direct3D11 路径完整跑分成功**（DXVK → Turnip Adreno 750 → tb710gpu KMD）：
  - `GravityMark 1.90 Direct3D11 200,000`，`Resolution 1600x900`，`Antialiasing: Temporal`
  - **Score 3,150 / FPS 18.8 / Time 167.1 s**
  - 引擎 stdout 与 3151 行帧时间（约 52–64 ms/帧）一致。
  - KMD devfreq：跑分期间 `busy 85–97%` → `opp=11 (903MHz)`，Tgpu 82–84 °C，`BO-SUM[2GB]` 活跃约 2 GB。
- 参考（GravityMark 公开报告，Adreno 750 Android 原生 Vulkan）：1920×1080 ≈ 3,470 分 / 20.8 FPS；2560×1440 ≈ 3,119–3,127 分 / 18.7 FPS。GravityMark 分数≈FPS×167.1、不做分辨率归一化；按像素吞吐估算本转译栈约为原生六成。

## 4. 已知显示/兼容性问题

- GravityMark D3D11 的窗口表面在当前栈上呈现为黑色（窗口标题、进程响应、离屏截图 `gm_image_d3d11.png` 与分数均正常），属于 DXVK swapchain present 的显示呈现问题，不影响渲染正确性与计分。
- Vulkan 路径 `device lost`（10.5 秒起，创建场景阶段）待查；当前用 D3D11 路径验证。

## 5. 复用注意

- 0001–0004 是 OPD2404 显示常量，其他设备需更换为其原厂显示参数。
- 0005–0009 与 UEFI 内存补丁为通用性修复，可在同 SoC/同 UEFI 平台复用，但需实机验证。
- 高段内存开放依赖修好的 IORT/SMMU；在旧 IORT/UFS 直址 DM 配置上直接开放高段内存可能引发存储 `Check Condition` 或蓝屏。
