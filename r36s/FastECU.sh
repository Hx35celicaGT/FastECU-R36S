#!/bin/bash
# FastECU-R36S launcher. Lives in the Arch R ports folder, next to the
# FastECU-R36S folder, and shows up in the Ports menu.
#
# Everything FastECU needs is inside FastECU-R36S/app (its own copy of Qt and
# the other libraries), so nothing has to be installed and no internet is needed.
#
# It stops the Arch R menu to free the screen, runs FastECU with the gamepad
# working as mouse + keyboard, then brings the menu back.

HERE="$(cd "$(dirname "$0")" && pwd)"
PKG="$HERE/FastECU-R36S"
APPDIR="$PKG/app"
LOG="$PKG/fastecu-debug.log"

# The menu (sway + EmulationStation) starts this script. Stopping sway would
# also stop anything the menu started, so hand off to a separate background
# service first (the same way the original FastECU menu entry does), and let
# the menu's copy end right away.
if [ -z "${FASTECU_DETACHED:-}" ]; then
    systemd-run --unit=fastecu-r36s --collect --setenv=FASTECU_DETACHED=1 \
          /bin/bash "$HERE/$(basename "$0")" "$@" > "$PKG/fastecu-start.log" 2>&1
    exit 0
fi

# Keep the last two runs' output for bug reports
[ -f "$LOG" ] && mv -f "$LOG" "$LOG.old"
exec >"$LOG" 2>&1
echo "FastECU-R36S $(cat "$PKG/VERSION.txt" 2>/dev/null) started $(date)"
echo "Board: $( { tr -d '\0' < /proc/device-tree/model; } 2>/dev/null)"
echo "Kernel: $(uname -r)"

if [ ! -f "$APPDIR/FastECU" ]; then
    echo "FastECU-R36S folder not found next to this script ($PKG)."
    exit 1
fi

# The card's ROMS partition may not allow running programs from it.
# If it doesn't, copy the program once to internal storage and run it from there.
LOADER="$APPDIR/lib/ld-linux-aarch64.so.1"
chmod +x "$LOADER" "$APPDIR/FastECU" "$APPDIR/gamepad_mouse" 2>/dev/null
if ! "$LOADER" --version >/dev/null 2>&1; then
    VERSION="$(cat "$PKG/VERSION.txt" 2>/dev/null || echo unknown)"
    RUNDIR="${HOME:-/root}/.local/share/FastECU-R36S/$VERSION"
    if [ ! -f "$RUNDIR/FastECU" ]; then
        echo "Card does not allow running programs; copying to $RUNDIR"
        rm -rf "${HOME:-/root}/.local/share/FastECU-R36S"
        mkdir -p "$RUNDIR" && cp -r "$APPDIR/." "$RUNDIR/" && chmod +x "$RUNDIR/lib/ld-linux-aarch64.so.1"
    fi
    APPDIR="$RUNDIR"
    LOADER="$APPDIR/lib/ld-linux-aarch64.so.1"
fi

# ---------- free the screen, and give it back when done ----------
# Arch R draws its menu with sway. FastECU draws straight to the screen, so
# sway has to stop first. The trap brings the menu back however FastECU ends.
show_screen() {   # $1 = working | tm-loading | fastecu-starting: FastECU-R36S/wait/$1.fb straight onto the screen
    local F="$PKG/wait/$1.fb"
    [ -f "$F" ] && [ "$(cat /sys/class/graphics/fb0/bits_per_pixel 2>/dev/null)" = 32 ] || return 0
    case "$(cat /sys/class/graphics/fb0/virtual_size 2>/dev/null)" in
        640,480|640,960) cat "$F" "$F" > /dev/fb0 2>/dev/null ;;   # both screen buffers
    esac
    return 0
}
# Closing: text screen cleared and kept quiet (no button-press text while the menu starts or the
# unit powers off), "Working..." stays up until the menu draws.
trap 'echo "Restoring menu $(date)"; printf "\033c\033[?25l" > "$CON" 2>/dev/null; stty -F "$CON" -echo 2>/dev/null; "$LOADER" --library-path "$APPDIR/lib" "$APPDIR/vtkbd" off "$CON" >/dev/null 2>&1; show_screen working; sync; systemctl start essway.service' EXIT
systemctl stop sway.service
sleep 1
 
# R36S: keep button presses off the text screen underneath (no "gibberish" between screens)
CON="/dev/$(cat /sys/class/tty/tty0/active 2>/dev/null)"
[ -c "$CON" ] || CON=/dev/tty1
printf '\033c\033[?25l' > "$CON" 2>/dev/null    # clear old text, hide the text cursor
stty -F "$CON" -echo 2>/dev/null                 # don't print key presses
"$LOADER" --library-path "$APPDIR/lib" "$APPDIR/vtkbd" off "$CON" >/dev/null 2>&1   # console keyboard off: no button-press text at all
# Something on the screen while FastECU loads (instead of black)
if [ -n "$1" ]; then show_screen fastecu-starting; else show_screen working; fi

# A USB transfer left on (power-off, crash in Tune Manager's Data Transfer): save it back and
# give the port back to the OBD cable before FastECU starts
[ -f "$PKG/fastecu-transfer.sh" ] && sh "$PKG/fastecu-transfer.sh" finish
# ---------- settings ----------
# Settings, ECU definitions and datalogs stay on the card, next to the program,
# so testers can reach them from a PC.
export HOME="$PKG/userdata"
export FASTECU_FILES="$PKG/FastECU-Files"
mkdir -p "$HOME/.config" "$FASTECU_FILES"   # FastECU only creates one folder level itself
mkdir -p "$FASTECU_FILES/datalogs" "$FASTECU_FILES/roms" \
         "$FASTECU_FILES/definitions/ECUFlash" "$FASTECU_FILES/definitions/Romraider"

# First start: point FastECU's ROM, definition and datalog folders at
# FastECU-Files (FastECU's own defaults are relative paths inside app/).
# Only done when there is no settings file yet, so user changes are kept.
FASTECU_VERSION="$(cat "$APPDIR/fastecu-version.txt" 2>/dev/null)"
CFG_DIR="$HOME/.config/FastECU/$FASTECU_VERSION/config"
if [ -n "$FASTECU_VERSION" ] && [ -f "$APPDIR/fastecu.cfg.template" ] && [ ! -f "$CFG_DIR/fastecu.cfg" ]; then
    mkdir -p "$CFG_DIR"
    sed "s#@FILES@#$FASTECU_FILES#g" "$APPDIR/fastecu.cfg.template" > "$CFG_DIR/fastecu.cfg"
    echo "First start: settings point at $FASTECU_FILES"
fi

# Use only the bundled Qt and libraries, not anything installed on the system
export QT_PLUGIN_PATH="$APPDIR/plugins"
unset QT_QPA_PLATFORM_PLUGIN_PATH LD_LIBRARY_PATH LD_PRELOAD

# Display: draw straight to the screen (no graphics drivers needed)
export QT_QPA_PLATFORM=linuxfb
export QT_FONT_DPI=70
umask 000

run() {   # run a bundled program with the bundled libraries only
    "$LOADER" --library-path "$APPDIR/lib" --argv0 "$(basename "$1")" "$@"
}


# Tune Manager: logging setup (log_setup.txt, log_setups/, CSV tables) from the active car's
# folder, or FastECU-Files for None. Also switches back to None if that car's folder is gone.
if [ -f "$APPDIR/tunemanager" ]; then
    TM_DIR="$(run "$APPDIR/tunemanager" --files "$FASTECU_FILES" --files-dir)"
    [ -d "$TM_DIR" ] && export FASTECU_FILES="$TM_DIR"
    echo "Tune Manager: FASTECU_FILES=$FASTECU_FILES"
fi

# ---------- find the gamepad ----------
# The built-in gamepad is the input device with a joystick handler (jsN).
# Its event number can differ between boards, so look it up instead of
# assuming event3.
GAMEPAD_DEV=$(awk '
    /^H: Handlers=/ && /js[0-9]/ {
        sub(/^H: Handlers=/, "")
        for (i = 1; i <= NF; i++) if ($i ~ /^event[0-9]+$/) { print "/dev/input/" $i; exit }
    }' /proc/bus/input/devices 2>/dev/null)
GAMEPAD_DEV="${GAMEPAD_DEV:-/dev/input/event3}"
echo "Gamepad: $GAMEPAD_DEV"

# gamepad_mouse needs the uinput driver to make the virtual mouse/keyboard
[ -e /dev/uinput ] || modprobe uinput

# ---------- USB check (for bug reports) ----------
# Which cables the R36S sees and which serial drivers this Arch R has.
echo "=== USB check"
echo "- serial ports:"; ls -l /dev/ttyUSB* /dev/ttyACM* 2>&1
echo "- USB devices (vendor:product name):"
for d in /sys/bus/usb/devices/*; do
    [ -f "$d/idVendor" ] && echo "  $(cat "$d/idVendor"):$(cat "$d/idProduct") $(cat "$d/manufacturer" 2>/dev/null) $(cat "$d/product" 2>/dev/null)"
done
echo "- kernel messages:"; dmesg 2>/dev/null | grep -i -E 'usb|ch34|ttyUSB|ttyACM|cdc|ftdi|cp210' | tail -25
echo "- serial drivers available:"
ls "/lib/modules/$(uname -r)/kernel/drivers/usb/serial/" 2>&1
zcat /proc/config.gz 2>/dev/null | grep -E 'USB_SERIAL_CH341|USB_SERIAL_FTDI|USB_SERIAL_CP210|USB_ACM'
echo "=== end USB check"

echo "Running from: $APPDIR"
echo "----"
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
# Gamepad -> mouse/keyboard (hands off the sticks for the first second)
run "$APPDIR/gamepad_mouse" --device "$GAMEPAD_DEV" --speed "${POINTER_SPEED:-550}" &
GP=$!
sleep 1

cd "$APPDIR" || exit 1
REPORT="$PKG/r36s-report.sh"     # device report: a history line when it starts / ends
[ -f "$REPORT" ] && sh "$REPORT" start fastecu "${1:+open $(basename "$1")}"
run "$APPDIR/FastECU" "$@" &     # "$@" = a ROM to open (Tune Manager > Open in FastECU)
FE=$!

# Stop when either one ends:
#  - FastECU closed normally (File -> Quit), or
#  - SELECT + START held (quits gamepad_mouse) = emergency exit
wait -n $GP $FE
CODE=$?
# still running = SELECT + START ended gamepad_mouse first; else FastECU's own exit code
[ -f "$REPORT" ] && sh "$REPORT" end fastecu "$(kill -0 $FE 2>/dev/null && echo running || echo ended)" "$CODE"

kill $GP $FE 2>/dev/null
sleep 2
kill -9 $FE 2>/dev/null
wait 2>/dev/null

echo "----"
echo "Stopped with code $CODE at $(date)"
exit $CODE
