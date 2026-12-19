# 360 N4（1503-A01 / MT6797M）6.18.51 内核候选构建

离线候选材料，**尚未刷入手机**。手机仍运行原厂 Linux 3.18.22+ 内核；
`firmware/stock-boot.img` 与 `boot/handoff-boot.img` 保持原样。

## 文件

| 文件 | 说明 |
|---|---|
| `mt6797-n4-1503a01.dts` | 360 N4 板级设备树：9 段实测内存、MT6351 的 eMMC/TF/USB 供电、eMMC（MSDC0）与 TF（MSDC1）、调试 UART、USB2 T-PHY + MTU3 外设（configfs ACM 控制台） |
| `mt6797-n4-1503a01.dtb` | 上述 DTS 的编译产物（17,060 字节，SHA-256 `368629bfe1a9f6cbf01162c3ba1e6de7d5bc22f1cd65ad5b24cad330b51e7dad`） |
| `n4-6.18.51.config` | 内核配置（SHA-256 `4801d938bbecad5e7780c6d666d0b8374b2d844c1f6250caa0eb7804ec090eaa`） |

尚未完成/未验证：显示与触控、Wi-Fi/BT/GPS（MT6631）、充电与电量计、音频、
摄像头、GPU、CPU DVFS/thermal 调压、挂起唤醒；均未写入 N4 设备树。

## 源码与提交

- 上游：`https://github.com/nickfox-taterli/mt6797-linux-6.18.51.git`
- 基线提交：`5294d063257e8516738bf2ae7d4546fd16a156de`

## 构建（WSL / Ubuntu 22.04，`aarch64-linux-gnu-gcc` 11.4）

```sh
git clone https://github.com/nickfox-taterli/mt6797-linux-6.18.51.git mt6797
cd mt6797
cp /path/to/360n4-alpine/kernel/mt6797-n4-1503a01.dts arch/arm64/boot/dts/mediatek/
# 在 arch/arm64/boot/dts/mediatek/Makefile 中加入：
#   dtb-$(CONFIG_ARCH_MEDIATEK) += mt6797-n4-1503a01.dtb
cp /path/to/360n4-alpine/kernel/n4-6.18.51.config .config
make ARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu- olddefconfig
make ARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu- -j8 Image.gz dtbs
```

预期 `Image.gz` 为 14,780,826 字节，SHA-256
`cc734e573c456c43d965860611c51ed74f74dbbc59b86c2f6257c2f0cd3f7bf5`。
（`Image.gz` 后追加 DTB 后的 kernel blob 才是 14,797,886 字节。）

## 配置要点（相对上游 defconfig）

- 打开为 N4 首次启动所需并**内建**（initramfs 无模块）：`MMC_MTK`、`MTK_PMIC_WRAP`、
  `REGULATOR_MT6351`、`PINCTRL_MT6797`、`COMMON_CLK_MT6797`、`SERIAL_8250_MT6577`、
  `USB_MTU3`、`USB_MTU3_DUAL_ROLE`、`PHY_MTK_TPHY`、`USB_CONFIGFS`、`USB_CONFIGFS_ACM`、
  `USB_LIBCOMPOSITE`、`USB_F_ACM`、`EXT4_FS`、`DEVTMPFS`、`BLK_DEV_INITRD`、`RD_GZIP`。
- 关闭 `MTK_MT6797_FIRMWARE`：该检查调用 X20-96 移植固件专用 BL31 SIP ABI
  (`0xc200067c`)，N4 现有 LK/TEE 不保证提供；关闭后仍由标准 PSCI 启动从核。
- 关闭 `RANDOMIZE_BASE`，改用 `ARM64_VA_BITS_48`，贴近 N4 现有引导链。

## 打包（在仓库根目录）

```sh
python3 scripts/mkboot.py firmware/stock-boot.img boot/kernel-test-ramdisk.cpio.gz \
  /path/to/kernel-test-dryrun.img \
  --kernel /path/to/Image.gz --dtb kernel/mt6797-n4-1503a01.dtb
```

产物应为 16 MiB 的 Android boot v0 镜像（kernel 段 = `Image.gz` + 紧随其后的 DTB，
与原厂镜像格式一致），ramdisk 来自 `scripts/init.kernel-test`：
只读诊断、configfs ACM 控制台、不写 userdata。

## 风险

LK 可能会改写或校验 `chosen`/`memory` 节点，且新 DTB 的板级外设不完整；
在未确认可回退的刷写/救援路径前，不要写入 `mmcblk0p25`。
