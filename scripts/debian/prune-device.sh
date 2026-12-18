#!/bin/sh
# Debian 12 public-image cleanup: run on the host against /opt/deb-root.
# No private data may survive in the published rootfs.
set -u
R=/opt/deb-root
BK=/root/private-backup
mkdir -p "$BK" && chmod 700 "$BK"

# 1. Preserve the real Wi-Fi config outside the publish root, then forget it.
# Only back up when the root still contains a real network block, and never
# overwrite a previously saved copy.
if grep -q '^[[:space:]]*network=' "$R/etc/wpa_supplicant/wpa_supplicant.conf" 2>/dev/null; then
    [ -f "$BK/wpa_supplicant.conf.deb-root" ] || \
        cp -p "$R/etc/wpa_supplicant/wpa_supplicant.conf" "$BK/wpa_supplicant.conf.deb-root" 2>/dev/null || true
fi

# 2. Per-device secrets/identity must be generated on first boot. A live
# first-boot test may have created these inside the publish root; remove them
# again before staging the public image.
rm -rf "$R/root/.ssh"
mkdir -p "$R/root/.ssh"
chmod 700 "$R/root/.ssh"
rm -f "$R/root/logs/"* "$R/root/logs/".[!.]* 2>/dev/null || true
mkdir -p "$R/root/logs"
chmod 700 "$R/root/logs"
mkdir -p "$R/etc/ssh" "$R/var/lib/dbus"
rm -f "$R/etc/ssh/ssh_host_"*_key "$R/etc/ssh/ssh_host_"*_key.pub
: > "$R/etc/machine-id"
chmod 444 "$R/etc/machine-id"
rm -f "$R/var/lib/dbus/machine-id"
ln -s /etc/machine-id "$R/var/lib/dbus/machine-id"
chmod 600 "$R/etc/wpa_supplicant/wpa_supplicant.conf" 2>/dev/null || true

# 3. Spark Store maintainer scripts: this image has no systemd (SysV only).
for f in "$R/var/lib/dpkg/info/spark-store.postinst" "$R/var/lib/dpkg/info/spark-store.prerm"; do
    [ -f "$f" ] || continue
    cp -p "$f" "$BK/$(basename "$f").orig" 2>/dev/null || true
    sed -i -E 's/^([[:space:]]*)systemctl (daemon-reload|enable|start|stop|disable)(.*)$/\1# disabled (no systemd): \2\3/' "$f"
done
echo "spark postinst systemctl lines left: $(grep -c '^[[:space:]]*systemctl ' "$R/var/lib/dpkg/info/spark-store.postinst" 2>/dev/null || echo 0)"

# 3b. Drop stale files from earlier identifier revisions. Work by shape, not
# by a hardcoded old name, so an upgrade never keeps two boot scripts or two
# SSH AllowUsers drop-ins alive at the same time.
for f in "$R"/etc/init.d/*-boot; do
    [ -e "$f" ] || continue
    [ "$(basename "$f")" = "n4-boot" ] || rm -f "$f"
done
for d in "$R"/etc/rc*.d; do
    [ -d "$d" ] || continue
    for l in "$d"/*-boot; do
        [ -L "$l" ] || continue
        case "$(readlink "$l")" in
            *n4-boot) ;;
            *) rm -f "$l" ;;
        esac
    done
done
for f in "$R"/usr/local/sbin/*-apm-setup; do
    [ -e "$f" ] || continue
    [ "$(basename "$f")" = "n4-apm-setup" ] || rm -f "$f"
done
for f in "$R"/etc/ssh/sshd_config.d/10-*.conf; do
    [ -e "$f" ] || continue
    [ "$(basename "$f")" = "10-n4.conf" ] || rm -f "$f"
done
sed -i 's/^127\.0\.1\.1[[:space:]].*/127.0.1.1\tn4/' "$R/etc/hosts" 2>/dev/null || true

# 4. SysV runlevel links: n4-boot starts at rcS S01 before SSH/DBus, but
# repairs /dev/null and the other essential character nodes before any shell
# redirection can turn them into ordinary files. The udev/mdev init hook is
# S02 in rcS.d; n4-boot also runs mdev -s to populate fb/input/ACM nodes.
rm -f "$R/etc/rcS.d/"*n4-boot
ln -sf ../init.d/n4-boot "$R/etc/rcS.d/S01n4-boot"
rm -f "$R/etc/rcS.d/"*udev
ln -sf ../init.d/udev "$R/etc/rcS.d/S02udev"
for d in 2 3 4 5; do
    rm -f "$R/etc/rc$d.d/"*n4-boot
    ln -sf ../init.d/n4-boot "$R/etc/rc$d.d/S00n4-boot"
done
for d in 0 1 6; do
    rm -f "$R/etc/rc$d.d/"*n4-boot
    ln -sf ../init.d/n4-boot "$R/etc/rc$d.d/K00n4-boot"
done
# Removable TF card (exFAT via exfat-fuse). The 3.18 kernel has no exfat
# driver and this image has no udev; n4-sdcard mounts /dev/mmcblk1p1 under
# /media/<LABEL> at boot and wires busybox mdev as the hotplug helper.
for d in 2 3 4 5; do
    rm -f "$R/etc/rc$d.d/"*n4-sdcard
    ln -sf ../init.d/n4-sdcard "$R/etc/rc$d.d/S13n4-sdcard"
done
ln -sfn /bin/busybox "$R/sbin/mdev" 2>/dev/null || true
echo "--- n4-sdcard links:"
ls -la "$R/etc/rc2.d/" | grep n4-sdcard
echo "--- n4-boot links:"
ls -la "$R/etc/rcS.d/" | grep n4
ls -la "$R/etc/rc2.d/" | grep n4
ls -la "$R/etc/rc0.d/" | grep n4
echo "--- stray *-boot init scripts:"
ls "$R"/etc/init.d/*-boot 2>/dev/null | grep -v '/n4-boot$' || echo none
echo "--- stray sshd drop-ins:"
ls "$R"/etc/ssh/sshd_config.d/10-*.conf 2>/dev/null | grep -v '/10-n4\.conf$' || echo none

# 5. Remove runtime residue and caches.
rm -rf "$R/tmp/"* "$R/tmp/".[!.]* 2>/dev/null || true
rm -rf "$R/var/tmp/"* 2>/dev/null || true
mkdir -p "$R/tmp/.X11-unix" "$R/tmp/xdg-root" "$R/root/logs"
chmod 1777 "$R/tmp" "$R/tmp/.X11-unix"
chmod 700 "$R/tmp/xdg-root"
rm -f "$R/var/log/apt/"* "$R/var/log/dpkg.log" "$R/var/log/alternatives.log" \
      "$R/var/log/bootstrap.log" "$R/var/log/fontconfig.log" 2>/dev/null || true
rm -rf "$R/var/cache/apt/"*.deb "$R/var/lib/apt/lists/"* "$R/root/.cache" \
       "$R/root/.config/spark-union" "$R/root/.local/share/recently-used.xbel" \
       "$R/root/.local/share/Trash" 2>/dev/null || true
mkdir -p "$R/var/cache/apt/archives/partial" "$R/var/lib/apt/lists/partial"

# 6. Old host residues inside the Debian root.
rm -rf "$R/root/.bash_history" "$R/root/.wget-hsts" "$R/root/.lesshst" 2>/dev/null || true
sed -i '/deb\.debian\.org/d' "$R/etc/hosts" 2>/dev/null || true
find "$R/root" "$R/home" -maxdepth 3 -name '.ssh' -type d 2>/dev/null

# 7. Verify no leftovers.
echo "--- leftover ssh host keys:"
ls "$R"/etc/ssh/ssh_host_* 2>/dev/null || echo none
echo "--- machine-id bytes: $(wc -c < "$R/etc/machine-id")"
echo "--- wpa networks in publish root: $(grep -c '^[[:space:]]*network=' "$R/etc/wpa_supplicant/wpa_supplicant.conf" 2>/dev/null || echo 0)"
echo "--- authorized_keys:"
find "$R" -name authorized_keys 2>/dev/null || true
echo cleanup-ok
