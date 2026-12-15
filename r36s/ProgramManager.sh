#!/bin/bash
# Program Manager for FastECU-R36S (Ports menu entry, next to FastECU.sh).
# Install, update or remove the tuning programs from the Programs zip on a USB stick.
# The program is FastECU-R36S/app/progman: one static program (no Qt, no bundled libraries),
# so an update of the other programs can't break it.
# Log: FastECU-R36S/programmanager-debug.log
# v1 2026-12-15

HERE="$(cd "$(dirname "$0")" && pwd)"
PKG="$HERE/FastECU-R36S"
LOG="$PKG/programmanager-debug.log"

# Started by the menu: hand off to a separate background service first (like TuneManager.sh),
# because stopping the menu would also stop anything it started.
if [ -z "${PM_DETACHED:-}" ]; then
    systemd-run --unit=programmanager-r36s --collect --setenv=PM_DETACHED=1 \
        /bin/bash "$HERE/$(basename "$0")" > "$PKG/programmanager-start.log" 2>&1
    exit 0
fi

[ -f "$LOG" ] && mv -f "$LOG" "$LOG.old"
exec >>"$LOG" 2>&1
echo "Program Manager started $(date)"

# Free the screen: stop the menu, start it again at the end (same as TuneManager.sh)
CON="/dev/$(cat /sys/class/tty/tty0/active 2>/dev/null)"
[ -c "$CON" ] || CON=/dev/tty1
trap 'printf "\nStarting the menu...\n" > "$CON" 2>/dev/null; stty -F "$CON" -echo 2>/dev/null; sync; systemctl start essway.service' EXIT
systemctl stop sway.service
sleep 1
stty -F "$CON" -echo 2>/dev/null                 # don't print key presses
printf '\033c\033[?25l' > "$CON" 2>/dev/null      # clear, hide the text cursor

msg() { echo "$*"; printf '%s\n' "$*" > "$CON" 2>/dev/null; }
# CPU limit (lockup fix 2026-11-20: every launcher sets it): the Settings value, else 1008 MHz
SETTINGS="$PKG/r36s-settings.sh"
if [ -f "$SETTINGS" ]; then
    sh "$SETTINGS" cpu
else
    for p in /sys/devices/system/cpu/cpufreq/policy*; do echo 1008000 > $p/scaling_max_freq; echo 1008000 > $p/scaling_min_freq; done
fi

# CPU limit (lockup fix 2026-11-20: every launcher sets it): the Settings value, else 1008 MHz
SETTINGS="$PKG/r36s-settings.sh"
if [ -f "$SETTINGS" ]; then
    sh "$SETTINGS" cpu
else
    for p in /sys/devices/system/cpu/cpufreq/policy*; do echo 1008000 > $p/scaling_max_freq; echo 1008000 > $p/scaling_min_freq; done
fi

# A USB transfer that is on uses the USB port: no stick then
MODE="$(usbgadget 2>/dev/null | head -1)"
if [ -n "$MODE" ] && [ "$MODE" != "disabled" ]; then
    msg "PROGRAM MANAGER"
    msg ""
    msg "A USB transfer is ON. Turn it OFF in Tune Manager,"
    msg "then start Program Manager again."
    sleep 8
    exit 0
fi

PM="$PKG/app/progman"
if [ ! -f "$PM" ]; then
    msg "FastECU-R36S/app/progman not found."
    sleep 8
    exit 1
fi
chmod +x "$PM" 2>/dev/null
# A card that doesn't allow running programs: run a copy from /tmp
if ! "$PM" --version >/dev/null 2>&1; then
    cp "$PM" /tmp/progman && chmod +x /tmp/progman && PM=/tmp/progman
    echo "running a copy: $PM"
fi

"$PM" --ports "$HERE" --tty "$CON" --log "$LOG"
echo "progman ended with $? at $(date)"
rm -f /tmp/progman
exit 0
