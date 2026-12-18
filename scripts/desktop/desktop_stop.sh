#!/bin/sh
# 360 N4 Debian 12: ask the on-demand desktop supervisor to leave the desktop.
#   desktop_stop.sh          graceful stop (signal supervisor, wait for lock gone)
#   desktop_stop.sh --force  kill the desktop stack + Xorg and drop locks, only
#                            if a lock is still present (used as a fallback).
PATH=/usr/sbin:/usr/bin:/sbin:/bin:/usr/local/sbin:/usr/local/bin
export PATH
LOG=/root/logs/desktop.log
LOCK=/tmp/desktop.lock
STOP=/tmp/desktop.stop
mkdir -p /root/logs
log() { printf '%s %s\n' "$(date '+%Y-%m-%d %H:%M:%S')" "$*" >> "$LOG"; }

kill_desktop_stack() {
    sig=$1
    for proc in /proc/[0-9]*; do
        [ -d "$proc" ] || continue
        pid=${proc##*/}
        [ "$pid" = "$$" ] && continue
        [ -r "$proc/comm" ] || continue
        IFS= read -r comm < "$proc/comm" || continue
        args=$(tr '\000' ' ' < "$proc/cmdline" 2>/dev/null)
        if [ "$comm" = Xorg ]; then
            case " $args " in *" :0 "*) ;; *) continue ;; esac
        elif [ "$comm" = dbus-daemon ]; then
            # Session bus only; the system bus and other sessions stay alive.
            case " $args " in *" --session "*) ;; *) continue ;; esac
            tr '\000' '\n' < "$proc/environ" 2>/dev/null | grep -qx 'DISPLAY=:0' || continue
        else
            tr '\000' '\n' < "$proc/environ" 2>/dev/null | grep -qx 'DISPLAY=:0' || continue
        fi
        kill "-$sig" "$pid" 2>/dev/null
    done
}

force_clean() {
    log "force cleanup"
    kill_desktop_stack TERM
    sleep 0.4
    kill_desktop_stack KILL
    [ -x /root/desktop/fbrbswap ] && /root/desktop/fbrbswap restore >> "$LOG" 2>&1
    rm -f /tmp/.X0-lock /tmp/.X11-unix/X0 "$LOCK" "$STOP" /tmp/deskpower.state /tmp/softkbd.pid
    log "force cleanup done"
}

if [ "$1" = "--force" ]; then
    # only act if the supervisor did not already finish the job
    if [ -f "$LOCK" ] || [ -f "$STOP" ]; then
        force_clean
    fi
    exit 0
fi

if [ ! -f "$LOCK" ]; then
    echo "desktop not running"
    exit 0
fi
touch "$STOP"
pid=$(cat "$LOCK" 2>/dev/null)
if [ -n "$pid" ] && kill -0 "$pid" 2>/dev/null; then
    kill -TERM "$pid" 2>/dev/null
    i=0
    # kill_stack scans /proc and runs tr per process; on this device cleanup
    # can take ~7 s. Wait long enough for graceful cleanup before force-kill.
    while [ $i -lt 150 ]; do
        [ -f "$LOCK" ] || exit 0
        sleep 0.2
        i=$((i+1))
    done
    log "supervisor pid=$pid did not exit in time"
fi
force_clean
