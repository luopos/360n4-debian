# 6.18 内核测试 initramfs

`scripts/init.kernel-test` 是供 360 N4 / MT6797M 试启动使用的独立 PID 1，基于现有 BusyBox/musl rootfs。它只挂载 proc、sysfs、devtmpfs（失败时回退 tmpfs 并创建基本设备节点）、devpts 和临时文件系统，不切换根文件系统。

启动后打印内核版本、cmdline 和硬件/内核诊断；优先通过 configfs 创建 ACM gadget 并绑定首个 UDC，等待 `/dev/ttyGS0`，失败后尝试 `g_serial`。随后尝试以 `ro,noload` 只读挂载 `/dev/mmcblk0p32` 以列目录，成功后立即卸载；不会重挂载为可写，也不写 userdata。若找到 tty，则以交互 shell 保持运行；没有则打印提示并保持 PID 1。

与 `scripts/init` 的区别：旧 init 依赖 3.18 的 `/sys/class/android_usb/android0`，并在校验 userdata 后将其改为可写、切换到 Debian。测试 init 使用 mainline configfs/UDC，不做 Debian handoff，userdata 仅可选只读检查；两者互不覆盖。

## 构建

在仓库根目录运行（额外目录只放名为 `init` 的脚本）：

```sh
mkdir -p build-debian/kernel-test-extra
cp scripts/init.kernel-test build-debian/kernel-test-extra/init
chmod 755 build-debian/kernel-test-extra/init
python3 scripts/mkinitramfs.py rootfs/initramfs-base-aarch64.tar.gz \
  boot/kernel-test-ramdisk.cpio.gz build-debian/kernel-test-extra
zcat boot/kernel-test-ramdisk.cpio.gz | cpio -it | grep init
gzip -t boot/kernel-test-ramdisk.cpio.gz
```

产物是独立 ramdisk；此步骤不重打 boot image，也不改动 `boot/handoff-*`。

## 内核配置

至少提供：`CONFIG_BLK_DEV_INITRD`、`CONFIG_RD_GZIP`、`CONFIG_DEVTMPFS`、`CONFIG_EXT4_FS`、`CONFIG_USB_CONFIGFS`、`CONFIG_USB_CONFIGFS_ACM`，以及 MTU3 UDC 驱动（通常为 `CONFIG_USB_MTU3`，并确保板级 UDC 可用）。`g_serial` 回退需要相应 gadget serial 驱动作为模块/内建且模块文件可用；configfs 主路径不依赖它。
