#!/bin/bash
# RAM Hole Finder for FastECU-R36S (Ports menu entry, next to FastECU.sh and TuneManager.sh).
# Free-RAM test for Subaru SH7058 ECUs: runs the setup zip Victor sends
# (FastECU-Files/ramtest/RAMTEST_*.zip) and saves FastECU-Files/ramtest/results/RAMRESULT_*.zip.
# The program is FastECU-R36S/app/ramholetool (C++ / Qt 5, uses the Qt libraries in app/lib).
# v1 2026-12-06
# v2 2026-12-06: Receive setup zip / Send results zip inside (Tune Manager's fastecu-transfer.sh);
#                 a transfer left on by a power-off / SELECT + START is finished before and after
# Practice (no car): put an empty file named "practice" in FastECU-Files/ramtest; delete it for the car.

HERE="$(cd "$(dirname "$0")" && pwd)"
PKG="$HERE/FastECU-R36S"
APPDIR="$PKG/app"
FILES="$PKG/FastECU-Files"
LOG="$PKG/ramholetool-debug.log"

# Started by the menu: hand off to a separate background service first (like FastECU.sh),
# because stopping the menu would also stop anything it started.
if [ -z "${RH_DETACHED:-}" ]; then
    systemd-run --unit=ramholetool-r36s --collect --setenv=RH_DETACHED=1 \
        /bin/bash "$HERE/$(basename "$0")" > "$PKG/ramholetool-start.log" 2>&1
    exit 0
fi

[ -f "$LOG" ] && mv -f "$LOG" "$LOG.old"
exec >"$LOG" 2>&1
echo "RAM Hole Finder started $(date)"

if [ ! -f "$APPDIR/ramholetool" ]; then
    echo "FastECU-R36S/app/ramholetool not found."
    exit 1
fi

# Same as FastECU.sh: if the card doesn't allow running programs, run from internal storage
LOADER="$APPDIR/lib/ld-linux-aarch64.so.1"
chmod +x "$LOADER" "$APPDIR/ramholetool" "$APPDIR/gamepad_mouse" 2>/dev/null
if ! "$LOADER" --version >/dev/null 2>&1; then
    VERSION="$(cat "$PKG/VERSION.txt" 2>/dev/null || echo unknown)"
    RUNDIR="${HOME:-/root}/.local/share/FastECU-R36S/$VERSION"
    if [ ! -f "$RUNDIR/ramholetool" ] || [ "$APPDIR/ramholetool" -nt "$RUNDIR/ramholetool" ]; then
        echo "Card does not allow running programs; copying to $RUNDIR"
        mkdir -p "$RUNDIR" && cp -r "$APPDIR/." "$RUNDIR/" && chmod +x "$RUNDIR/lib/ld-linux-aarch64.so.1"
    fi
    APPDIR="$RUNDIR"
    LOADER="$APPDIR/lib/ld-linux-aarch64.so.1"
fi

run() {   # run a bundled program with the bundled libraries only
    "$LOADER" --library-path "$APPDIR/lib" --argv0 "$(basename "$1")" "$@"
}

show_screen() {   # $1 = working: FastECU-R36S/wait/$1.fb straight onto the screen (if there)
    local F="$PKG/wait/$1.fb"
    [ -f "$F" ] && [ "$(cat /sys/class/graphics/fb0/bits_per_pixel 2>/dev/null)" = 32 ] || return 0
    case "$(cat /sys/class/graphics/fb0/virtual_size 2>/dev/null)" in
        640,480|640,960) cat "$F" "$F" > /dev/fb0 2>/dev/null ;;
    esac
    return 0
}

# ---------- free the screen, and give it back when done ----------
systemctl stop sway.service
CON="/dev/$(cat /sys/class/tty/tty0/active 2>/dev/null)"
[ -c "$CON" ] || CON=/dev/tty1
printf '\033c\033[?25l' > "$CON" 2>/dev/null     # clear old text, hide the text cursor
stty -F "$CON" -echo 2>/dev/null                 # don't print key presses
VTKBD() { [ -f "$APPDIR/vtkbd" ] && run "$APPDIR/vtkbd" off "$CON" >/dev/null 2>&1; }
VTKBD                                            # console keyboard off: no button-press text
show_screen working
trap 'printf "\033c\033[?25l" > "$CON" 2>/dev/null; stty -F "$CON" -echo 2>/dev/null; VTKBD; show_screen working; sync; systemctl start essway.service' EXIT
sleep 1

# A USB transfer left on (power-off, crash): save it back, port back to the OBD cable (Tactrix)
TRANSFER="$PKG/fastecu-transfer.sh"
[ -f "$TRANSFER" ] && sh "$TRANSFER" finish
XFER=""
[ -f "$TRANSFER" ] && XFER="--transfer-script $TRANSFER"

export QT_PLUGIN_PATH="$APPDIR/plugins"
unset QT_QPA_PLATFORM_PLUGIN_PATH LD_LIBRARY_PATH LD_PRELOAD
export QT_QPA_PLATFORM=linuxfb
export QT_FONT_DPI=70
umask 000

# CPU limit + pointer speed + theme: Settings screen values (FastECU-R36S/r36s-settings.sh), same
# block as FastECU.sh. Default: CPU held at 1008 MHz (lockup fix 2026-11-20). No helper: the old fixed lock.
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
GAMEPAD_DEV=$(awk '
    /^H: Handlers=/ && /js[0-9]/ {
        sub(/^H: Handlers=/, "")
        for (i = 1; i <= NF; i++) if ($i ~ /^event[0-9]+$/) { print "/dev/input/" $i; exit }
    }' /proc/bus/input/devices 2>/dev/null)
GAMEPAD_DEV="${GAMEPAD_DEV:-/dev/input/event3}"
[ -e /dev/uinput ] || modprobe uinput

# USB serial for the Tactrix (cdc_acm): normally already loaded
[ -e /sys/module/cdc_acm ] || modprobe cdc_acm 2>/dev/null
echo "Serial ports: $(ls /dev/ttyACM* 2>/dev/null | tr '\n' ' ')"

run "$APPDIR/gamepad_mouse" --device "$GAMEPAD_DEV" --speed "${POINTER_SPEED:-550}" &
GP=$!
sleep 1
cd "$APPDIR" || exit 1
# Practice mode (simulated ECU, no car): an empty file FastECU-Files/ramtest/practice turns it on
SIM=""
[ -f "$FILES/ramtest/practice" ] && SIM="--sim" && echo "Practice mode (simulated ECU)"
run "$APPDIR/ramholetool" --r36s --files "$FILES" --port auto $SIM $XFER &
T=$!
# RAM Hole Finder closed (Quit), or SELECT + START held = emergency exit
wait -n $GP $T
kill $GP $T 2>/dev/null
sleep 2
kill -9 $T 2>/dev/null
wait 2>/dev/null
# stopped in the middle of a transfer (SELECT + START): turn it off, save it back
[ -f "$TRANSFER" ] && sh "$TRANSFER" finish
sync
echo "Done $(date)"
exit 0
