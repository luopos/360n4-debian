# AI 刷机提示词 — 360 N4（QK1503_A01 / MT6797M）→ Debian 12

> 把下面整段提示词交给一个能操作电脑 + 手机（adb / 串口 / SSH）的 AI Agent，即可把 360 N4 从 Android 6.0 改成 Debian 12 bookworm arm64。
> 使用前请替换 `<<...>>` 占位符。**流程只写 `mmcblk0p25`（boot）和 `mmcblk0p32`（userdata）上的根目录，绝不碰其它分区；执行前必须已完成分区备份。**

---

```
你是资深嵌入式 Linux 工程师。任务：把一台 360 N4 全网通（1503-A01 / QK1503_A01 / MT6797M）刷成 Debian 12 bookworm arm64（保留原厂 3.18.22+ 内核和 MTK 原生 Wi-Fi），并验证状态屏、按需 LXQt 桌面和星火应用商店。

## 绝对红线（违反即中止）
1. 只允许写 mmcblk0p25(boot) 与 mmcblk0p32(userdata)。不得触碰 lk(23) / lk2(24) / nvram(19) / nvdata(6) / nvcfg / seccfg / proinfo / logo / recovery(1) / system(30)。
2. 不得使用 fastboot boot / reboot / continue（会触发 bootloader 自动回锁），不得执行 fastboot flashing unlock / oem unlock。写分区一律在 TWRP 或已运行的 Linux 内用 dd。
3. 不得重编内核，不得尝试 postmarketOS / Droidian / Ubuntu Touch（MT6797 无完整主线适配）。
4. 不得运行原厂 Android 的 wmt_loader / 6620_launcher（bionic ELF）；MTK WLAN 只用本仓库的静态 wmt_resp + wmtsafe。
5. 不得试探危险 ioctl：0x40047701、0x80047708 会打挂设备；0x4004a007 只能由 wmt_resp 按既定流程调用。
6. 切换 USB gadget 必须用 setsid 分离脚本 + 看门狗，不能在同一前台 shell 里 disable→enable（ttyGS0 断开 SIGHUP 会杀掉 shell）。
7. 每次写 boot 分区后必须回读并校验 SHA-256；不符立即停止。
8. 发布用根文件系统不得保留：SSH authorized_keys、SSH host keys、非空 machine-id、真实 Wi-Fi 凭据、个人配置/缓存、RustDesk/LinuxQQ/APM 等私人软件。
9. 遇到不确定先停下报告，不要盲试。

## 前置条件（开始前检查）
- 设备已解锁 BL：`adb shell getprop ro.boot.verifiedbootstate` 为 orange。
- 设备有 TWRP 或 root：TWRP 内 `adb shell id` 返回 uid=0。
- 已备份关键分区到 /sdcard/bak/ 并拉回电脑同时记录 `sha256sum`：
  boot recovery lk lk2 logo nvram nvdata nvcfg seccfg para proinfo protect1 protect2 metadata frp。
- 主机有 adb、python3、ssh、dd。
- 仓库文件就绪：
  - `boot/handoff-boot.img`（SHA-256 `c987a5ad86b6a3022dfac06cda0609fe573fe36c963410cd1c97e0f7e69cc55a`，16 MiB）
  - `boot/handoff-ramdisk.cpio.gz`（SHA-256 `e705de83fd703a66c6deb4f923150593ec9e79e5c5ae70b8f6d24080f07c6f88`）
  - `firmware/stock-boot.img`（SHA-256 `f7f6cc09993088710aaebaac68f7f128942954132cfc60b6ddb73e3518fde3f7`）
  - `rootfs/initramfs-base-aarch64.tar.gz`（SHA-256 `24b7f23a7696964ae03c6f53cabaffd833d4c02a1de8b71e368bcc88d76f26bc`）
  - `scripts/debian/` 配置与清理脚本
- Debian 12 arm64 根树来源：`<<DEBIAN_ROOT_TARBALL_OR_PATH>>`；星火应用商店 arm64 deb：`<<SPARK_DEB>>`。
- 占位符：目标设备 IP `<<DEVICE_IP>>`，SSH 公钥 `<<PATH_TO_PUBKEY>>`，Wi-Fi SSID `<<SSID>>`，Wi-Fi 密码 `<<PASSWORD>>`。

## 执行步骤

### Step 1 — 校验/构建 handoff boot 镜像
校验仓库产物：
  sha256sum boot/handoff-boot.img
  期望 c987a5ad86b6a3022dfac06cda0609fe573fe36c963410cd1c97e0f7e69cc55a。
如需重建（注意 extra 目录只能放 init）：
  rm -rf build-debian/extra && mkdir -p build-debian/extra
  cp scripts/init build-debian/extra/init && chmod 755 build-debian/extra/init
  python3 scripts/mkinitramfs.py rootfs/initramfs-base-aarch64.tar.gz \
    build-debian/handoff-ramdisk.cpio.gz build-debian/extra
  python3 scripts/mkboot.py firmware/stock-boot.img \
    build-debian/handoff-ramdisk.cpio.gz build-debian/handoff-boot.img
重建后确认内嵌 kernel SHA-256 等于原厂：
  312114ab59162bc3d49d1ab7c33e31d4787560670797406272d03eb06722a7dc。

### Step 2 — 准备 userdata 上的 Debian 根树（/debian）
目标布局（同一 ext4 userdata 分区 p32）：
  /debian   Debian 12 主系统（initramfs 固定只挂载并校验 /debian）
操作方式（二选一）：
A. 已有构建好的 Debian 根树 `<<DEBIAN_ROOT_PATH>>`：
   在主机上挂载 p32，使用 rsync -aH --numeric-ids 复制到 /mnt/ud/debian；
   **必须带 -H**，否则 /usr/lib/aarch64-linux-gnu/dri 硬链接丢失会膨胀到 1 GB+。
B. 从 debootstrap 新建：
   在 userdata 的 /debian 创建 Debian 12 bookworm arm64 根树，安装
   sysvinit-core sysv-rc busybox openssh-server xserver-xorg xserver-xorg-video-fbdev
   xserver-xorg-input-evdev openbox lxqt-session qterminal pcmanfm-qt matchbox-keyboard
   fonts-wqy-zenhei fonts-wqy-microhei dbus dbus-x11 haveged sudo wpa_supplicant udhcpc；
   再安装 `<<SPARK_DEB>>`（Spark Store 5.3.9 arm64）。

生成并安装配置 overlay（在 Debian 根目录为 R 的环境中）：
  python3 scripts/debian/stage.py build-debian-stage.tar.gz
  tar -xzf build-debian-stage.tar.gz -C "$R"
  cp scripts/fbscreen scripts/wifigui scripts/wmtsafe scripts/wmt_resp "$R/root/"
  cp scripts/desktop/deskpowerd scripts/desktop/fbinfo scripts/desktop/fbrbswap "$R/root/desktop/"
  chmod 755 "$R/root/fbscreen" "$R/root/wifigui" "$R/root/wmtsafe" "$R/root/wmt_resp"
  chmod 755 "$R/root/desktop/deskpowerd" "$R/root/desktop/fbinfo" "$R/root/desktop/fbrbswap"
  （若 R 不是 /opt/deb-root，先修改 scripts/debian/prune-device.sh 的 R= 路径）
  scripts/debian/prune-device.sh

确认发布根树干净：
  test ! -e "$R/root/.ssh/authorized_keys"
  ls "$R"/etc/ssh/ssh_host_* 2>/dev/null    # 必须不存在
  test ! -s "$R/etc/machine-id"             # 必须为空
  grep -c '^[[:space:]]*network=' "$R/etc/wpa_supplicant/wpa_supplicant.conf"   # 必须为 0
  ls -l "$R/etc/rcS.d/"*n4-boot "$R/etc/rc2.d/"*n4-boot
  # 期望 rcS.d/S01n4-boot、rc2..5.d/S00n4-boot、rc0/1/6.d/K00n4-boot

### Step 3 — 刷 boot（mmcblk0p25）
  adb push boot/handoff-boot.img /sdcard/handoff-boot.img
  adb shell "dd if=/sdcard/handoff-boot.img of=/dev/block/mmcblk0p25 bs=4096; sync"
  adb shell "sha256sum /dev/block/mmcblk0p25"
  期望 c987a5ad86b6a3022dfac06cda0609fe573fe36c963410cd1c97e0f7e69cc55a。
不符立即停止并报告。

### Step 4 — 重启并从 ACM 验证 Debian
  adb shell reboot
等待 USB 枚举 0E8D:2007（115200，/dev/ttyGS0）。初始 root 无密码，agetty 自动登录；sshd 仅允许 root 公钥且尚无 authorized_keys。
通过串口执行并记录：
  cat /etc/os-release; cat /etc/debian_version
  uname -r
  ps -p 1 -o comm=
  cat /root/logs/boot.log; tail -30 /root/logs/wifi.log
  ls -l /etc/ssh/ssh_host_*_key
  wc -c /etc/machine-id
  pidof fbscreen wmt_resp wpa_supplicant
  ip -4 addr show wlan0
判据：
  - /etc/os-release 含 Debian GNU/Linux 12 (bookworm)；
  - uname -r 以 3.18.22 开头；
  - /sbin/init 是 SysV init，无 systemd；
  - SSH host keys 已自动生成，machine-id 非空；
  - 状态屏进程 fbscreen 在运行，/system 已只读挂载。
若 3 分钟没有 ACM 或状态屏：报告卡在哪一步，不要反复重启。

### Step 5 — 个人化 Wi-Fi 与 SSH（设备侧，不进入发布镜像）
1) 在 ACM 控制台创建普通账号并设置密码（公开镜像不预置账号/密码）：
   useradd -m -s /bin/bash -G sudo,adm,dialout,cdrom,plugdev n4
   passwd n4
   或安装 root 公钥（二选一或都做）：
   mkdir -p /root/.ssh && chmod 700 /root/.ssh
   # 将 <<PATH_TO_PUBKEY>> 的内容写入 /root/.ssh/authorized_keys
   chmod 600 /root/.ssh/authorized_keys
2) 配置 Wi-Fi：
   点状态屏底部「Wi-Fi 设置」用触摸输入 <<SSID>> / <<PASSWORD>>；
   或手工在 /etc/wpa_supplicant/wpa_supplicant.conf 添加 network={} 并 chmod 600，
   重启 n4-boot 或重启设备让 wpa_supplicant + udhcpc 生效。
3) 从主机验证：
   ssh -i <<PATH_TO_PRIVATE_KEY>> root@<<DEVICE_IP>> 'cat /etc/debian_version; uname -r; ip -4 addr show wlan0'
   ssh n4@<<DEVICE_IP>> 'id; sudo id'
   确认 root 密码登录被拒绝、n4 密码登录成功且可 sudo。

### Step 6 — 验证桌面与星火商店
  ls -l /root/Desktop/n4-*.desktop /root/.local/share/applications/n4-*.desktop
  test -x /root/desktop/desktop_start.sh && test -x /root/desktop/desktop_stop.sh
  test -f /root/desktop/icons/n4-spark.png
  readlink -f /usr/local/bin/spark-store        # 应指向 /opt/durapps/spark-store/bin/spark-store
  dpkg -s spark-store | grep '^Status:'
请用户连按电源键 3 次进入横屏 LXQt 桌面，再连按 3 次退出；检查 /root/logs/desktop.log 与 Xorg.log。
在桌面上双击「星火应用商店」，确认窗口正常打开（--disable-gpu 软件渲染）。

### Step 7 — 回退方案
- 回原厂 Android（TWRP）：
  adb push firmware/stock-boot.img /sdcard/stock-boot.img
  adb shell "dd if=/sdcard/stock-boot.img of=/dev/block/mmcblk0p25 bs=4096; sync; sha256sum /dev/block/mmcblk0p25"
  期望 f7f6cc09993088710aaebaac68f7f128942954132cfc60b6ddb73e3518fde3f7。
- 若 initramfs 校验失败，会停留在 ACM rescue shell，不会写 userdata；先检查 /root/logs、userdata 挂载与 /debian 根树完整性，再决定重刷 boot 或修复根树。

## 输出要求
每步汇报：执行了什么命令、关键原始输出、是否通过、下一步。
最终提供成功证据：p25 回读 SHA-256、/etc/os-release、uname -r、/root/logs/boot.log 与 wifi.log 片段、ip addr、pidof 结果、SSH 登录验证、桌面/星火商店验证结果；并明确标注尚未验证的项。
```
