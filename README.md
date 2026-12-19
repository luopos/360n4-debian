# 360 N4 Linux：Debian 12

把 **360 N4 全网通版（1503-A01 / QK1503_A01，联发科 MT6797M）** 改造成一台可日常使用的 Linux 手机：

- 当前稳定运行在原厂 **Linux 3.18.22+ aarch64 内核**；内核升级到 6.x 正在进行硬件适配，尚未刷入设备；
- 用户空间为 **Debian 12（bookworm）arm64**，位于 userdata 分区 `/debian`，使用 SysV init（无 systemd）；
- 保留原厂 MTK WLAN 驱动，由用户态 `wmt_resp` + `wpa_supplicant` 拉起原生 Wi-Fi；
- 开机显示 framebuffer 状态屏（IP / SSH / 负载 / 温度 / 电量百分比、电压与充电状态），支持触摸 Wi-Fi 设置；
- 可识别并自动挂载 exFAT/FAT32 TF 卡（`/media/<卷标>`），支持热插拔；
- 连按电源键 3 次进入 1920×1080 横屏中文 LXQt 桌面，桌面内再连按 3 次退出；空闲 30 秒自动息屏；
- 桌面包含文件管理器、终端、软键盘和 **星火应用商店 5.3.9**。

> **当前状态**
>
> Debian 12 已在 360 N4 真机启动验证：Debian 12 bookworm / SysV PID1、原厂 3.18.22+ 内核、`/system` 只读挂载、ACM 控制台、状态屏、WMT/WLAN、SSH 监听和 1920×1080 LXQt 桌面均已确认。Wi-Fi 固件路径、`/dev/null` 节点权限、`inet` 组与回环接口问题已修复；三连按退出链通过注入 KEY_POWER 事件验证。星火应用商店已在桌面启动并显示主界面。刷写前应先备份 `boot` 和 `userdata`，并保留原厂 `firmware/stock-boot.img` 回退。
>
> 上述真机验证在项目标识统一为 N4 之前完成。当前版本已把服务、SSH 配置、账号示例、hostname 和 DHCP client-id 全部改为 N4，并重建 handoff boot；文本与产物扫描无旧机型标识残留，但改名后的产物尚未重新刷机验证（详见文末待验证项）。

## 桌面截图

真机 framebuffer 抓帧（1920×1080 横屏 LXQt）：

| 桌面 | 终端 + 软键盘 |
|---|---|
| ![桌面](screenshots/10-desktop-landscape.png) | ![终端+键盘](screenshots/11-desktop-terminal-keyboard.png) |

| 软键盘 | 星火应用商店 |
|---|---|
| ![软键盘](screenshots/12-desktop-softkeyboard.png) | ![星火应用商店](screenshots/13-desktop-spark-store.png) |

## 硬件与系统事实

| 项 | 值 |
|---|---|
| 机型 | 360 N4 全网通 1503-A01 / QK1503_A01 |
| SoC | 联发科 MT6797M（Helio X20，2×A72 + 8×A53，Mali-T880 MP4） |
| 内存 / 存储 | 4 GB / 32 GB eMMC |
| 原系统 | 360 OS 3.0 / Android 6.0 |
| 当前内核 | 原厂 Linux 3.18.22+ aarch64（稳定运行） |
| 升级目标 | MT6797 6.x（基于现有 6.18.51 移植树，板级适配中；已完成离线 Image.gz/DTB 构建，尚未刷入） |
| 用户空间 | Debian 12 bookworm arm64，`/debian` |
| 分区 | boot `mmcblk0p25`，recovery `p1`，lk/lk2 `p23/p24`，logo `p26`，nvram `p19`，system `p30`，userdata `p32` |
| 网络 | wlan0（MTK WLAN）+ USB RNDIS `192.168.42.1/24` |
| 串口控制台 | USB ACM `0E8D:2007`，`/dev/ttyGS0`，115200 |

> **为什么当前仍使用原厂内核**：N4 的 3.18 内核已经真机验证了 eMMC、TF 卡、WMT/WLAN、USB ACM/RNDIS、framebuffer 和电源管理。MT6797 的现代 6.x 移植已有 SoC 级代码，但 360 N4 尚缺经过验证的板级设备树和显示/电源/无线整合；在新内核完成这些适配前，不能把 X20-96 开发板 DTB 直接刷入 N4。详见 [`docs/内核升级方案.md`](docs/内核升级方案.md)。

## 启动链与关键设计

### 1. Initramfs 与 Debian handoff

`scripts/init` 是 initramfs 的 PID 1：

1. 按原厂顺序把 USB gadget 切成单 ACM（`0E8D:2007`），等待 `/dev/ttyGS0`；
2. 只读挂载 userdata（`mmcblk0p32`），目标固定为 `/debian`；
3. 在 remount rw 之前校验目标根树：
   - Debian：`/sbin/init`、glibc loader、`/etc/init.d/rcS` 及其符号链接目标；
4. 校验失败时停在 initramfs 的 ACM rescue shell，不写 userdata；
5. 校验通过后 bind mount `/dev`、`/proc`、`/sys`，`switch_root` 到 `/sbin/init`。

initramfs 只包含最小 BusyBox/musl 基础包（`rootfs/initramfs-base-aarch64.tar.gz`，约 0.9 MB，仅保留 `/bin/busybox`、musl 动态库与 applet 符号链接）和注入的 `/init`，不携带任何系统配置或额外文件。

### 2. Debian SysV 启动

这台机器的原厂内核没有 `devtmpfs`，也没有虚拟终端（`/dev/tty1…` 不存在），因此：

- 不使用 systemd，使用 `sysvinit-core` + `sysv-rc`；
- `/etc/init.d/udev` 改为 BusyBox `mdev -s` 的兼容实现；
- `/etc/inittab` 只保留一个 `/dev/ttyGS0` 上的 agetty（自动登录 root），移除 tty1–tty6；
- `/etc/init.d/n4-boot` 同时安装在：
  - `rcS.d/S01n4-boot`（启动早期）；
  - `rc2.d`–`rc5.d/S00n4-boot`（在 `S01ssh`/`S01dbus` 之前）；
  - `rc0.d`/`rc1.d`/`rc6.d/K00n4-boot`。

`n4-boot` 负责：

- 首次启动生成 SSH host keys 和 `/etc/machine-id`，设置 hostname `n4`；创建 MTK 3.18 网络所需的 `inet`（GID 3003）组，将 `_apt` 的主组设为 `inet`，并为普通登录账号补加该组；启动 `lo` 回环接口并设置 `ping_group_range`；
- 只读挂载 stock `/system`（`mmcblk0p30`），供 `wmt_resp` 读取固件；
- 配置 USB ACM/RNDIS gadget；
- 立即启动 `/root/fbscreen` 绘制状态屏；
- 后台启动 WMT/WLAN、`wpa_supplicant` 和 `udhcpc`；
- 在任何重定向之前创建并校验 `/dev/null` 等基础字符设备；挂载 `/system` 后创建 `/etc/firmware -> /system/etc/firmware`，供内核 WLAN gen3 驱动加载 `WIFI_RAM_CODE_6797`；每次 `mdev -s` 后重新设置关键设备节点权限。

### 3. 公共镜像的身份与网络安全

公开发布的根文件系统**不包含**任何设备私有数据：

- 不含 `/root/.ssh/authorized_keys`；测试用临时公钥应在验证结束后删除；
- 不含 SSH host keys；
- `/etc/machine-id` 为空；`/var/lib/dbus/machine-id` 指向它；
- 无 root 密码。SSH 允许 root 公钥登录；普通用户 `n4` 的配置可用密码登录，但公开镜像不创建该账号、不设置密码。首次启动后可从 ACM 控制台执行：

```sh
useradd -m -s /bin/bash -G sudo,adm,dialout,cdrom,plugdev n4
passwd n4                 # 输入用户自选密码，不要使用开发测试密码
```

`/etc/ssh/sshd_config.d/10-n4.conf` 设置 `AllowUsers n4 root`，允许 `n4` 密码登录、root 公钥登录；公开镜像中 n4 不存在、root 没有密码且没有公钥，用户必须自行创建账号并设置密码，其它用户名会被 sshd 拒绝。

### 4. Wi-Fi 与 wifigui

公共镜像中的 `/etc/wpa_supplicant/wpa_supplicant.conf` 只有 `ctrl_interface` 和注释，没有 `network={}`：

- `n4-boot` 仍会启动 `wpa_supplicant`，让 framebuffer 触摸工具 `wifigui` 的 `wpa_cli` 控制接口可用；
- 在用户添加网络之前，不会自动关联或运行 DHCP；
- 添加网络后，下次启动自动关联并请求 DHCP；`wifigui` 自身也会执行 DHCP 和失败回滚。

`wifigui` 直接读写 `/dev/fb0`、`/dev/input/event22` 和 `wpa_cli`，不依赖 X11/Qt/dbus，适合在状态屏上完成换网。

### 5. 按需横屏桌面

状态屏是开机默认画面。连按电源键 3 次（约 900 ms 窗口）后，`fbscreen` 启动 `/root/desktop/desktop_start.sh`：

- Xorg fbdev + `Option "Rotate" "CW"`，把物理 1088×1920 竖屏变为逻辑 1920×1080 横屏；
- 启动前 `fbrbswap swap` 修正 RGB/BGR 字节序，退出时 `fbrbswap restore`；
- 触摸坐标通过 `xinput` 矩阵旋转；
- `QT_SCALE_FACTOR=1.5`、`QT_FONT_DPI=120`，适配 5.5 寸屏和手指触控；
- LXQt 会话使用 Openbox 作为窗口管理器，附带 `matchbox-keyboard` 软键盘；
- `/root/desktop/deskpowerd` 监听电源键和触摸输入，空闲 30 秒后关闭背光与 framebuffer，按键/触摸唤醒；息屏前保存当时 sysfs 的实时背光值，唤醒原样恢复（启动脚本不传 `--bright`，所以桌面里调过的亮度会保留）；唤醒触摸不透传成桌面点击；桌面内连按电源键 3 次仍调用 `desktop_stop.sh` 退出；
- 退出时清理整个 `DISPLAY=:0` 会话，恢复 fb 字节序，状态屏重绘。状态屏和 Wi-Fi 设置界面也统一为 30 秒无操作息屏；`fbscreen`、`wifigui`、`deskpowerd` 使用 `CLOCK_MONOTONIC` 计时，触摸按住时不会误熄屏；
- 真机验证（向同一 `/dev/input/event2`、`event22` 注入 evdev 事件）：状态屏 30 秒后 `lcd-backlight=0`、触摸唤醒恢复 180；桌面 30 秒后背光归零且 `deskpowerd` 用 `EVIOCGRAB` 持有触摸，触摸唤醒恢复息屏前的亮度并保持抓取到抬手（不点击穿透）——把桌面亮度设为 120 后，息屏日志记录 `saved_bright=120`，唤醒恢复 120；三连按 `KEY_POWER` 退出回到状态屏约 8 秒完成清理；Wi-Fi 设置界面 30 秒后同样自发熄屏、`KEY_POWER` 唤醒。

桌面启动脚本会直接运行 `/usr/lib/xorg/Xorg`，因为 Debian 的 `/usr/bin/Xorg` 包装器在非本地控制台下会拒绝以 root 运行。已在真机启动 Xorg、LXQt session、Openbox、PCManFM-Qt、LXQt panel 与全局快捷键服务，并从 1920×1080 framebuffer 截图确认星火主界面正常显示。实际电源键硬件连按尚未在此轮人工操作验证；退出流程已通过对同一 `deskpowerd` 事件处理链注入三次 KEY_POWER 事件，确认能关闭 LXQt/Xorg 并恢复状态屏。

### 6. 星火应用商店与 APM

星火应用商店 5.3.9（arm64 Electron）直接安装在 Debian 根文件系统内，位于 `/opt/durapps/spark-store`；启动器：

```
/root/Desktop/n4-spark.desktop
Exec=/usr/local/bin/spark-store --disable-gpu %U
Icon=/root/desktop/icons/n4-spark.png
```

- Xorg fbdev 没有 GLX/EGL，所以使用 `--disable-gpu` 软件渲染；
- 因本系统没有 systemd，Spark Store 本身安装包 maintainer scripts 中 systemctl 调用已禁用；
- APM 不是默认发布镜像内容。需要 APM 应用时，联网后以 root 执行 `n4-apm-setup`（由 `scripts/debian/apm-setup.sh` 安装到 `/usr/local/sbin/`），脚本会修正上游 APM 的 `systemd`/polkit 依赖并安装兼容运行依赖；
- 公共镜像不包含 LinuxQQ、APM 扩展、RustDesk 或其它个人软件。

## 遇到的问题与解决方法

下面列出移植过程中的主要故障和已经采用的修复；根因、实现细节与真机验证记录见[问题与解决方案](docs/问题与解决方案.md)。

| 现象 | 根因 | 处理方式 / 验证状态 |
|---|---|---|
| initramfs 黑屏、USB 不枚举 | Windows 生成的 `/init` 没有执行位；USB gadget 组合/顺序未按原厂配置会枚举失败（Code 28/43 或 ADB offline） | 构建时强制 `/init` 为可执行（cpio mode `100777`）；按原厂顺序切换单 ACM gadget。包结构与模式已检查；当前重建的裁剪版 handoff boot 尚未重新刷机复验（既有版本曾真机验证）。 |
| switch_root 后没有控制台 | cmdline `printk.disable_uart=1` 关闭 UART 日志，且内核无 fbcon/VT | initramfs 先切换到原厂单 ACM gadget，等待 `/dev/ttyGS0`；失败停在可诊断的 rescue shell。 |
| Debian 启动时 SSHD 失败、重定向报错 | `/dev/null` 被提前创建成普通文件；`mdev -s` 又会重置节点权限 | 按字符设备类型检查并修复基础节点；每次 mdev 扫描后重设权限。Debian 真机验证 SSH 监听与普通用户节点访问。 |
| Debian 根树被误判损坏 | `/etc/init.d/rcS` 是绝对符号链接，根树挂在临时目录时会错误地解析到 initramfs | 在目标根树内部解析并验证链接目标，避免进入错误的 rescue 分支。 |
| WLAN probe 返回 `-1` | MTK 驱动从 `/etc/firmware` 查找 Wi-Fi RAM code，但固件实际只在只读 `/system` | `/system` 挂载后创建 `/etc/firmware -> /system/etc/firmware`；真机验证 `wlan0` 创建、关联并取得 DHCP 地址。 |
| 普通用户无法联网，APT/本机 TCP 卡住 | 原厂内核启用 Android paranoid networking；`lo` 未启动，非 root socket 权限受 GID 3003 限制 | 启动 loopback、建立 `inet` 组、配置 `_apt` 主组并把普通登录账号加入 `inet` 附加组；普通 `apt-get update` 与回环连接已真机验证。 |
| 桌面横竖屏、触摸或息屏异常 | 原始 framebuffer 颜色顺序、触摸坐标顺序与逻辑旋转不同；`fbscreen` 在按下/移动瞬间提交坐标会误判滑动；各界面缺少一致的空闲管理 | 使用 Xorg CW 旋转、`fbrbswap`、触摸坐标矩阵；`fbscreen` 改为在 `EV_SYN` 时结算触摸；状态屏/桌面/Wi-Fi 界面 30 秒息屏并可唤醒，事件注入回归通过。物理电源键三连按仍待人工复核。 |
| 星火商店或 Electron 启动异常；APM 依赖冲突 | fbdev 没有 GLX/EGL；APM 上游包声明 `systemd`/polkit，与本机 SysV/elogind 不兼容；Spark maintainer scripts 会调用 `systemctl` | Electron 使用 `--disable-gpu`；`prune-device.sh` 中和 Spark postinst/prerm 的 `systemctl` 调用；提供 `n4-apm-setup` 重打包 APM 并移除不适用依赖。APM CLI 安装路径已真机验证，完整 GUI 安装流程尚未回归；首次安装 Amber base 需要额外存储空间。 |
| 发布镜像带入设备身份 | SSH host keys、machine-id、Wi-Fi 网络块、用户密钥属于设备私有状态 | `prune-device.sh` 清理镜像身份与缓存；首次启动生成设备自己的 host keys/machine-id。 |
| 状态屏只有电池电压和充放电状态，没有电量百分比 | `fbscreen` 原来只读 `batt_vol` 和 `status`；本内核 `power_supply/battery/capacity` 恒为 `-1`，而 MTK 电量实际在 `BatteryPercent`（`battery_meter`） | `fbscreen` 新增 `battery_pct()`，依次尝试 `BatteryPercent` → `capacity_smb` → 电量表电压模式估算 `FG_g_fg_dbg_percentage_voltmode` → `capacity`，取值 0–100 才采用，否则显示 `--%`；电池行变为 `电池 50%  4.35 V  未充电`（<20% 变警告色）。已编译替换 `/root/fbscreen` 并抓帧确认。 |
| TF 卡插着但系统里看不到 | 内核 3.18 没有 exfat 驱动（`/proc/filesystems` 只有 vfat/fuse），没有 mount 规则，也没有 udev；卡其实已被识别为 `/dev/mmcblk1p1`（exFAT，卷标 `SD_GWIPC`） | 装 `exfat-fuse`；`n4-sdcard.sh` 用 `mount.exfat` 挂到 `/media/<卷标>`（不存在/未插卡时静默退出，已挂载则跳过）；`/etc/init.d/n4-sdcard` + `rc2.d/S13n4-sdcard` 开机后台挂载，`/etc/mdev.conf` + `/proc/sys/kernel/hotplug=/sbin/mdev` 处理热插拔。 |
| 仓库及升级残留旧机型命名（非 N4 标识） | 早期开发沿用另一机型的项目标识，服务名、SSH 配置名、hostname、账号示例和 DHCP client-id 均受影响；已有根树/设备可能同时保留旧启动脚本、旧 sshd drop-in 和旧 `/etc/hosts` 主机名行 | 统一改为 N4：`n4-boot`、`10-n4.conf`、hostname/账号 `n4`、`n4-apm-setup`；DHCP client-id 用 ASCII `360N4`（option 61 `01:33:36:30:4e:34`）；按新 `scripts/init` 重建 ramdisk 与 boot 镜像并更新 SHA-256；`prune-device.sh` 按路径形态清理旧的 `*-boot`、`10-*.conf`、`*-apm-setup` 残留并归一化 `127.0.1.1`；`n4-boot` 启动时同样归一化 `/etc/hosts`。工作树与产物扫描零残留；改名后的服务、账号和 DHCP 尚未真机复测，路由器旧静态租约需按新 client-id 重配。 |

## 快速开始

### 1. 准备

- 设备已解锁 Bootloader（`ro.boot.verifiedbootstate=orange`）并具备 root / TWRP；
- 已备份 `boot`、`recovery`、`lk`、`lk2`、`nvram`、`nvdata`、`nvcfg`、`seccfg`、`proinfo` 等分区；
- 主机具备 `adb`、`python3`、`ssh`、`dd`；
- **不要**写入 `mmcblk0p25`（boot）和 `mmcblk0p32`（userdata）以外的分区；
- **不要**使用 `fastboot boot` / `fastboot reboot` / `fastboot flashing unlock`，本机 LK 不兼容这些命令。

### 2. 构建 handoff boot 镜像

仓库内的 `boot/handoff-boot.img` 已按下列步骤生成；需要重建时：

```sh
rm -rf build-debian/extra
mkdir -p build-debian/extra
cp scripts/init build-debian/extra/init
chmod 755 build-debian/extra/init

python3 scripts/mkinitramfs.py rootfs/initramfs-base-aarch64.tar.gz \
  build-debian/handoff-ramdisk.cpio.gz build-debian/extra

python3 scripts/mkboot.py firmware/stock-boot.img \
  build-debian/handoff-ramdisk.cpio.gz build-debian/handoff-boot.img
```

> `mkinitramfs.py` 的第三个参数是“额外注入目录”，**只应包含 `init`**。不要把仓库根目录传进去，否则会把整个仓库文件打进 initramfs。

当前产物：

| 文件 | SHA-256 |
|---|---|
| `boot/handoff-boot.img` | `c987a5ad86b6a3022dfac06cda0609fe573fe36c963410cd1c97e0f7e69cc55a` |
| `boot/handoff-ramdisk.cpio.gz` | `e705de83fd703a66c6deb4f923150593ec9e79e5c5ae70b8f6d24080f07c6f88` |
| `rootfs/initramfs-base-aarch64.tar.gz` | `24b7f23a7696964ae03c6f53cabaffd833d4c02a1de8b71e368bcc88d76f26bc` |
| `firmware/stock-boot.img` | `f7f6cc09993088710aaebaac68f7f128942954132cfc60b6ddb73e3518fde3f7` |

`boot/handoff-boot.img` 内嵌的 kernel 与原厂 `firmware/stock-boot.img` 逐字节一致（SHA-256 `312114ab59162bc3d49d1ab7c33e31d4787560670797406272d03eb06722a7dc`）。

### 3. 刷入 boot（`mmcblk0p25`）

在 TWRP 下：

```sh
adb push boot/handoff-boot.img /sdcard/handoff-boot.img
adb shell
# 以下在 TWRP shell 中执行
dd if=/sdcard/handoff-boot.img of=/dev/block/mmcblk0p25 bs=4096
sync
sha256sum /dev/block/mmcblk0p25
# 期望（mmcblk0p25 为 16 MiB 时与镜像哈希一致）：c987a5ad86b6a3022dfac06cda0609fe573fe36c963410cd1c97e0f7e69cc55a
```

### 4. 准备 Debian 根文件系统

仓库不包含 Debian 根文件系统本身，只包含配置 overlay、启动脚本和桌面配置。目标根目录必须在 userdata 的 `/debian`。

**已有 Debian 根树时（例如 `/opt/deb-root`）：**

```sh
# 1) 生成配置 overlay
python3 scripts/debian/stage.py build-debian-stage.tar.gz

# 2) 解压到 Debian 根树
tar -xzf build-debian-stage.tar.gz -C /opt/deb-root

# 3) 复制二进制 helper（仓库不通过 overlay 分发）
cp scripts/fbscreen scripts/wifigui scripts/wmtsafe scripts/wmt_resp /opt/deb-root/root/
cp scripts/desktop/{deskpowerd,fbinfo,fbrbswap} /opt/deb-root/root/desktop/
chmod 755 /opt/deb-root/root/{fbscreen,wifigui,wmtsafe,wmt_resp}
chmod 755 /opt/deb-root/root/desktop/{deskpowerd,fbinfo,fbrbswap}

# 4) 清理私有数据、修复 SysV 链接、禁掉 Spark 的 systemctl 调用
scripts/debian/prune-device.sh
```

`prune-device.sh` 默认操作 `/opt/deb-root`，如根树在其它位置请先修改脚本开头的 `R=`。`stage.py` 还会把 `scripts/debian/apm-setup.sh` 安装为 `/usr/local/sbin/n4-apm-setup`。

**新建 Debian 12 arm64 根树：**

1. 用 `debootstrap` 在 userdata 上创建 bookworm arm64 根树（放到 `debian/`）；
2. 安装 `sysvinit-core`、`sysv-rc`、`busybox`、`openssh-server`、`xserver-xorg`、`xserver-xorg-video-fbdev`、`xserver-xorg-input-evdev`、`openbox`、`lxqt-session`、`qterminal`、`pcmanfm-qt`、`matchbox-keyboard`、`fonts-wqy-zenhei`、`dbus`、`dbus-x11`、`haveged`、`sudo`、`wpa_supplicant`、`udhcpc`、`exfat-fuse` 等；
3. 安装星火应用商店 5.3.9 arm64 `.deb`；
4. 执行上面的 overlay / helper / prune 步骤；
5. APM 不是干净发布镜像的默认内容。如需预装，先在目标 Debian 根内执行 `scripts/debian/apm-setup.sh`；或者首次开机后联网执行 `n4-apm-setup`。

> 若根树通过 `rsync` 复制，请加 `-H` 保留 `/usr/lib/aarch64-linux-gnu/dri` 的硬链接，否则体积会从约 35 MB 膨胀到 1 GB 以上。

### 5. 首次启动

1. 重启设备，USB 枚举 `0E8D:2007`（115200）应在 `/dev/ttyGS0` 自动登录 root；
2. 检查：

```sh
cat /etc/os-release
uname -r                  # 当前稳定镜像应为 3.18.22+；6.x 候选内核完成 N4 适配后再单独验证
cat /root/logs/boot.log
cat /root/logs/wifi.log
ls -l /etc/ssh/ssh_host_*_key
cat /etc/machine-id
```

3. 通过 ACM 控制台创建普通用户或写入 root 的 SSH 公钥（见上文）；
4. 连接 Wi-Fi（状态屏底部「Wi-Fi 设置」或手工编辑 `/etc/wpa_supplicant/wpa_supplicant.conf`）；
5. `ssh n4@<设备IP>` 或 `ssh root@<设备IP>` 登录。设备首次启动会生成自己的 host key，主机端需更新 `known_hosts`。

状态屏显示当前 IP 和 SSH 地址；连按电源键 3 次进入桌面，桌面内再连按 3 次退出。

## 仓库结构

```
360n4-debian/
├─ README.md
├─ AI刷机提示词.md
├─ docs/问题与解决方案.md
├─ docs/内核升级方案.md           ← 6.18 升级进度、产物哈希与刷写边界
├─ docs/内核测试initramfs.md
├─ boot/
│  ├─ handoff-boot.img            ← Debian handoff boot（原厂 kernel + 最小 initramfs）
│  ├─ handoff-ramdisk.cpio.gz
│  └─ kernel-test-ramdisk.cpio.gz ← 6.18 只读测试 initramfs（未刷入）
├─ firmware/
│  ├─ stock-boot.img              ← 原厂 boot 备份（回退用）
│  └─ stock-partitions-SHA256SUMS.txt
├─ kernel/                        ← 6.18.51 N4 候选 DTS/DTB/配置（离线，未刷入）
│  ├─ mt6797-n4-1503a01.dts / .dtb
│  └─ n4-6.18.51.config
├─ rootfs/initramfs-base-aarch64.tar.gz   ← initramfs 最小 BusyBox/musl 基础包
├─ scripts/
│  ├─ init                        ← initramfs PID 1（Debian handoff 校验）
│  ├─ init.kernel-test            ← 6.18 测试 initramfs 的只读 PID 1
│  ├─ mkboot.py / mkinitramfs.py
│  ├─ acm.py / acm_push.py / ser.py / dev.py / push_files.py
│  ├─ wmt_resp.c / wmt_resp       ← MTK WMT/WLAN 用户态应答端
│  ├─ wmtsafe.c  / wmtsafe
│  ├─ fbscreen.c / fbscreen       ← 状态屏 daemon
│  ├─ wifigui.c  / wifigui        ← framebuffer 触摸 Wi-Fi 设置
│  ├─ font16x32.h / gen_font*.py
│  ├─ debian/
│  │  ├─ stage.py                 ← 生成 Debian 配置 overlay
│  │  ├─ prune-device.sh          ← 清理发布镜像私有数据 + SysV 链接
│  │  ├─ apm-setup.sh             ← Spark Store APM 兼容安装脚本
│  │  ├─ init.d/n4-boot        ← Debian 板级启动脚本
│  │  └─ root/etc/                ← inittab / fstab / mdev.conf / n4-sdcard(+.sh) / sshd / wpa_supplicant / udev
│  └─ desktop/                    ← LXQt/Openbox 配置、desktop_start/stop、图标与 helper
├─ logs/                          ← 真机原始日志（无私有网络信息）
└─ screenshots/                   ← 桌面与星火商店截图
```

## 已知限制

- PCManFM-Qt 桌面快捷方式必须同时具有可执行权限和 GVFS `metadata::trust=true`。信任属性需要在 LXQt 的活动 D-Bus 会话中设置；`desktop_start.sh` 会在会话启动后处理项目桌面快捷方式。状态：代码路径已集成，真机重启桌面后 framebuffer 截图复核图标无感叹号覆盖层，`星火商店` 名称单行显示。
- Spark Store 的原生 `.deb` 通过 `ssinstall` 安装；依赖 APM 的应用需要联网后执行 `n4-apm-setup`。上游 APM `.deb` 错误声明 `systemd` 依赖，与本机 `libelogind0` 冲突；APM 首次安装应用时会下载相应 Amber base 环境（如 trixie base 约 484 MiB 下载、解压后约 2.1 GiB），需预留存储空间；
- Xorg fbdev 无 GLX/EGL，Electron 应用需 `--disable-gpu`；
- MT6797 WLAN 驱动每次启动可能生成随机 MAC，且 `ip link set wlan0 address` 不被支持；可在路由器侧按 DHCP client-id（option 61）做稳定租约；本项目使用 ASCII `360N4` 作为通用客户端标识，不绑定个人网络。
- 本仓库只面向 360 N4（QK1503_A01 / MT6797M）；其它 MT6797 机型仅可参考。
- 本轮 N4 标识改名后的产物尚未在真机复测：`n4-boot` 服务名与 SysV 链接、`/etc/ssh/sshd_config.d/10-n4.conf`、默认账号 `n4`、hostname `n4`、DHCP client-id `360N4`、`/usr/local/sbin/n4-apm-setup` 需在设备上确认；此前路由器按旧 client-id 配的静态租约也要改为新值。
- 已有设备若使用旧版本创建的普通账号，升级后需把该账号改名为 `n4`（并调整 home）或新建 `n4` 并设置密码；新 `10-n4.conf` 的 `AllowUsers n4 root` 会拒绝其它用户名。`prune-device.sh` 会清理旧启动脚本与旧 sshd drop-in，`n4-boot` 会把 `/etc/hosts` 的 `127.0.1.1` 行归一化为 `n4`。
- `scripts/sshx.sh` 可用环境变量 `N4_SSH_KEY` / `N4_HOST` 覆盖默认私钥（`~/.ssh/id_ed25519`）与设备地址（`192.168.42.1`）。

## 许可与致谢

- 思路参考同 MT6797 / 3.18 内核的社区移植经验；
- 本仓库脚本与镜像为个人实验产物，刷机有风险，变砖/数据丢失请自行负责；
- 原厂 `boot.img` 版权归 360 / MediaTek 所有，仅作回退备份用途。
