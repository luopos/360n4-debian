#!/bin/sh
# n4-sdcard.sh - mount the removable TF card (exFAT/FAT) on the 360 N4.
# Safe to call repeatedly: from boot init, from mdev hotplug, or by hand.
# Usage: n4-sdcard.sh            (no args; env ACTION=remove is ignored)
PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin
export PATH

DEV="${N4_SDCARD_DEV:-/dev/mmcblk1p1}"
LOG=/root/logs/sdcard.log

log() {
    mkdir -p /root/logs 2>/dev/null
    printf '%s %s\n' "$(date '+%Y-%m-%d %H:%M:%S')" "$*" >>"$LOG" 2>/dev/null
}

# mdev hotplug calls us with ACTION=remove before /dev node removal: nothing to do.
[ "${ACTION:-add}" = "remove" ] && exit 0

# Serialize concurrent runs (boot init + mdev hotplug + manual run).
exec 9>/run/n4-sdcard.lock 2>/dev/null || exit 0
if command -v flock >/dev/null 2>&1; then
    flock -w 20 9 || exit 0
fi

# Wait for the partition device (up to ~15 s on cold boot / hotplug).
i=0
while [ ! -b "$DEV" ] && [ "$i" -lt 10 ]; do
    sleep 1
    i=$((i + 1))
done
[ -b "$DEV" ] || exit 0          # no card inserted: stay quiet

# Filesystem type (probe both blkid modes; a just-added card can be slow).
TYPE=""
i=0
while [ -z "$TYPE" ] && [ "$i" -lt 10 ]; do
    TYPE=$(blkid -o value -s TYPE "$DEV" 2>/dev/null)
    [ -n "$TYPE" ] && break
    TYPE=$(blkid -p -o value -s TYPE "$DEV" 2>/dev/null)
    [ -n "$TYPE" ] && break
    sleep 1
    i=$((i + 1))
done

case "$TYPE" in
    exfat|vfat) ;;
    *) [ -n "$TYPE" ] && log "unsupported filesystem '$TYPE' on $DEV, skipping"
       exit 0 ;;
esac

# Already mounted anywhere (by us, udisks/gvfs, or a previous run): nothing to do.
if grep -qs "^$DEV " /proc/mounts; then
    exit 0
fi

LABEL=$(blkid -o value -s LABEL "$DEV" 2>/dev/null)
SAFE=$(printf '%s' "$LABEL" | sed 's/[^A-Za-z0-9._-]/_/g; s/^[._-]*//; s/[._-]*$//')
[ -n "$SAFE" ] || SAFE=sdcard
MNT="/media/$SAFE"

mkdir -p "$MNT" 2>/dev/null
[ -d "$MNT" ] || { log "cannot create mountpoint $MNT"; exit 1; }

if [ "$TYPE" = "exfat" ]; then
    # exfat-fuse (no in-kernel exfat in the 3.18 MTK kernel)
    OPTS="uid=0,gid=0,umask=022,iocharset=utf8"
    if /usr/sbin/mount.exfat "$DEV" "$MNT" -o "$OPTS" >/dev/null 2>&1; then
        log "mounted $DEV ($TYPE, label=$LABEL) on $MNT"
        exit 0
    fi
else
    OPTS="uid=0,gid=0,umask=022,iocharset=utf8,utf8"
    if mount -t vfat -o "$OPTS" "$DEV" "$MNT" >/dev/null 2>&1; then
        log "mounted $DEV ($TYPE, label=$LABEL) on $MNT"
        exit 0
    fi
fi

log "mount failed for $DEV ($TYPE, label=$LABEL) on $MNT"
exit 1
