#!/bin/bash
# Voryn launcher (the FlexCtl program) for FastECU-R36S.
# Lives in the Arch R ports folder, next to FastECU.sh and the FastECU-R36S
# folder, and shows up in the Ports menu as "Voryn".
#
# Voryn talks to the Nano flex fuel / boost / sensor controller. It uses the
# Qt libraries and gamepad_mouse that FastECU-R36S already bundles in
# FastECU-R36S/app, so nothing has to be installed and no internet is needed.
#
# Its files (flexctl_setup.txt, arduino_channels.txt, backups) go in
# FastECU-R36S/FastECU-Files, the same folder FastECU reads them from and the
# one the USB transfer switch shows on the PC.

HERE="$(cd "$(dirname "$0")" && pwd)"
PKG="$HERE/FastECU-R36S"
APPDIR="$PKG/app"
LOG="$PKG/voryn-debug.log"

# Hand off to a separate background service so stopping the menu doesn't
# stop this script too (same as FastECU.sh).
if [ -z "${VORYN_DETACHED:-}" ]; then
    systemd-run --unit=voryn-r36s --collect --setenv=VORYN_DETACHED=1 \
        /bin/bash "$HERE/$(basename "$0")" > "$PKG/voryn-start.log" 2>&1
    exit 0
fi

[ -f "$LOG" ] && mv -f "$LOG" "$LOG.old"
exec >"$LOG" 2>&1
echo "Voryn (FastECU-R36S $(cat "$PKG/VERSION.txt" 2>/dev/null)) started $(date)"
echo "Board: $( { tr -d '\0' < /proc/device-tree/model; } 2>/dev/null)"
echo "Kernel: $(uname -r)"

if [ ! -f "$APPDIR/flexctl" ]; then
    echo "No flexctl program in $APPDIR. Copy it there (see the install guide)."
    exit 1
fi

# If the card doesn't allow running programs, run from internal storage.
# FastECU.sh may already have copied app/ there before flexctl was added,
# so copy flexctl in when it is missing or older.
LOADER="$APPDIR/lib/ld-linux-aarch64.so.1"
chmod +x "$LOADER" "$APPDIR/flexctl" "$APPDIR/gamepad_mouse" 2>/dev/null
if ! "$LOADER" --version >/dev/null 2>&1; then
    VERSION="$(cat "$PKG/VERSION.txt" 2>/dev/null || echo unknown)"
    RUNDIR="${HOME:-/root}/.local/share/FastECU-R36S/$VERSION"
    if [ ! -f "$RUNDIR/gamepad_mouse" ]; then
        echo "Card does not allow running programs; copying to $RUNDIR"
        rm -rf "${HOME:-/root}/.local/share/FastECU-R36S"
        mkdir -p "$RUNDIR" && cp -r "$APPDIR/." "$RUNDIR/"
    fi
    if [ ! -f "$RUNDIR/flexctl" ] || [ "$APPDIR/flexctl" -nt "$RUNDIR/flexctl" ]; then
        cp -f "$APPDIR/flexctl" "$RUNDIR/flexctl"
    fi
    chmod +x "$RUNDIR/lib/ld-linux-aarch64.so.1" "$RUNDIR/flexctl" "$RUNDIR/gamepad_mouse"
    APPDIR="$RUNDIR"
    LOADER="$APPDIR/lib/ld-linux-aarch64.so.1"
fi

# ---------- free the screen, and give it back when done ----------
systemctl stop sway.service
trap 'echo "Restoring menu $(date)"; stty -F "$CON" sane 2>/dev/null; printf "\033c" > "$CON" 2>/dev/null; sync; systemctl start essway.service' EXIT
sleep 1

# R36S: keep button presses off the text screen underneath (no "gibberish" between screens)
CON="/dev/$(cat /sys/class/tty/tty0/active 2>/dev/null)"
[ -c "$CON" ] || CON=/dev/tty1
printf '\033c\033[?25l' > "$CON" 2>/dev/null    # clear old text, hide the text cursor
stty -F "$CON" -echo 2>/dev/null                 # don't print key presses
echo "Console: $CON (key echo off)"

# ---------- files ----------
FILES="$PKG/FastECU-Files"
mkdir -p "$FILES"

export QT_PLUGIN_PATH="$APPDIR/plugins"
unset QT_QPA_PLATFORM_PLUGIN_PATH LD_LIBRARY_PATH LD_PRELOAD
export QT_QPA_PLATFORM=linuxfb
export QT_FONT_DPI=70
umask 000

run() {
    "$LOADER" --library-path "$APPDIR/lib" --argv0 "$(basename "$1")" "$@"
}

# ---------- find the gamepad ----------
GAMEPAD_DEV=$(awk '
    /^H: Handlers=/ && /js[0-9]/ {
        sub(/^H: Handlers=/, "")
        for (i = 1; i <= NF; i++) if ($i ~ /^event[0-9]+$/) { print "/dev/input/" $i; exit }
    }' /proc/bus/input/devices 2>/dev/null)
GAMEPAD_DEV="${GAMEPAD_DEV:-/dev/input/event3}"
echo "Gamepad: $GAMEPAD_DEV"
[ -e /dev/uinput ] || modprobe uinput

# ---------- USB check (for bug reports) ----------
echo "=== USB check"
echo "- USB gadget mode: $(/usr/bin/usbgadget 2>/dev/null)"
echo "- serial ports:"; ls -l /dev/ttyUSB* /dev/ttyACM* 2>&1
echo "- USB devices (vendor:product name):"
for d in /sys/bus/usb/devices/*; do
    [ -f "$d/idVendor" ] && echo "  $(cat "$d/idVendor"):$(cat "$d/idProduct") $(cat "$d/manufacturer" 2>/dev/null) $(cat "$d/product" 2>/dev/null)"
done
echo "=== end USB check"
echo "Running from: $APPDIR"
echo "Files: $FILES"
echo "----"

# Freeze watcher (debug tool): records to /storage/freeze-watch every second.
[ -f /storage/freeze-watch/fw.sh ] && ! systemctl is-active -q freeze-watch && \
    systemd-run --unit=freeze-watch --collect -p Nice=-5 /bin/bash /storage/freeze-watch/fw.sh >/dev/null 2>&1

# CPU limit + pointer speed: Settings screen values (FastECU-R36S/r36s-settings.sh).
# Default: CPU held at 1008 MHz (lockup fix 2026-11-20), pointer 550. No helper: the old fixed lock.
SETTINGS="$PKG/r36s-settings.sh"
if [ -f "$SETTINGS" ]; then
    sh "$SETTINGS" cpu
    POINTER_SPEED="$(sh "$SETTINGS" get pointer_speed)"
    # Theme (Settings screen): dark = qt5ct with dark colours (bundled in app/); light = Qt's normal look
    unset QT_QPA_PLATFORMTHEME
    QT_THEME="$(sh "$SETTINGS" qt-theme "$APPDIR")"
    [ -n "$QT_THEME" ] && export QT_QPA_PLATFORMTHEME="$QT_THEME"
else
    for p in /sys/devices/system/cpu/cpufreq/policy*; do echo 1008000 > $p/scaling_max_freq; echo 1008000 > $p/scaling_min_freq; done
fi

# ---------- run ----------
run "$APPDIR/gamepad_mouse" --device "$GAMEPAD_DEV" --speed "${POINTER_SPEED:-550}" &
GP=$!
sleep 1

cd "$APPDIR" || exit 1
REPORT="$PKG/r36s-report.sh"     # device report: a history line when it starts / ends
[ -f "$REPORT" ] && sh "$REPORT" start voryn
run "$APPDIR/flexctl" --files "$FILES" &
FC=$!

# Stop when either ends: Voryn closed, or SELECT + START held (emergency exit)
wait -n $GP $FC
CODE=$?
# still running = SELECT + START ended gamepad_mouse first; else Voryn's own exit code
[ -f "$REPORT" ] && sh "$REPORT" end voryn "$(kill -0 $FC 2>/dev/null && echo running || echo ended)" "$CODE"

kill $GP $FC 2>/dev/null
sleep 2
kill -9 $FC 2>/dev/null
wait 2>/dev/null

echo "----"
echo "Stopped with code $CODE at $(date)"
exit $CODE
