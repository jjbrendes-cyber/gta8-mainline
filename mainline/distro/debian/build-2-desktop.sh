# second stage: user, Chicago95, Xfce settings (root in WSL)
set -e
W=/root/debian-gta8; R=$W/root; C=$W/Chicago95; H=$R/home/jake
[ -x $R/usr/bin/startxfce4 ] || { echo "no xfce in root"; exit 1; }
ex() { chroot $R /usr/bin/env -i PATH=/usr/sbin:/usr/bin:/sbin:/bin HOME=/root LANG=C.UTF-8 "$@"; }
grep -q '^jake:' $R/etc/passwd || ex useradd -m -u 1000 -s /bin/bash jake
for g in "video 27" "render 29" "input 23" "audio 18"; do set -- $g; done
ex usermod -aG sudo,video,audio,input jake
echo 'jake ALL=(ALL) NOPASSWD: ALL' > $R/etc/sudoers.d/jake; chmod 440 $R/etc/sudoers.d/jake   # same as doas in the Alpine base
echo tab-a8 > $R/etc/hostname; printf '127.0.0.1 localhost tab-a8 gta8-alpine\n' > $R/etc/hosts
mkdir -p $R/usr/share/themes $R/usr/share/icons
cp -r $C/Theme/Chicago95 $R/usr/share/themes/
cp -r $C/Icons/Chicago95 $C/Cursors/Chicago95_Standard_Cursors $R/usr/share/icons/
mkdir -p $R/usr/share/doc/chicago95; cp $C/README.md $C/CREDITS $R/usr/share/doc/chicago95/
X=$H/.config/xfce4/xfconf/xfce-perchannel-xml; mkdir -p $X $H/.config/gtk-3.0
cat > $X/xsettings.xml <<'X'
<?xml version="1.0" encoding="UTF-8"?>
<channel name="xsettings" version="1.0">
  <property name="Net" type="empty">
    <property name="ThemeName" type="string" value="Chicago95"/>
    <property name="IconThemeName" type="string" value="Chicago95"/>
    <property name="DoubleClickTime" type="int" value="600"/>
    <property name="DoubleClickDistance" type="int" value="24"/>
  </property>
  <property name="Xft" type="empty"><property name="DPI" type="int" value="96"/></property>
  <property name="Gtk" type="empty">
    <property name="FontName" type="string" value="Liberation Sans 10"/>
    <property name="CursorThemeName" type="string" value="Chicago95_Standard_Cursors"/>
  </property>
</channel>
X
cat > $X/xfwm4.xml <<'X'
<?xml version="1.0" encoding="UTF-8"?>
<channel name="xfwm4" version="1.0">
  <property name="general" type="empty">
    <property name="theme" type="string" value="Chicago95"/>
    <property name="title_font" type="string" value="Liberation Sans Bold 10"/>
    <property name="title_alignment" type="string" value="left"/>
    <property name="button_layout" type="string" value="O|HMC"/>
    <property name="use_compositing" type="bool" value="false"/>
    <property name="workspace_count" type="int" value="1"/>
  </property>
</channel>
X
cat > $X/xfce4-desktop.xml <<'X'
<?xml version="1.0" encoding="UTF-8"?>
<channel name="xfce4-desktop" version="1.0">
  <property name="backdrop" type="empty"><property name="screen0" type="empty"><property name="monitorXWAYLAND0" type="empty"><property name="workspace0" type="empty">
    <property name="image-style" type="int" value="0"/>
    <property name="color-style" type="int" value="0"/>
    <property name="rgba1" type="array"><value type="double" value="0"/><value type="double" value="0.501961"/><value type="double" value="0.501961"/><value type="double" value="1"/></property>
  </property></property></property></property>
</channel>
X
cat > $X/xfce4-panel.xml <<'X'
<?xml version="1.0" encoding="UTF-8"?>
<channel name="xfce4-panel" version="1.0">
  <property name="configver" type="int" value="2"/>
  <property name="panels" type="array"><value type="int" value="1"/>
    <property name="panel-1" type="empty">
      <property name="position" type="string" value="p=10;x=0;y=0"/>
      <property name="position-locked" type="bool" value="true"/>
      <property name="length" type="uint" value="100"/>
      <property name="size" type="uint" value="36"/>
      <property name="icon-size" type="uint" value="24"/>
      <property name="plugin-ids" type="array"><value type="int" value="1"/><value type="int" value="2"/><value type="int" value="3"/><value type="int" value="4"/><value type="int" value="5"/><value type="int" value="6"/></property>
    </property>
  </property>
  <property name="plugins" type="empty">
    <property name="plugin-1" type="string" value="whiskermenu">
      <property name="button-title" type="string" value="Start"/>
      <property name="show-button-title" type="bool" value="true"/>
      <property name="show-button-icon" type="bool" value="true"/>
    </property>
    <property name="plugin-2" type="string" value="tasklist"><property name="flat-buttons" type="bool" value="false"/><property name="show-handle" type="bool" value="false"/></property>
    <property name="plugin-3" type="string" value="separator"><property name="expand" type="bool" value="true"/><property name="style" type="uint" value="0"/></property>
    <property name="plugin-4" type="string" value="launcher"><property name="items" type="array"><value type="string" value="keyboard.desktop"/></property></property>
    <property name="plugin-5" type="string" value="systray"/>
    <property name="plugin-6" type="string" value="clock"/>
  </property>
</channel>
X
mkdir -p $H/.config/xfce4/panel/launcher-4
cat > $H/.config/xfce4/panel/launcher-4/keyboard.desktop <<'X'
[Desktop Entry]
Type=Application
Name=Keyboard
Comment=Show or hide the on-screen keyboard
Exec=/usr/local/bin/keyboard
Icon=input-keyboard
X
cat > $R/usr/local/bin/tablet-desktop <<'X'
#!/bin/sh
# runs as jake inside Debian: X server in a window of the tablet's screen program, then Xfce
export HOME=/home/jake USER=jake LOGNAME=jake SHELL=/bin/bash LANG=C.UTF-8 XDG_RUNTIME_DIR=/run/user/1000 XDG_SESSION_TYPE=x11 PATH=/usr/local/bin:/usr/bin:/bin:/usr/games:/usr/sbin:/sbin
cd; L=$HOME/.tablet-desktop.log; : > $L
export WAYLAND_DISPLAY=$(ls $XDG_RUNTIME_DIR | grep -E '^wayland-[0-9]+$' | head -1)
Xwayland :1 -geometry ${GEOM:-1280x800} -nolisten tcp >> $L 2>&1 & X=$!
for i in 1 2 3 4 5 6 7 8 9 10; do [ -S /tmp/.X11-unix/X1 ] && break; sleep 0.5; done
unset WAYLAND_DISPLAY; export MOZ_USE_XINPUT2=1 DISPLAY=:1 GDK_BACKEND=x11
dbus-run-session -- startxfce4 >> $L 2>&1
kill $X 2>/dev/null
X
chmod +x $R/usr/local/bin/tablet-desktop
. /path/to/gta8-mainline/mainline/distro/debian/build-2-claude.sh
ex chown -R jake:jake /home/jake
rm -rf $R/var/cache/apt/archives/*.deb $R/var/lib/apt/lists/*
ex sh -c 'gtk-update-icon-cache -f /usr/share/icons/Chicago95 >/dev/null 2>&1; Xwayland -version 2>&1 | head -2; ls /usr/share/xfce4/panel/plugins | tr "\n" " "; id jake'
du -sh $R; tar -C $R --numeric-owner --exclude=./dev/* --exclude=./proc/* --exclude=./sys/* --exclude=./run/* -cf - . | gzip -1 > $W/debian.tgz; ls -l $W/debian.tgz; sha256sum $W/debian.tgz; echo CFG_OK
