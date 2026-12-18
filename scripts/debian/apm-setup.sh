#!/bin/sh
# Enable APM (Amber Package Manager) on the 360 N4 Debian 12 root.
#
# Spark Store installs most of its arm64 apps through APM: the Electron main
# process downloads <pkg>_<ver>_<arch>.deb and runs
#   /opt/spark-store/extras/shell-caller.sh apm ssinstall <deb>
# APM's own runtime (apm 2.x: fuse-overlayfs + bwrap) does not need systemd at
# all, but the upstream .deb declares
#   Depends: ..., policykit-1 | pkexec | polkit-1 | polkit, systemd, ...
# so `aptss install apm` / `ssinstall apm_*.deb` fails on this image:
#   systemd conflicts with libelogind0 (libelogind0 Conflicts: libsystemd0).
# The store then shows "未安装 APM，无法继续安装此应用" for every APM app.
#
# This script repacks the stock apm .deb with those two dependency clauses
# removed, installs it with dpkg, and neutralises the systemctl calls in its
# maintainer scripts.  Afterwards the store's normal `apm ...` path works and
# the store no longer tries to "install APM" itself.
#
# Run as root inside the Debian root (on the device over SSH, or in a chroot
# of the image root tree).  Idempotent.
#
#   sh scripts/debian/apm-setup.sh [/path/to/apm_2.1.0~rc6_all.deb]
#
# Runtime prerequisites installed from Debian bookworm when missing:
#   bubblewrap fuse-overlayfs zstd gpgv xz-utils aria2 zenity fakeroot
#   bash-completion procps coreutils util-linux tar curl libnotify-bin
#   xdg-user-dirs
set -eu

APM_DEB_URL="https://d.spark-app.store/aarch64-store/tools/apm/apm_2.1.0~rc6_all.deb"
APM_DEB_VERSION="2.1.0~rc6"

[ "$(id -u)" = "0" ] || { echo "apm-setup: must run as root" >&2; exit 1; }

# --- 1. runtime dependencies (Debian archive, not the spark repo) -----------
need=""
for p in fuse-overlayfs zstd gpgv xz-utils aria2 zenity fakeroot \
         bash-completion procps coreutils util-linux tar curl libnotify-bin \
         xdg-user-dirs bubblewrap; do
    if ! dpkg-query -W -f='${Status}' "$p" 2>/dev/null | grep -q 'install ok installed'; then
        need="$need $p"
    fi
done
if [ -n "$need" ]; then
    echo "apm-setup: installing Debian runtime deps:$need"
    apt-get -o APT::Sandbox::User=root update
    # shellcheck disable=SC2086
    apt-get -o APT::Sandbox::User=root install -y --no-install-recommends $need
fi

# --- 2. locate the stock apm .deb ------------------------------------------
DEB="${1:-}"
if [ -z "$DEB" ]; then
    DEB="/tmp/apm_${APM_DEB_VERSION}_all.deb"
    if [ ! -s "$DEB" ] || ! dpkg-deb -f "$DEB" Package 2>/dev/null | grep -qx apm; then
        echo "apm-setup: downloading $APM_DEB_URL"
        curl -fsSL -o "$DEB" "$APM_DEB_URL"
    fi
fi
[ -s "$DEB" ] || { echo "apm-setup: $DEB missing" >&2; exit 1; }
pkg="$(dpkg-deb -f "$DEB" Package 2>/dev/null || true)"
[ "$pkg" = "apm" ] || { echo "apm-setup: $DEB is not the apm package (got '$pkg')" >&2; exit 1; }

# --- 3. repack without systemd / polkit ------------------------------------
work="$(mktemp -d /tmp/apm-setup.XXXXXX)"
trap 'rm -rf "$work"' EXIT
dpkg-deb -R "$DEB" "$work/deb"
ctl="$work/deb/DEBIAN/control"
awk '
/^Depends:/ {
    line = $0
    sub(/^Depends:[ \t]*/, "", line)
    n = split(line, parts, /,[ \t]*/)
    out = ""
    for (i = 1; i <= n; i++) {
        p = parts[i]
        # systemd: conflicts with libelogind0; polkit: pulls in policykit-1
        if (p == "systemd" || p ~ /polkit/ || p ~ /policykit/) continue
        out = (out == "" ? p : out ", " p)
    }
    print "Depends: " out
    next
}
{ print }
' "$ctl" > "$ctl.new"
mv "$ctl.new" "$ctl"

# Maintainer scripts call systemctl; this image is SysV-only.  Replace the
# command with `:` (no-op); the lines already end in `|| true`.
for f in "$work/deb/DEBIAN/postinst" "$work/deb/DEBIAN/postrm" "$work/deb/DEBIAN/prerm"; do
    [ -f "$f" ] || continue
    sed -i -E 's/^([[:space:]]*)systemctl /\1: /' "$f"
done

OUT="$work/apm_${APM_DEB_VERSION}_n4_all.deb"
dpkg-deb --build "$work/deb" "$OUT" >/dev/null
echo "apm-setup: repacked $(basename "$OUT") (Depends: $(dpkg-deb -f "$OUT" Depends))"

# --- 4. install (upgrade in place if the stock version is already there) ---
if dpkg-query -W -f='${Status}' apm 2>/dev/null | grep -q 'install ok installed'; then
    if [ "$(dpkg-query -W -f='${Version}' apm)" = "$APM_DEB_VERSION" ]; then
        echo "apm-setup: apm $APM_DEB_VERSION already installed"
    fi
fi
dpkg -i "$OUT"
# Keep apt/aptss from pulling the stock (systemd-depending) apm again; the
# rebuild is still available on disk for future upgrades.
apt-mark hold apm >/dev/null 2>&1 || true

# --- 5. verify --------------------------------------------------------------
command -v apm >/dev/null 2>&1 || { echo "apm-setup: apm command missing" >&2; exit 1; }
echo "apm-setup: $(apm --version | head -n 1) at $(command -v apm)"
