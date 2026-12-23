# Claude Code: official linux-arm64 build, checksum checked, same layout as the official installer
B=https://downloads.claude.ai/claude-code-releases; V=$(curl -fsSL $B/latest); echo "claude $V"
SUM=$(curl -fsSL $B/$V/manifest.json | python3 -c 'import json,sys; print(json.load(sys.stdin)["platforms"]["linux-arm64"]["checksum"])')
[ -f $W/claude-$V ] || curl -fsSL --retry 3 -o $W/claude-$V $B/$V/linux-arm64/claude
echo "$SUM  $W/claude-$V" | sha256sum -c -
mkdir -p $H/.local/bin $H/.local/share/claude/versions $H/.config/autostart $H/Desktop
install -m 755 $W/claude-$V $H/.local/share/claude/versions/$V
ln -sfn /home/jake/.local/share/claude/versions/$V $H/.local/bin/claude
grep -q '.local/bin' $H/.bashrc || echo 'export PATH="$HOME/.local/bin:$PATH"' >> $H/.bashrc
cat > $R/usr/local/bin/claude-window <<'X'
#!/bin/sh
exec xfce4-terminal --title="Claude Code" --icon=utilities-terminal --geometry=100x30 --hold --working-directory="$HOME" --command=/usr/local/bin/claude-start
X
chmod +x $R/usr/local/bin/claude-window
sed "s/\r$//" /path/to/gta8-mainline/mainline/distro/debian/claude-start > $R/usr/local/bin/claude-start; chmod +x $R/usr/local/bin/claude-start
ln -sfn /usr/share/zoneinfo/America/Chicago $R/etc/localtime; echo America/Chicago > $R/etc/timezone
cat > $R/usr/share/applications/claude-code.desktop <<'X'
[Desktop Entry]
Type=Application
Name=Claude Code
Comment=Ask Claude to do anything on this tablet
Exec=/usr/local/bin/claude-window
Icon=utilities-terminal
Categories=System;Utility;
X
cp $R/usr/share/applications/claude-code.desktop $H/.config/autostart/
cp $R/usr/share/applications/claude-code.desktop $H/Desktop/; chmod +x $H/Desktop/claude-code.desktop
mkdir -p $H/.config/xfce4/panel/launcher-7; cp $R/usr/share/applications/claude-code.desktop $H/.config/xfce4/panel/launcher-7/
cp /path/to/gta8-mainline/mainline/distro/debian/TABLET-MAP.md $H/CLAUDE.md; sed 's/\r$//' /path/to/gta8-mainline/mainline/distro/debian/base > $R/usr/local/bin/base; chmod +x $R/usr/local/bin/base
S=/path/to/gta8-mainline/mainline/distro/debian; sed "s/\r$//" $S/keyboard > $R/usr/local/bin/keyboard; chmod +x $R/usr/local/bin/keyboard; sed "s/\r$//" $S/gta8-firefox.js > $R/etc/firefox-esr/gta8-touch.js
sed -i -e 's#<value type="int" value="1"/><value type="int" value="2"/>#<value type="int" value="1"/><value type="int" value="7"/><value type="int" value="2"/>#' \
 -e 's#^    <property name="plugin-2"#    <property name="plugin-7" type="string" value="launcher"><property name="items" type="array"><value type="string" value="claude-code.desktop"/></property><property name="show-label" type="bool" value="true"/></property>\n&#' \
 -e 's#^      <property name="show-button-icon".*#&\n      <property name="favorites" type="array"><value type="string" value="claude-code.desktop"/><value type="string" value="firefox-esr.desktop"/><value type="string" value="thunar.desktop"/><value type="string" value="xfce4-terminal.desktop"/></property>#' $X/xfce4-panel.xml
python3 -c "import xml.dom.minidom,sys; xml.dom.minidom.parse('$X/xfce4-panel.xml')"; grep -c claude-code.desktop $X/xfce4-panel.xml; echo CLAUDE_PART_OK
