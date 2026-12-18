#!/usr/bin/env python3
"""Stage the 360 N4 Debian 12 config overlay as a tar.gz for /opt/deb-root.

The overlay contains only static configuration and board scripts:
  * LXQt/Openbox/PCManFM-Qt/QTerminal configs under /root/.config
  * desktop launchers under /root/.local/share/applications and /root/Desktop
  * /root/desktop/{desktop_start.sh,desktop_stop.sh,softkbd,icons/*}
  * /etc/X11/xorg.conf
  * /etc/init.d/n4-boot, /etc/init.d/udev, /etc/fstab

Binary helpers (fbscreen, wifigui, wmtsafe, wmt_resp, deskpowerd, fbinfo,
fbrbswap) live on the device under /root and are copied separately; wpa
credentials and authorized_keys are never staged from this repository.

usage: python3 scripts/debian/stage.py OUT.tar.gz
"""
import io
import os
import sys
import tarfile

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(os.path.dirname(HERE))
DESKTOP = os.path.join(REPO, 'scripts', 'desktop')
DEB = os.path.join(REPO, 'scripts', 'debian')

# (archive path, source path, mode)
FILES = []


def add(dst, src, mode=0o644):
    FILES.append((dst, src, mode))


for n in ('lxqt.conf', 'panel.conf', 'session.conf', 'lxqt-runner.conf',
          'globalkeyshortcuts.conf', 'power.conf'):
    add('root/.config/lxqt/' + n, os.path.join(DESKTOP, n))

add('root/.config/openbox/rc.xml', os.path.join(DESKTOP, 'rc.xml'))
add('root/.config/openbox/menu.xml', os.path.join(DESKTOP, 'menu.xml'))
add('root/.config/pcmanfm-qt/lxqt/settings.conf', os.path.join(DESKTOP, 'pcmanfm-settings.conf'))
add('root/.config/qterminal.org/qterminal.ini', os.path.join(DESKTOP, 'qterminal.ini'))
add('root/.config/mimeapps.list', os.path.join(DESKTOP, 'mimeapps.list'))
add('root/.config/user-dirs.dirs', os.path.join(DESKTOP, 'user-dirs.dirs'))
add('root/.config/user-dirs.locale', os.path.join(DESKTOP, 'user-dirs.locale'))

for n in ('n4-exit.desktop', 'n4-files.desktop', 'n4-keyboard.desktop',
          'n4-spark.desktop', 'n4-terminal.desktop'):
    src = os.path.join(DESKTOP, n)
    add('root/.local/share/applications/' + n, src)
    # Install copies on ~/Desktop as executable launchers. PCManFM-Qt also
    # needs GVFS metadata::trust set from the live LXQt session bus; the desktop
    # supervisor applies that once the session is available.
    add('root/Desktop/' + n, src, 0o755)

for n in ('n4-exit.svg', 'n4-files.svg', 'n4-keyboard.svg', 'n4-spark.png',
          'n4-terminal.svg'):
    add('root/desktop/icons/' + n, os.path.join(DESKTOP, 'icons', n))

add('root/desktop/desktop_start.sh', os.path.join(DESKTOP, 'desktop_start.sh'), 0o755)
add('root/desktop/desktop_stop.sh', os.path.join(DESKTOP, 'desktop_stop.sh'), 0o755)
add('root/desktop/softkbd', os.path.join(DESKTOP, 'softkbd'), 0o755)

add('etc/X11/xorg.conf', os.path.join(DESKTOP, 'xorg.conf'))

# Disable desktop services that fight the framebuffer status screen:
# LXQt's own power manager blanks the X screen, xscreensaver locks it, and
# qlipper/print applets are useless on a phone panel.
AUTOSTART_OFF = {
    'lxqt-powermanagement.desktop': 'LXQt Power Management',
    'lxqt-xscreensaver-autostart.desktop': 'Screen saver',
    'lxqt-qlipper-autostart.desktop': 'Clipboard',
    'print-applet.desktop': 'Print applet',
}

add('etc/init.d/n4-boot', os.path.join(DEB, 'init.d', 'n4-boot'), 0o755)
add('etc/init.d/udev', os.path.join(DEB, 'root', 'etc', 'init.d', 'udev'), 0o755)
add('etc/init.d/n4-sdcard', os.path.join(DEB, 'root', 'etc', 'init.d', 'n4-sdcard'), 0o755)
add('usr/local/sbin/n4-sdcard.sh', os.path.join(DEB, 'root', 'usr', 'local', 'sbin', 'n4-sdcard.sh'), 0o755)
add('etc/mdev.conf', os.path.join(DEB, 'root', 'etc', 'mdev.conf'))
add('usr/local/sbin/n4-apm-setup', os.path.join(DEB, 'apm-setup.sh'), 0o755)
add('etc/fstab', os.path.join(DEB, 'root', 'etc', 'fstab'))
# Public image: no private credentials/identity.  Placeholder Wi-Fi config,
# real inittab (ACM console), and key-only, password-less root SSH policy.
add('etc/inittab', os.path.join(DEB, 'root', 'etc', 'inittab'))
add('etc/wpa_supplicant/wpa_supplicant.conf',
    os.path.join(DEB, 'root', 'etc', 'wpa_supplicant', 'wpa_supplicant.conf'), 0o600)
add('etc/resolv.conf', os.path.join(DEB, 'root', 'etc', 'resolv.conf'))
add('etc/ssh/sshd_config.d/10-n4.conf',
    os.path.join(DEB, 'root', 'etc', 'ssh', 'sshd_config.d', '10-n4.conf'))

DIRS = sorted({os.path.dirname(p) for p, _, _ in FILES if os.path.dirname(p)},
              key=lambda d: (d.count('/'), d))
for p, _, _ in FILES:
    parts = p.split('/')
    for i in range(1, len(parts)):
        d = '/'.join(parts[:i])
        if d and d not in DIRS:
            DIRS.append(d)
DIRS = sorted(set(DIRS), key=lambda d: (d.count('/'), d))


def main(out):
    with tarfile.open(out, 'w:gz') as tf:
        for d in DIRS:
            ti = tarfile.TarInfo(d)
            ti.type = tarfile.DIRTYPE
            ti.mode = 0o755
            ti.mtime = 0
            tf.addfile(ti)
        for dst, src, mode in FILES:
            with open(src, 'rb') as fh:
                data = fh.read()
            # Windows Git checkouts may materialize CRLF despite the LF blob.
            # Preserve shell/Python syntax when writing these files into the
            # target Debian root; CRLF breaks POSIX shell line continuations
            # and can make `case ... in`/`for ...; do` syntax invalid.
            if src.endswith(('.sh', '.py', '.conf')):
                data = data.replace(b'\r\n', b'\n')
            ti = tarfile.TarInfo(dst)
            ti.size = len(data)
            ti.mode = mode
            ti.mtime = 0
            tf.addfile(ti, io.BytesIO(data))
        for dst, name in AUTOSTART_OFF.items():
            data = ('[Desktop Entry]\nType=Application\nName=%s\nHidden=true\n'
                    'X-GNOME-Autostart-enabled=false\n' % name).encode()
            ti = tarfile.TarInfo('root/.config/autostart/' + dst)
            ti.size = len(data)
            ti.mode = 0o644
            ti.mtime = 0
            tf.addfile(ti, io.BytesIO(data))
    print('staged %d files -> %s (%d bytes)' % (len(FILES) + len(AUTOSTART_OFF), out,
                                               os.path.getsize(out)))


if __name__ == '__main__':
    if len(sys.argv) != 2:
        sys.exit('usage: stage.py OUT.tar.gz')
    main(sys.argv[1])
