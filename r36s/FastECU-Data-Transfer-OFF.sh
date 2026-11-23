#!/bin/sh
# FastECU-R36S: "R36S Data Transfer" (MTP) toggle for the Ports menu.
# The file renames itself to show the current state:
#   FastECU-Data-Transfer-OFF = off (select to turn ON)
#   FastECU-Data-Transfer-ON  = on  (select to turn OFF)
# Then the menu refreshes (about 10-20 seconds) so the new name shows.
#
# When ON, connect a USB-C DATA cable to a PC: it shows the R36S's storage
# (Roms -> ports -> FastECU-R36S ...). Turn it OFF before using the OBD cable.
#
# v3.9 2026-11-23: also turns the Definitions Data Transfer drive off first (one USB port);
#   menu list knows the Definitions entries; adds a missing menu sort name.
# v3.8 2026-11-22: only renames to ON if the port really switched. Arch R's usbgadget
#   stops the transfer by itself when a USB hub / adapter (OBD, Ethernet) is on the port,
#   which left the name at [ON] while it was off. Now it checks after a few seconds and
#   stays [OFF] if it didn't switch (reason written to FastECU-R36S/data-transfer.log).
# v3.7 2026-11-21: clears the menu's gamelist cache so the [ON]/[OFF] names show.
# v3.6 2026-11-21: the menu keeps the [ON]/[OFF] names (gamelist entries put back after it closes).
# v3.5 2026-11-21: menu restart waits for this script to end (no force-kill, keeps its place).
# v3.4 2026-11-21: text stays full size during the menu restart (fullscreen with the focus).
# v3.3 2026-11-21: (no change here; same version as the Tuning script)
# v3.2 2026-11-21: the text screen stays in front until the menu is back.
# v3.1 2026-11-21: "Transferring data..." screen while it works, kept up until the menu is back.
# v2 2026-11-21: works on both Arch R kinds (EmulationStation menu or
# archr-launcher); the menu to refresh is worked out, not written in.
# The USB change and the menu refresh run in their own systemd units,
# so restarting the menu does not kill the MTP server.

export PATH="/usr/sbin:/sbin:/usr/bin:/bin:$PATH"
DIR="$(cd "$(dirname "$0")" && pwd)"

# ---------- menu names + refresh (v3.6, v3.9) ----------
# The menu (EmulationStation) rewrites gamelist.xml when it closes and drops the entry
# for the file name that didn't exist when it started, so after a rename it showed the
# raw file name. fix_names puts any missing entry back (and a missing sort name),
# with the menu closed, before it starts again. The transfer scripts carry the same list.
fix_names() {	# $1 = gamelist.xml
	G_XML="$1"
	[ -f "$G_XML" ] || printf '<?xml version="1.0"?>\n<gameList>\n</gameList>\n' > "$G_XML"
	while IFS='|' read -r p n s d; do
		[ -z "$p" ] && continue
		if grep -q "<path>./$p</path>" "$G_XML"; then
			awk -v path="<path>./$p</path>" -v sn="$s" '
				/<game[ >]/ { inblk = 1; buf = "" }
				inblk { buf = buf $0 "\n"
					if (/<\/game>/) {
						if (index(buf, path) && buf !~ /<sortname>/)
							sub(/<\/name>/, "</name>\n\t\t<sortname>" sn "</sortname>", buf)
						printf "%s", buf; inblk = 0 }
					next }
				{ print }' "$G_XML" > "$G_XML.tmp" && mv "$G_XML.tmp" "$G_XML"
			continue
		fi
		B="	<game>\n		<path>./$p</path>\n		<name>$n</name>\n		<sortname>$s</sortname>\n		<desc>$d</desc>\n	</game>\n"
		awk -v b="$B" '/<\/gameList>/ { printf "%s", b } { print }' "$G_XML" > "$G_XML.tmp" && mv "$G_XML.tmp" "$G_XML"
	done <<'NAMES'
FastECU-Data-Transfer-OFF.sh|R36S Data Transfer Status [OFF]|4 R36S Data Transfer Status [OFF]|OFF - Select to turn ON, then plug a USB-C data cable into a PC. Turn it OFF again before using the OBD cable.
FastECU-Data-Transfer-ON.sh|R36S Data Transfer Status [ON]|4 R36S Data Transfer Status [ON]|ON - The R36S is shared with a PC. The OBD cable will not work while this is ON. Select to turn OFF when you are done.
FastECU-Phone-Transfer-OFF.sh|Tuning Data Transfer Status [OFF]|3 Tuning Data Transfer Status [OFF]|OFF - Select to turn ON: the R36S becomes a USB drive called FASTECU with the files of the car picked in Tune Manager (or None), for a phone or PC.
FastECU-Phone-Transfer-ON.sh|Tuning Data Transfer Status [ON]|3 Tuning Data Transfer Status [ON]|ON - The R36S is the FASTECU drive. Eject it on the phone or PC, then select to turn OFF: changes are saved back.
FastECU-Defs-Transfer-OFF.sh|Definitions Data Transfer Status [OFF]|3d Definitions Data Transfer Status [OFF]|OFF - Select to turn ON: the R36S becomes a USB drive called FASTECUDEFS with the definitions (Shared + the picked car's own copy), for a phone or PC.
FastECU-Defs-Transfer-ON.sh|Definitions Data Transfer Status [ON]|3d Definitions Data Transfer Status [ON]|ON - The R36S is the FASTECUDEFS drive. Eject it on the phone or PC, then select to turn OFF: changes are saved back.
NAMES
}

# Refresh mode: started by this script (as its own systemd unit) when it is done.
#   sh <this script> --refresh <pid of the run that started it>
# Keeps the "Transferring data..." screen in front and full size, waits for that run to
# end (so the menu closes normally and keeps its place), closes the menu, puts back any
# missing names, starts the menu, and closes the text screen 6 s later.
if [ "$1" = "--refresh" ]; then
	if systemctl cat archr-launcher-session.service >/dev/null 2>&1; then
		MENU=archr-launcher-session.service
	else
		MENU=essway.service
	fi
	RT="${XDG_RUNTIME_DIR:-/var/run/0-runtime-dir}"
	SOCK="$(ls "$RT"/sway-ipc.*.sock 2>/dev/null | head -n 1)"
	W=$(systemctl show -p MainPID --value fastecu-wait.service 2>/dev/null)
	L=
	if [ -n "$SOCK" ] && [ -n "$W" ] && [ "$W" != 0 ]; then
		( while :; do SWAYSOCK="$SOCK" swaymsg "[pid=$W] focus, fullscreen enable" >/dev/null 2>&1; sleep 0.3; done ) &
		L=$!
	fi
	while [ -n "$2" ] && kill -0 "$2" 2>/dev/null; do sleep 0.2; done
	sleep 0.5
	systemctl stop "$MENU"
	fix_names "$DIR/gamelist.xml"
	# EmulationStation keeps its own copy of the game lists and loads that instead of
	# gamelist.xml, so a renamed file showed its raw name. Clear it (rebuilt on start).
	rm -f /storage/.config/emulationstation/gamelist_cache/* 2>/dev/null
	systemctl start "$MENU"
	sleep 6
	[ -n "$L" ] && kill "$L" 2>/dev/null
	systemctl stop fastecu-wait.service 2>/dev/null
	exit 0
fi

if systemctl cat archr-launcher-session.service >/dev/null 2>&1; then
	MENU=archr-launcher-session.service
else
	MENU=essway.service
fi

LOG="$DIR/FastECU-R36S/data-transfer.log"

# "Transferring data..." screen while this script works, kept up until the menu
# has restarted with the new name (v3.1 2026-11-21). Runs as its own systemd unit
# (fastecu-wait) so it outlives this script; it closes itself after 90 s at most.
# Uses FastECU-R36S/wait/transfer-wait.png and swayimg; skipped if either is missing.
WAITIMG="$DIR/FastECU-R36S/wait/transfer-wait.png"
show_wait() {
	[ -n "$FASTECU_NO_REFRESH" ] && return 0          # called from the other transfer script
	[ -f "$WAITIMG" ] && command -v swayimg >/dev/null 2>&1 || return 0
	systemctl is-active -q fastecu-wait.service && return 0
	RT="${XDG_RUNTIME_DIR:-/var/run/0-runtime-dir}"
	WD="${WAYLAND_DISPLAY:-$(ls "$RT" 2>/dev/null | grep -E '^wayland-[0-9]+$' | head -n 1)}"
	[ -n "$WD" ] || return 0
	systemd-run --unit=fastecu-wait --collect -q -p RuntimeMaxSec=90 \
		--setenv=XDG_RUNTIME_DIR="$RT" --setenv=WAYLAND_DISPLAY="$WD" \
		swayimg -f -c info.mode=off "$WAITIMG" >/dev/null 2>&1 </dev/null
}
hide_wait() { systemctl stop fastecu-wait.service 2>/dev/null; }
trap '[ -n "$DONE" ] || hide_wait' EXIT          # stopped early (error): close it now
show_wait

MODE="$(/usr/bin/usbgadget)"
echo "=== $(date)  start: mode '$MODE', entry '$(basename "$0")'" >> "$LOG"

if [ "$MODE" = "file_transfer" ]; then
	systemd-run --scope --collect -q /usr/bin/usbgadget disabled >/dev/null 2>&1 </dev/null
	NEW=FastECU-Data-Transfer-OFF.sh
	echo "turned OFF" >> "$LOG"
else
	# The Tuning / Definitions Data Transfer drives use the same port: turn them off first
	# (each saves its changes back)
	if [ -d /sys/kernel/config/usb_gadget/fastecu_phone ] && [ -e "$DIR/FastECU-Phone-Transfer-ON.sh" ]; then
		FASTECU_NO_REFRESH=1 sh "$DIR/FastECU-Phone-Transfer-ON.sh" >/dev/null 2>&1 </dev/null
	fi
	if [ -d /sys/kernel/config/usb_gadget/fastecu_defs ] && [ -e "$DIR/FastECU-Defs-Transfer-ON.sh" ]; then
		FASTECU_NO_REFRESH=1 sh "$DIR/FastECU-Defs-Transfer-ON.sh" >/dev/null 2>&1 </dev/null
	fi
	systemd-run --scope --collect -q /usr/bin/usbgadget file_transfer >/dev/null 2>&1 </dev/null
	# v3.8: check it really switched. usbgadget turns the transfer straight back off when a
	# USB hub or adapter (OBD cable, Ethernet) is plugged into the port.
	sleep 3
	NOW="$(/usr/bin/usbgadget)"
	if [ "$NOW" = "file_transfer" ]; then
		NEW=FastECU-Data-Transfer-ON.sh
		echo "turned ON" >> "$LOG"
	else
		NEW=FastECU-Data-Transfer-OFF.sh
		echo "did NOT turn on (mode now '$NOW'): unplug the USB hub / OBD / Ethernet adapter from the R36S and try again" >> "$LOG"
	fi
fi

# Rename this entry to match the real state
for f in "$DIR"/FastECU-Data-Transfer-*.sh; do
	[ "$f" != "$DIR/$NEW" ] && mv "$f" "$DIR/$NEW"
done

DONE=1
if [ -n "$FASTECU_NO_REFRESH" ]; then
	exit 0          # called from the other transfer script: it refreshes the menu
fi
# Refresh the menu once this run has ended (see "Refresh mode" near the top).
systemd-run --collect -q /bin/sh "$DIR/$NEW" --refresh $$ >/dev/null 2>&1 </dev/null
exit 0
