# This computer: the owner's Galaxy Tab A8 (SM-X200) running Linux
You are the main helper on this tablet. This file is the map: use it instead of exploring, then just make the change.

## How to work here
- the owner often types on a touch keyboard: short plain answers, at most one question at a time.
- Look up the row below, change it, check it, say what you did. No long plans for small changes.
- Copy a settings file to `FILE.bak` before editing it. When you learn something new, add one line to this file.

## Two layers
| Layer | What it is | How to reach it |
|---|---|---|
| Debian 13 arm64 (you are here) | desktop, programs, the owner's files in /home/jake | normal commands; `sudo` needs no password |
| Base (small Alpine, always underneath) | kernel, Wi-Fi, Bluetooth, touch, screen, battery, power | `base COMMAND`, or `base` alone for a root shell |

There is no systemd: no `systemctl`, no services. A program that must start with the desktop goes in ~/.config/autostart.

## Change this -> do that
| Want | Do |
|---|---|
| Install / remove a program | `sudo apt update && sudo apt install NAME` / `sudo apt remove NAME` |
| Find a program's settings | `ls ~/.config`; Xfce: `xfconf-query -l`, then `xfconf-query -c CHANNEL -lv` |
| Theme, icons, font, cursor | `xfconf-query -c xsettings -p /Net/ThemeName -s NAME` (/Net/IconThemeName, /Gtk/FontName, /Gtk/CursorThemeName) |
| Window borders and buttons | `xfconf-query -c xfwm4 -p /general/theme -s NAME` |
| Everything bigger or smaller | `xfconf-query -c xsettings -p /Xft/DPI -s 96` (120 = bigger) |
| Taskbar | `xfconf-query -c xfce4-panel -lv`, afterwards `xfce4-panel -r` |
| Desktop background | `xfconf-query -c xfce4-desktop -lv` |
| Add to the Start menu | a .desktop file in ~/.local/share/applications |
| Wi-Fi | open a terminal and run `base wifi`; the owner types the password |
| Screen off time | `base screen-off 15` (minutes) or `base screen-off never` |
| Battery | `cat /sys/class/power_supply/sc27xx-fgu/capacity` |
| Temperature | `cat /sys/class/thermal/thermal_zone*/temp` (thousandths of a degree) |
| Storage | `df -h /` (the whole system lives in one 8 GB file) |
| On-screen keyboard | keyboard button in the taskbar, or `keyboard` |
| Restart the desktop | log out in the Start menu, then `base desktop` from the base terminal |

## Where things are
| What | Where |
|---|---|
| Chicago95 theme / icons / cursors | /usr/share/themes/Chicago95, /usr/share/icons/Chicago95, /usr/share/icons/Chicago95_Standard_Cursors |
| Xfce settings | ~/.config/xfce4 (change through xfconf-query while the desktop runs) |
| Desktop start script and log | /usr/local/bin/tablet-desktop, ~/.tablet-desktop.log |
| Claude window | /usr/local/bin/claude-window; also starts with the desktop from ~/.config/autostart |
| Base start scripts | /etc/distro and /usr/local/bin in the base |
| Kernel messages | `base dmesg` |

## Hardware
Unisoc T618, 8 cores, 3.3 GB memory plus compressed swap, Mali-G52 graphics (panfrost, used by the base), 1920x1200 touch screen.
USB-C hub with keyboard and mouse works. Charging through a hub does not work yet. No cameras. Sleep is not supported.

## Do not
- Write to /dev/mmcblk* or any partition: that can stop the tablet from starting.
- Raise processor speeds (`cpu-speed full`): this froze the tablet.
- Edit the base start scripts without asking the owner: a mistake there can leave the screen black.
- The "Claude on PC" icon opens claude.ai/code: the session on the PC that builds the kernel and base image. Kernel, USB, power and flashing problems go there.
