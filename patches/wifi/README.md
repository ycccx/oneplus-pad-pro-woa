# tb710wcn 中断桥稳定性补丁（Wi-Fi / PLDR）

针对 `TB710FU-WOA` 的 `drivers/tb710wcn`（WCN7850 GICv3-MBI 中断桥），修复网卡驱动发起平台级硬复位（PLDR）自救时，桥强行改写 PCI MSI 配置导致驱动恢复失败并卸载的问题。

## 应用与编译

1. 克隆上游 `TB710FU-WOA` 并进入仓库根目录（本补丁对应上游 `drivers/tb710wcn/tb710wcn.c` 与 `tb710wcn.inf`）：

   ```sh
   git apply -v /path/to/0001-tb710wcn-hands-off-msi-after-start.patch
   ```

2. 用 `drivers/tb710wcn/build.sh`（LLVM `clang --target=aarch64-pc-windows-msvc` + `lld-link` + WDK ARM64 `ntoskrnl.lib`）编译 `tb710wcn.sys`（默认输出版本 `1.0.0.5`）。
3. 在开启测试签名的 Windows 上，用本地测试代码签名证书签 `tb710wcn.sys`，并用 `New-FileCatalog -CatalogVersion 2` 生成并签名 `tb710wcn.cat`，执行：

   ```powershell
   pnputil /add-driver .\tb710wcn.inf /install
   ```

   更新桥驱动时 `ACPI\TBI0001` PnP 重启会使 Wi-Fi 短暂重连，属正常现象。

## 回滚

在设备管理器中对 `ACPI\TBI0001` 选择“回退驱动程序”，或保留原驱动包路径后用 `UpdateDriverForPlugAndPlayDevices`（`INSTALLFLAG_FORCE=1`）重装原版 `tb710wcn.inf`；也可用 `pnputil /delete-driver oemXX.inf /uninstall` 删除新导入的包让 PnP 回到 DriverStore 中原始包。

## 许可与来源

`tb710wcn.c` / `tb710wcn.inf` 衍生自 [TB710FU-WOA](https://github.com/deinthoedoka/TB710FU-WOA)（AGPL-3.0），本补丁目录同样按 **AGPL-3.0-only** 发布（许可证见同目录 `LICENSE`）。
