#!/bin/bash
# Tune Manager for FastECU-R36S (Ports menu entry, next to FastECU.sh).
# Pick the car FastECU uses (or None), look at its tunes / logs / notes, add a note,
# or open a tune in FastECU. Tune Manager itself is FastECU-R36S/app/tunemanager.
#
# After Tune Manager closes, with the menu still stopped:
#   - the menu photo (FastECU-Files/menu-background.jpg) becomes the car's background.jpg
#     (None / a car without a picture: the photo you had before Tune Manager)
#   - the menu entry is renamed "Tune Manager - <car>"
#   - "Open in FastECU": FastECU starts with that tune instead of the menu
# The last Tune Manager screen ("Loading Tune Files") stays up while the menu starts.
# v2 2026-11-23: "Working..." / "Loading Tune Files" / "Starting FastECU" screens in the black gaps
#                 (FastECU-R36S/wait/*.fb), no key echo text after closing, menu sort name kept
# v3 2026-11-23: console keyboard switched off (app/vtkbd) - no button-press text in the gaps
# v4 2026-11-25: Data Transfer inside Tune Manager (FastECU-R36S/fastecu-transfer.sh); a transfer
#                 left on by a power-off / crash is finished (saved back) before and after
# v5 2026-11-25: CPU limit + pointer speed from r36s-settings.sh; "TuneManager.sh settings" = Ports
#                 menu Settings, "TuneManager.sh shutdown" = Ports menu Shut Down (Settings.sh, ShutDown.sh)

HERE="$(cd "$(dirname "$0")" && pwd)"
PKG="$HERE/FastECU-R36S"
APPDIR="$PKG/app"
FILES="$PKG/FastECU-Files"
LOG="$PKG/tunemanager-debug.log"

# Started by the menu: hand off to a separate background service first (like FastECU.sh),
# because stopping the menu would also stop anything it started.
if [ -z "${TM_DETACHED:-}" ]; then
    systemd-run --unit=tunemanager-r36s --collect --setenv=TM_DETACHED=1 \
        /bin/bash "$HERE/$(basename "$0")" "$@" > "$PKG/tunemanager-start.log" 2>&1
    exit 0
fi

[ -f "$LOG" ] && mv -f "$LOG" "$LOG.old"
exec >"$LOG" 2>&1
# "" = Tune Manager, settings = Ports menu "Settings" (Settings.sh), shutdown = "Shut Down" (ShutDown.sh)
MODE="${1:-}"
echo "Tune Manager started $(date)${MODE:+ ($MODE)}"

if [ ! -f "$APPDIR/tunemanager" ]; then
    echo "FastECU-R36S/app/tunemanager not found."
    exit 1
fi

# Same as FastECU.sh: if the card doesn't allow running programs, run from internal storage
LOADER="$APPDIR/lib/ld-linux-aarch64.so.1"
chmod +x "$LOADER" "$APPDIR/tunemanager" "$APPDIR/gamepad_mouse" 2>/dev/null
if ! "$LOADER" --version >/dev/null 2>&1; then
    VERSION="$(cat "$PKG/VERSION.txt" 2>/dev/null || echo unknown)"
    RUNDIR="${HOME:-/root}/.local/share/FastECU-R36S/$VERSION"
    if [ ! -f "$RUNDIR/tunemanager" ]; then
        echo "Card does not allow running programs; copying to $RUNDIR"
        mkdir -p "$RUNDIR" && cp -r "$APPDIR/." "$RUNDIR/" && chmod +x "$RUNDIR/lib/ld-linux-aarch64.so.1"
    fi
    APPDIR="$RUNDIR"
    LOADER="$APPDIR/lib/ld-linux-aarch64.so.1"
fi

run() {   # run a bundled program with the bundled libraries only
    "$LOADER" --library-path "$APPDIR/lib" --argv0 "$(basename "$1")" "$@"
}

# FastECU's settings live here on the R36S (Tune Manager finds fastecu.cfg under it)
export HOME="$PKG/userdata"
TM="$APPDIR/tunemanager"
OPEN=/tmp/tunemanager-open-rom
rm -f "$OPEN"
BEFORE="$(run "$TM" --files "$FILES" --active 2>/dev/null)"
echo "Active before: '${BEFORE}'"

show_screen() {   # $1 = working | tm-loading | fastecu-starting: FastECU-R36S/wait/$1.fb straight onto the screen
    local F="$PKG/wait/$1.fb"
    [ -f "$F" ] && [ "$(cat /sys/class/graphics/fb0/bits_per_pixel 2>/dev/null)" = 32 ] || return 0
    case "$(cat /sys/class/graphics/fb0/virtual_size 2>/dev/null)" in
        640,480|640,960) cat "$F" "$F" > /dev/fb0 2>/dev/null ;;   # both screen buffers
    esac
    return 0
}

# ---------- menu photo + menu name (only while the menu is stopped) ----------
set_menu_picture() {   # $1 = active car ("" = None)
    BG="$FILES/menu-background.jpg"
    KEEP="$FILES/TuneManager/menu-background-none.jpg"
    [ -f "$BG" ] || { echo "No menu-background.jpg on this unit: picture left alone"; return 0; }
    # The photo you had before ever using a car = None's photo
    if [ ! -f "$KEEP" ] && [ -z "$BEFORE" ]; then
        mkdir -p "$FILES/TuneManager" && cp -p "$BG" "$KEEP"
    fi
    SRC="$KEEP"
    [ -n "$1" ] && [ -f "$FILES/TuneManager/$1/background.jpg" ] && SRC="$FILES/TuneManager/$1/background.jpg"
    if [ -f "$SRC" ] && ! cmp -s "$SRC" "$BG"; then
        cp "$SRC" "$BG" && echo "Menu photo: $SRC"
    fi
}

set_menu_name() {      # $1 = active car ("" = None). Names are letters, digits, space . - _
                       # and "Group/Car" for a car in a group -> "Tune Manager - Victor / WRX"
    G="$HERE/gamelist.xml"
    NAME="Tune Manager - $(printf '%s' "${1:-None}" | sed 's#/# / #')"
    [ -f "$G" ] || printf '<?xml version="1.0"?>\n<gameList>\n</gameList>\n' > "$G"
    if grep -q "<path>./TuneManager.sh</path>" "$G"; then
        # rename inside the <game> block that has our path
        awk -v name="$NAME" '
            /<game[ >]/ { inblk = 1; buf = ""; }
            inblk { buf = buf $0 "\n";
                    if (/<\/game>/) {
                        if (buf ~ /<path>\.\/TuneManager\.sh<\/path>/) {
                            gsub(/<name>[^<]*<\/name>/, "<name>" name "</name>", buf);
                            # the menu may have added the entry itself (no sort name): right after FastECU
                            if (buf !~ /<sortname>/)
                                sub(/<\/name>/, "</name>\n\t\t<sortname>1t Tune Manager</sortname>", buf);
                        }
                        printf "%s", buf; inblk = 0; }
                    next }
            { print }' "$G" > "$G.tmp" && mv "$G.tmp" "$G"
    else
        B="\t<game>\n\t\t<path>./TuneManager.sh</path>\n\t\t<name>$NAME</name>\n\t\t<sortname>1t Tune Manager</sortname>\n\t\t<desc>Pick the car FastECU uses (its ROMs, logs, definitions, logging setup), read and add notes, open a tune in FastECU. Cars are made on the PC.</desc>\n\t</game>\n"
        awk -v b="$B" '/<\/gameList>/ { printf "%s", b } { print }' "$G" > "$G.tmp" && mv "$G.tmp" "$G"
    fi
    rm -f /storage/.config/emulationstation/gamelist_cache/* 2>/dev/null   # menu reads gamelist.xml again
    echo "Menu name: $NAME"
}

# ---------- free the screen, and give it back when done ----------
systemctl stop sway.service
CON="/dev/$(cat /sys/class/tty/tty0/active 2>/dev/null)"
[ -c "$CON" ] || CON=/dev/tty1
printf '\033c\033[?25l' > "$CON" 2>/dev/null     # clear old text, hide the text cursor
stty -F "$CON" -echo 2>/dev/null                 # don't print key presses
VTKBD() { [ -f "$APPDIR/vtkbd" ] && run "$APPDIR/vtkbd" off "$CON" >/dev/null 2>&1; }
VTKBD                                            # console keyboard off: no button-press text at all
show_screen working
RESTART_MENU=1
LAST_SCREEN=tm-loading
# Closing: the text screen stays clear and quiet (no button-press text while the menu starts
# or the unit powers off), the last picture stays up until the menu draws.
trap 'printf "\033c\033[?25l" > "$CON" 2>/dev/null; stty -F "$CON" -echo 2>/dev/null; VTKBD; show_screen "$LAST_SCREEN"; sync; [ "$RESTART_MENU" = 1 ] && systemctl start essway.service' EXIT
sleep 1

# A transfer left on (power-off, crash): save it back before anything else
TRANSFER="$PKG/fastecu-transfer.sh"
[ -f "$TRANSFER" ] && sh "$TRANSFER" finish
export QT_PLUGIN_PATH="$APPDIR/plugins"
unset QT_QPA_PLATFORM_PLUGIN_PATH LD_LIBRARY_PATH LD_PRELOAD
export QT_QPA_PLATFORM=linuxfb
export QT_FONT_DPI=70
umask 000

GAMEPAD_DEV=$(awk '
    /^H: Handlers=/ && /js[0-9]/ {
        sub(/^H: Handlers=/, "")
        for (i = 1; i <= NF; i++) if ($i ~ /^event[0-9]+$/) { print "/dev/input/" $i; exit }
    }' /proc/bus/input/devices 2>/dev/null)
GAMEPAD_DEV="${GAMEPAD_DEV:-/dev/input/event3}"
[ -e /dev/uinput ] || modprobe uinput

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
run "$APPDIR/gamepad_mouse" --device "$GAMEPAD_DEV" --speed "${POINTER_SPEED:-550}" &
GP=$!
sleep 1
cd "$APPDIR" || exit 1
SHUTDOWN=/tmp/tunemanager-shutdown
rm -f "$SHUTDOWN"
[ -n "$MODE" ] && LAST_SCREEN=working     # Settings / Shut Down cancelled: "Working..." until the menu draws
REPORT="$PKG/r36s-report.sh"              # device report: a history line when it starts / ends
APP="${MODE:-tunemanager}"
[ -f "$REPORT" ] && sh "$REPORT" start "$APP"
case "$MODE" in
    settings) run "$TM" --r36s --files "$FILES" --settings "$PKG/r36s-settings.sh" & ;;
    shutdown) run "$TM" --r36s --shutdown "$SHUTDOWN" & ;;
    *)        run "$TM" --r36s --files "$FILES" --open-file "$OPEN" --transfer-script "$TRANSFER" & ;;
esac
T=$!
# Tune Manager closed (Use / Open in FastECU / Quit), or SELECT + START held = emergency exit
wait -n $GP $T
CODE=$?
# still running = SELECT + START ended gamepad_mouse first; else Tune Manager's own exit code
[ -f "$REPORT" ] && sh "$REPORT" end "$APP" "$(kill -0 $T 2>/dev/null && echo running || echo ended)" "$CODE"
kill $GP $T 2>/dev/null
sleep 1
kill -9 $T 2>/dev/null
wait 2>/dev/null
# Tune Manager stopped in the middle of a transfer (SELECT + START): turn it off, save it back
[ -f "$TRANSFER" ] && sh "$TRANSFER" finish
 
if [ -z "$MODE" ]; then
    AFTER="$(run "$TM" --files "$FILES" --active 2>/dev/null)"
    echo "Active after: '${AFTER}'"
    [ "$AFTER" != "$BEFORE" ] && [ -f "$REPORT" ] && sh "$REPORT" event car "${BEFORE:-None} -> ${AFTER:-None}"
    set_menu_picture "$AFTER"
    set_menu_name "$AFTER"
fi
sync
 
# Shut Down answered yes: the transfer is already finished (above); note it, then power off
# without restarting the menu. "Shutting down..." stays on the screen.
if [ "$MODE" = shutdown ] && [ -s "$SHUTDOWN" ]; then
    rm -f "$SHUTDOWN"
    echo "Shut Down: powering off $(date)"
    [ -f "$PKG/r36s-report.sh" ] && sh "$PKG/r36s-report.sh" event shutdown "Shut Down menu entry"
    sync
    RESTART_MENU=0
    LAST_SCREEN=shutting-down
    # 2 s after this script ends (systemd stops a plain background job together with this script)
    systemd-run --on-active=2 --unit=fastecu-poweroff /usr/bin/systemctl poweroff || systemctl poweroff
    exit 0
fi

if [ -s "$OPEN" ]; then
    ROM="$(cat "$OPEN")"
    rm -f "$OPEN"
    echo "Open in FastECU: $ROM"
    RESTART_MENU=0                 # FastECU.sh brings the menu back when FastECU closes
    LAST_SCREEN=fastecu-starting
    env -u FASTECU_DETACHED /bin/bash "$HERE/FastECU.sh" "$ROM"
fi
echo "Done $(date)"
exit 0
