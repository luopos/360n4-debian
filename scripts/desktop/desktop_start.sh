#!/bin/sh
# 360 N4 Debian 12: on-demand Chinese LXQt desktop supervisor.
#
# Started by fbscreen on triple power press. It owns the framebuffer while the
# desktop runs: /tmp/desktop.lock (holding this script's pid) makes fbscreen
# pause drawing/blanking. When the desktop exits (triple power -> deskpowerd ->
# desktop_stop.sh, or lxqt-session exits) the trap stops Xorg and every desktop
# process, removes the lock, and fbscreen repaints the status page.
PATH=/usr/sbin:/usr/bin:/sbin:/bin:/usr/local/sbin:/usr/local/bin
export PATH
HOME=/root
export HOME

LOG=/root/logs/desktop.log
LOCK=/tmp/desktop.lock
STOP=/tmp/desktop.stop
mkdir -p /root/logs
log() { printf '%s %s\n' "$(date '+%Y-%m-%d %H:%M:%S')" "$*" >> "$LOG"; }

XORG_PID=
SESSION_PID=
DESKPOWERD_PID=
CLEANED=0

kill_stack() {
    sig=$1
    # Match /proc/<pid>/comm, never raw command lines: a remote `ssh ... sh -c`
    # whose script mentions these names must not kill itself. comm is truncated
    # to 15 bytes, and the display check keeps other sessions out.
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
            # Any process on the desktop display (Qt5 LXQt modules, Openbox,
            # pcmanfm-qt, Spark/Electron children, terminals, ...), not only
            # the names known when this script was written.
            tr '\000' '\n' < "$proc/environ" 2>/dev/null | grep -qx 'DISPLAY=:0' || continue
        fi
        kill "-$sig" "$pid" 2>/dev/null
    done
    # PIDs created by this supervisor are still signalled directly.
    [ -n "$SESSION_PID" ] && kill "-$sig" "$SESSION_PID" 2>/dev/null
}

cleanup() {
    [ "$CLEANED" = 1 ] && return
    CLEANED=1
    trap '' TERM INT HUP
    log "cleanup start"
    kill_stack TERM
    sleep 0.4
    kill_stack KILL
    if [ -n "$XORG_PID" ]; then
        kill -TERM "$XORG_PID" 2>/dev/null
        i=0
        while [ $i -lt 20 ] && kill -0 "$XORG_PID" 2>/dev/null; do
            sleep 0.1
            i=$((i+1))
        done
        kill -KILL "$XORG_PID" 2>/dev/null
    fi
    if [ -n "$DESKPOWERD_PID" ]; then
        kill -TERM "$DESKPOWERD_PID" 2>/dev/null
        i=0
        while [ $i -lt 10 ] && kill -0 "$DESKPOWERD_PID" 2>/dev/null; do
            sleep 0.1
            i=$((i+1))
        done
        kill -KILL "$DESKPOWERD_PID" 2>/dev/null
    fi
    rm -f /tmp/.X0-lock /tmp/.X11-unix/X0
    /root/desktop/fbrbswap restore >> "$LOG" 2>&1
    sleep 0.2
    rm -f "$LOCK" "$STOP" /tmp/deskpower.state /tmp/softkbd.pid
    log "cleanup done"
}
trap 'cleanup; exit 0' TERM INT HUP

# already running?
if [ -f "$LOCK" ]; then
    old=$(cat "$LOCK" 2>/dev/null)
    if [ -n "$old" ] && kill -0 "$old" 2>/dev/null; then
        log "desktop already running pid=$old"
        exit 0
    fi
    rm -f "$LOCK"
fi
rm -f "$STOP" /tmp/deskpower.state
echo $$ > "$LOCK"
log "desktop start pid=$$"

# stale Xorg left by a crashed run?
if [ -f /tmp/.X0-lock ]; then
    xp=$(tr -dc '0-9' < /tmp/.X0-lock 2>/dev/null)
    if [ -n "$xp" ] && kill -0 "$xp" 2>/dev/null; then
        log "Xorg already running pid=$xp -> abort"
        rm -f "$LOCK"
        exit 1
    fi
    rm -f /tmp/.X0-lock /tmp/.X11-unix/X0
fi
# clear leftovers from a previous desktop that did not clean up properly
kill_stack KILL

# Entering the desktop can happen while fbscreen has the panel blanked;
# make sure Xorg comes up with a lit screen.
if [ -x /root/fbscreen ]; then
    /root/fbscreen --unblank >> "$LOG" 2>&1 || true
fi

mkdir -p /tmp/.X11-unix /tmp/xdg-root "$HOME/.config/lxqt" "$HOME/.config/openbox" \
         "$HOME/.config/autostart" "$HOME/.local/share/applications" "$HOME/Desktop"
chmod 1777 /tmp/.X11-unix
chmod 700 /tmp/xdg-root
# Publish project launchers on the desktop as well as in the application menu.
for shortcut in "$HOME"/.local/share/applications/n4-*.desktop; do
    [ -f "$shortcut" ] || continue
    [ -e "$HOME/Desktop/${shortcut##*/}" ] || cp "$shortcut" "$HOME/Desktop/${shortcut##*/}"
    if [ "$shortcut" -nt "$HOME/Desktop/${shortcut##*/}" ]; then
        cp "$shortcut" "$HOME/Desktop/${shortcut##*/}"
    fi
    chmod 755 "$HOME/Desktop/${shortcut##*/}"
done

# Make desktop launchers trusted via the active GVFS metadata service. This
# must run after LXQt's D-Bus session starts; without its bus address gio's
# local backend rejects metadata::trust as unsupported.

# The mtkfb driver reports RGBX in fb_var_screeninfo but the panel actually
# scans out BGRA bytes.  fbscreen writes raw BGRA so it is unaffected, but Xorg
# fbdev trusts fb_var and would swap red/blue.  Swap the reported offsets
# before Xorg starts and restore them when the desktop exits.
/root/desktop/fbrbswap swap >> "$LOG" 2>&1

# Xorg fbdev with "Rotate CW": logical landscape 1920x1080 on the 1088x1920 panel.
# Debian keeps the server at /usr/lib/xorg/Xorg; /usr/bin/Xorg is only the
# Xorg.wrap launcher, which rejects root outside a local console. Run the
# server directly (this script is root, started from the init boot chain).
XORG=/usr/lib/xorg/Xorg
[ -x "$XORG" ] || XORG=/usr/bin/Xorg
"$XORG" :0 -sharevts -novtswitch -nolisten tcp -noreset \
    -logfile /root/logs/Xorg.log >> "$LOG" 2>&1 &
XORG_PID=$!

export DISPLAY=:0
i=0
XINPUT_READY=0
while [ $i -lt 120 ]; do
    kill -0 "$XORG_PID" 2>/dev/null || break
    if timeout 2 xinput list >/dev/null 2>&1; then XINPUT_READY=1; break; fi
    sleep 0.1
    i=$((i+1))
done
if ! kill -0 "$XORG_PID" 2>/dev/null || [ "$XINPUT_READY" != 1 ]; then
    log "Xorg failed to start or xinput did not become ready"
    cleanup
    exit 1
fi
log "Xorg ready pid=$XORG_PID"

# Touch panel is physically portrait; rotate its coordinates CW to match the
# rotated logical screen.  The evdev Xorg Option is ignored, so xinput is used.
if xinput list --name-only 2>/dev/null | grep -qx N4Touch; then
    if ! timeout 3 xinput set-prop N4Touch 'Coordinate Transformation Matrix' \
        0 1 0 -1 0 1 0 0 1 >> "$LOG" 2>&1; then
        log "ERROR: failed to set N4Touch rotation matrix"
        cleanup
        exit 1
    fi
else
    log "WARN: N4Touch not present; continuing without touch rotation"
fi
# no X screen saver / DPMS while the desktop is up (fbscreen controls backlight)
xset s off >> "$LOG" 2>&1
xset -dpms >> "$LOG" 2>&1

# Input/power daemon controls 30-second idle blanking and preserves the
# three-press KEY_POWER exit gesture. Touch wake is swallowed until release.
# Without --bright it reads the live backlight value right before blanking and
# restores exactly that value, so a brightness changed in the desktop sticks.
/root/desktop/deskpowerd --idle 30 --touchdev /dev/input/event22 >> "$LOG" 2>&1 &
DESKPOWERD_PID=$!
log "deskpowerd pid=$DESKPOWERD_PID"

export LANG=zh_CN.UTF-8
export LC_ALL=zh_CN.UTF-8
export LANGUAGE=zh_CN
export XDG_RUNTIME_DIR=/tmp/xdg-root
export XDG_CURRENT_DESKTOP=LXQt
export XDG_MENU_PREFIX=lxqt-
export QT_QPA_PLATFORMTHEME=lxqt
# 1920x1080 native landscape with 1.5x Qt scaling = 1280x720 logical layout,
# sized for the 5.5" phone panel and finger targets.
export QT_SCALE_FACTOR=1.5
export QT_FONT_DPI=120
export GTK_CSD=0
export GTK_OVERLAY_SCROLLING=0

# dbus-run-session gives lxqt-session its own session bus; session.conf tells
# lxqt-session to start Openbox as the window manager.
dbus-run-session -- lxqt-session >> "$LOG" 2>&1 &
SESSION_PID=$!
log "lxqt-session pid=$SESSION_PID"

# The supervisor is the parent of dbus-run-session and does not inherit its
# child bus address. Read the live lxqt-session environment when respawning the
# desktop manager, or pcmanfm-qt exits right away on this setup.
start_pcmanfm_desktop() {
    dbus_addr=
    for p in $(pidof lxqt-session 2>/dev/null); do
        dbus_addr=$(tr '\000' '\n' < "/proc/$p/environ" 2>/dev/null | \
            sed -n 's/^DBUS_SESSION_BUS_ADDRESS=//p' | head -1)
        [ -n "$dbus_addr" ] && break
    done
    if [ -n "$dbus_addr" ]; then
        DBUS_SESSION_BUS_ADDRESS="$dbus_addr" pcmanfm-qt --desktop --profile=lxqt >> "$LOG" 2>&1 &
    else
        pcmanfm-qt --desktop --profile=lxqt >> "$LOG" 2>&1 &
    fi
    log "pcmanfm-qt desktop launched pid=$!"
}

# Wait for the session to end or for a stop request from deskpower.
# pcmanfm-qt (which draws the wallpaper) has been seen to exit silently after a
# while on this old kernel; keep an eye on it and respawn it if it disappears.
TICKS=0
while :; do
    [ -f "$STOP" ] && break
    st=$(awk '/^State:/{print $2}' "/proc/$SESSION_PID/status" 2>/dev/null)
    [ -z "$st" ] && break
    [ "$st" = "Z" ] && break
    TICKS=$((TICKS + 1))
    # give lxqt-session ~6 s to start autostart programs, then check every 3 s
    if [ "$TICKS" -ge 20 ] && [ $((TICKS % 10)) -eq 0 ]; then
        # pidof matches the real process only; pgrep -f would also match any
        # shell command line that happens to contain the pattern text.
        if ! pidof pcmanfm-qt >/dev/null 2>&1; then
            log "pcmanfm-qt desktop missing -> respawn"
            start_pcmanfm_desktop
        fi
        # Apply trust bits after gvfsd-metadata comes up on the live session bus.
        # Existing trust values are cheap to reapply; attempt once per session.
        if [ "$TICKS" -eq 20 ]; then
            for p in $(pidof lxqt-session 2>/dev/null); do
                dbus_addr=$(tr '\000' '\n' < "/proc/$p/environ" 2>/dev/null | sed -n 's/^DBUS_SESSION_BUS_ADDRESS=//p' | head -1)
                [ -n "$dbus_addr" ] || continue
                for shortcut in "$HOME"/Desktop/n4-*.desktop; do
                    [ -f "$shortcut" ] || continue
                    DBUS_SESSION_BUS_ADDRESS="$dbus_addr" gio set "$shortcut" metadata::trust true >> "$LOG" 2>&1 || true
                done
                break
            done
        fi
    fi
    sleep 0.3
done
log "session ended (stop=$([ -f "$STOP" ] && echo yes || echo no) state=${st:-gone})"
cleanup
exit 0
