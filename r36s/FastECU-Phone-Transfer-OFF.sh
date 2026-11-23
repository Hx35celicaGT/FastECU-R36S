#!/bin/sh
# FastECU-R36S: one-button USB drive toggles for the Ports menu. ONE script, two entries:
#
#   FastECU-Phone-Transfer-OFF/ON.sh = "Tuning Data Transfer"       (drive FASTECU)
#   FastECU-Defs-Transfer-OFF/ON.sh  = "Definitions Data Transfer"  (drive FASTECUDEFS)
#   (same file; it works out which one it is from its own name)
#
# Makes the R36S show up as a USB flash drive that iPhone, Android, Windows, Mac and Linux
# can open with no extra app. Select once = ON, select again = OFF.
#
# What is on the drive (v4, Tune Manager):
#   Tuning Data Transfer, a car active : that car's folder (FastECU-Files/TuneManager/<car>):
#        roms, datalogs, notes (about.txt), logging setup, picture, car.ini, import/, export/
#        - NOT its definitions/ (Definitions Data Transfer).
#   Tuning Data Transfer, None active  : FastECU-Files without TuneManager/ and definitions/.
#   Definitions Data Transfer          : Shared/ = FastECU-Files/definitions (incl. logger XMLs)
#        + <car>/ = the active car's own definitions/ (only if it uses an own copy).
#   The active car = the one picked in Tune Manager (FastECU-Files/TuneManager/tunemanager.ini).
#   The folders are remembered at ON: OFF saves back to the SAME place even if the car was
#   switched in between.
#
# ON : copies those files onto the drive and shares it over USB. Turns the other FastECU drive
#      and Arch R's PC transfer (R36S Data Transfer) off first: one USB port.
# OFF: stops sharing, then makes the R36S files match the drive:
#      - new files are added
#      - changed files replace the old ones (compared by content, not date)
#      - files deleted on the drive go to FastECU-Files/Recycle-Bin/<date>/<same path>
#      - files deleted from inside Recycle-Bin are deleted for good
#      - Recycle-Bin folders older than 30 days are emptied automatically
#      - system junk (System Volume Information, ._ files, .Trashes ...) is skipped
# Eject the drive on the phone/PC first, then turn it OFF, then use the OBD cable.
#
# v4.0 2026-11-23: Tuning follows the car picked in Tune Manager; Definitions Data Transfer
#   (same script, second entry); OFF saves back where ON copied from; menu sort names kept.
# v3.7 2026-11-21: clears the menu's gamelist cache so the [ON]/[OFF] names show.
# v3.6 2026-11-21: the menu keeps the [ON]/[OFF] names (gamelist entries put back after it closes).
# v3.5 2026-11-21: menu restart waits for this script to end (no force-kill, keeps its place).
# v3.4 2026-11-21: text stays full size during the menu restart (fullscreen with the focus).
# v3.3 2026-11-21: FASTECU drive 1 GB (made bigger by itself at the next ON).
# v3.2 2026-11-21: the text screen stays in front until the menu is back.
# v3.1 2026-11-21: "Transferring data..." screen while it works, kept up until the menu is back.
# v2 2026-11-21: works on both Arch R kinds -
#   older (EmulationStation, FastECU-Files inside FastECU-R36S) and
#   newer (archr-launcher, FastECU-Files next to the ports folder).

export PATH="/usr/sbin:/sbin:/usr/bin:/bin:$PATH"
DIR="$(cd "$(dirname "$0")" && pwd)"

# ---------- which entry am I ----------
case "$(basename "$0")" in
	FastECU-Defs-Transfer-*)
		KIND=defs
		BASE=FastECU-Defs-Transfer;  OTHER=FastECU-Phone-Transfer
		G=/sys/kernel/config/usb_gadget/fastecu_defs
		G_OTHER=/sys/kernel/config/usb_gadget/fastecu_phone
		IMG=/storage/fastecu-defs.img;  LIST=/storage/fastecu-defs.list;  STATE=/storage/fastecu-defs.state
		MNT=/tmp/fastecu-defs;  LABEL=FASTECUDEFS;  DRIVE_MB=512
		PRODUCT="R36S Definitions";  SERIAL=0002;  LOGNAME=defs-transfer.log ;;
	*)
		KIND=phone
		BASE=FastECU-Phone-Transfer;  OTHER=FastECU-Defs-Transfer
		G=/sys/kernel/config/usb_gadget/fastecu_phone
		G_OTHER=/sys/kernel/config/usb_gadget/fastecu_defs
		IMG=/storage/fastecu-phone.img;  LIST=/storage/fastecu-phone.list;  STATE=/storage/fastecu-phone.state
		MNT=/tmp/fastecu-phone;  LABEL=FASTECU;  DRIVE_MB=1024
		PRODUCT="R36S Drive";  SERIAL=0001;  LOGNAME=phone-transfer.log ;;
esac

# ---------- menu names + refresh (v3.6, v4.0) ----------
# The menu (EmulationStation) rewrites gamelist.xml when it closes and drops the entry
# for the file name that didn't exist when it started, so after a rename it showed the
# raw file name. fix_names puts any missing entry back (and a missing sort name, v4.0),
# with the menu closed, before it starts again. The transfer scripts carry the same list.
fix_names() {	# $1 = gamelist.xml
	G_XML="$1"
	[ -f "$G_XML" ] || printf '<?xml version="1.0"?>\n<gameList>\n</gameList>\n' > "$G_XML"
	while IFS='|' read -r p n s d; do
		[ -z "$p" ] && continue
		if grep -q "<path>./$p</path>" "$G_XML"; then
			# entry there (maybe added by the menu itself, without a sort name): add the sort name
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
# Same FastECU-Files as FastECU.sh uses on this card
if [ -d "$DIR/FastECU-R36S/FastECU-Files" ]; then
	FILES="$DIR/FastECU-R36S/FastECU-Files"
else
	FILES="$(dirname "$DIR")/FastECU-Files"
fi
mkdir -p "$FILES"
BIN="$FILES/Recycle-Bin"
BIN_DAYS=30
LOG="$FILES/$LOGNAME"
JUNK='(^|/)(System Volume Information|\$RECYCLE\.BIN|\.Trashes|\.fseventsd|\.Spotlight-V100|\.TemporaryItems|\.Trash-[0-9]+|\.thumbnails|LOST\.DIR|\.DS_Store)(/|$)|(^|/)\._'

# The menu service to restart so the new name shows
if systemctl cat archr-launcher-session.service >/dev/null 2>&1; then
	MENU=archr-launcher-session.service
else
	MENU=essway.service
fi

echo "=== $(date)  $KIND (files: $FILES, menu: $MENU)" >> "$LOG"

# The car picked in Tune Manager ("" = None / no Tune Manager / that car's folder is gone)
active_car() {
	C="$(sed -n 's/^active=//p' "$FILES/TuneManager/tunemanager.ini" 2>/dev/null | head -n 1 | tr -d '\r' | sed 's/^"\(.*\)"$/\1/')"
	[ -n "$C" ] && [ -f "$FILES/TuneManager/$C/car.ini" ] && echo "$C"
}

# STATE (written at ON, read at OFF): where each part of the drive belongs on the R36S
#   MAP|<prefix on the drive>|<folder on the R36S>      first matching prefix wins ("" = all)
#   DEFAULT|<folder>                                    anything else
# No STATE file (drive turned ON by v3.x) = the whole drive is FastECU-Files, like before.
real_of() {	# $1 = path on the drive -> path on the R36S
	if [ -f "$STATE" ]; then
		while IFS='|' read -r t pre dir; do
			[ "$t" = MAP ] || continue
			case "$1" in
				"$pre"*) echo "$dir/${1#"$pre"}"; return ;;
			esac
		done < "$STATE"
		D="$(sed -n 's/^DEFAULT|//p' "$STATE" | head -n 1)"
		echo "${D:-$FILES}/$1"
	else
		echo "$FILES/$1"
	fi
}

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


# 5 V output on the USB port ("vcc_host" GPIO). A phone won't act as host while
# the R36S puts 5 V on the port. The kernel holds this pin, so the GPIO data
# register is written directly. A reboot always turns the 5 V back on.
set_vbus() {	# $1 = 0 (off) or 1 (on)
	[ -e /sys/kernel/debug/gpio ] || mount -t debugfs none /sys/kernel/debug 2>>"$LOG"
	set -- "$1" $(awk '/^gpiochip/ { split($3,r,"-"); base=r[1]; addr=$5;
		sub(/.*platform\//,"",addr); sub(/\..*/,"",addr) }
		index($0,"|vcc_host") { n=$1; sub("gpio-","",n); print addr, n-base; exit }' \
		/sys/kernel/debug/gpio)
	if [ -z "$3" ]; then echo "vbus: vcc_host pin not found" >> "$LOG"; return; fi
	REG=$((0x$2)); BIT=$((1 << $3))
	V=$(devmem $REG 32)
	if [ "$1" = 0 ]; then devmem $REG 32 $((V & ~BIT)); else devmem $REG 32 $((V | BIT)); fi
	echo "vbus $1: $2 bit $3 ($V -> $(devmem $REG 32))" >> "$LOG"
}

# Open the drive image at $MNT. Returns 1 if it can't be opened.
open_drive() {
	mkdir -p "$MNT"
	command -v fsck.vfat >/dev/null && fsck.vfat -a "$IMG" >>"$LOG" 2>&1
	mount -o loop "$IMG" "$MNT" 2>>"$LOG"
}

# List every real file on the drive (paths relative to the drive), junk left out
drive_files() {
	( cd "$MNT" && find . -type f ) | sed 's|^\./||' | grep -v -E "$JUNK"
}

# Make the R36S files match the drive (drive must be open at $MNT)
sync_back() {
	DEL="$BIN/$(date +%Y-%m-%d_%H%M%S)"

	# 1. New and changed files: drive -> R36S
	drive_files | while IFS= read -r f; do
		R="$(real_of "$f")"
		REL="${R#"$FILES"/}"
		if [ ! -f "$R" ]; then
			mkdir -p "$(dirname "$R")"
			cp "$MNT/$f" "$R" && echo "added: $REL" >> "$LOG"
		elif ! cmp -s "$MNT/$f" "$R"; then
			case "$REL" in
				Recycle-Bin/*) ;;
				*) mkdir -p "$DEL/$(dirname "$REL")"; cp -p "$R" "$DEL/$REL" ;;
			esac
			cp "$MNT/$f" "$R" && echo "replaced (old one in Recycle-Bin): $REL" >> "$LOG"
		fi
	done

	# 2. Files deleted on the drive (only files that were put there at ON)
	if [ -f "$LIST" ]; then
		while IFS= read -r f; do
			[ -z "$f" ] && continue
			[ -e "$MNT/$f" ] && continue
			R="$(real_of "$f")"
			REL="${R#"$FILES"/}"
			[ -f "$R" ] || continue
			case "$REL" in
				Recycle-Bin/*)
					rm -f "$R" && echo "deleted for good: $REL" >> "$LOG" ;;
				*)
					mkdir -p "$DEL/$(dirname "$REL")"
					mv "$R" "$DEL/$REL" && echo "to Recycle-Bin: $REL" >> "$LOG" ;;
			esac
		done < "$LIST"
	fi

	# 3. Recycle-Bin: empty folders older than BIN_DAYS, remove empty folders
	if [ -d "$BIN" ]; then
		find "$BIN" -mindepth 1 -maxdepth 1 -type d -mtime +$BIN_DAYS -exec rm -rf {} \; 2>/dev/null
		find "$BIN" -depth -type d -exec rmdir {} \; 2>/dev/null
	fi
}

# Fill the (empty, open) drive and write STATE for this session
fill_drive() {
	CAR="$(active_car)"
	if [ "$KIND" = phone ]; then
		if [ -n "$CAR" ]; then
			SRC="$FILES/TuneManager/$CAR"
			printf 'CAR|%s\nMAP||%s\nDEFAULT|%s\n' "$CAR" "$SRC" "$SRC" > "$STATE"
			for e in "$SRC"/* "$SRC"/.[!.]*; do
				[ -e "$e" ] || continue
				[ "$(basename "$e")" = definitions ] && continue     # Definitions Data Transfer
				cp -r "$e" "$MNT/" 2>>"$LOG"
			done
			echo "ON: car '$CAR' ($SRC)" >> "$LOG"
		else
			printf 'CAR|\nMAP||%s\nDEFAULT|%s\n' "$FILES" "$FILES" > "$STATE"
			for e in "$FILES"/* "$FILES"/.[!.]*; do
				[ -e "$e" ] || continue
				case "$(basename "$e")" in
					TuneManager|definitions|phone-transfer.log|defs-transfer.log) continue ;;
				esac
				cp -r "$e" "$MNT/" 2>>"$LOG"
			done
			echo "ON: None (FastECU-Files without TuneManager/ and definitions/)" >> "$LOG"
		fi
	else
		mkdir -p "$FILES/definitions" "$MNT/Shared"
		cp -r "$FILES/definitions"/. "$MNT/Shared/" 2>>"$LOG"
		{
			printf 'CAR|%s\n' "$CAR"
			printf 'MAP|Shared/|%s\n' "$FILES/definitions"
			if [ -n "$CAR" ] && [ -d "$FILES/TuneManager/$CAR/definitions" ]; then
				mkdir -p "$MNT/$CAR"
				cp -r "$FILES/TuneManager/$CAR/definitions"/. "$MNT/$CAR/" 2>>"$LOG"
				printf 'MAP|%s/|%s\n' "$CAR" "$FILES/TuneManager/$CAR/definitions"
				echo "ON: Shared + car '$CAR' own definitions" >> "$LOG"
			else
				echo "ON: Shared definitions" >> "$LOG"
			fi
			printf 'DEFAULT|%s\n' "$FILES/definitions"        # anything new at the top -> Shared
		} > "$STATE"
	fi
}


if [ -d "$G" ]; then
	# ---------- turn OFF ----------
	echo "OFF: starting" >> "$LOG"
	echo "" > "$G/UDC" 2>>"$LOG"
	rm -f "$G/configs/c.1/mass_storage.0"
	rmdir "$G/configs/c.1/strings/0x409" "$G/configs/c.1" \
	      "$G/functions/mass_storage.0" "$G/strings/0x409" "$G" 2>>"$LOG"
	# 5 V back on, port back to host mode (OBD hub, Ethernet adapter, ...)
	set_vbus 1
	for sw in /sys/class/udc/*/device/usb_role/*/role; do
		[ -e "$sw" ] && echo host > "$sw"
	done
	if open_drive; then
		sync_back
		rm -f "$LIST" "$STATE"
		sync
		umount "$MNT"
		echo "OFF: files now match the drive" >> "$LOG"
	else
		echo "OFF: could not open drive image (nothing changed; next ON will retry)" >> "$LOG"
	fi
	NEW=$BASE-OFF.sh
else
	# ---------- turn ON ----------
	# One USB port: the other FastECU drive off first (it saves its changes back)
	if [ -d "$G_OTHER" ] && [ -e "$DIR/$OTHER-ON.sh" ]; then
		echo "ON: turning $OTHER off first" >> "$LOG"
		FASTECU_NO_REFRESH=1 sh "$DIR/$OTHER-ON.sh" >/dev/null 2>&1 </dev/null
	fi
	# ... and whatever Arch R mode is using it (PC/MTP, network, ...)
	MODE="$(/usr/bin/usbgadget)"
	if [ "$MODE" != "disabled" ]; then
		/usr/bin/usbgadget disabled >>"$LOG" 2>&1
		echo "ON: switched Arch R mode '$MODE' off" >> "$LOG"
		if [ "$MODE" = "file_transfer" ]; then
			for f in "$DIR"/FastECU-Data-Transfer-*.sh; do
				[ -e "$f" ] && [ "$f" != "$DIR/FastECU-Data-Transfer-OFF.sh" ] && mv "$f" "$DIR/FastECU-Data-Transfer-OFF.sh"
			done
		fi
	fi
	if [ ! -f "$IMG" ]; then
		truncate -s ${DRIVE_MB}M "$IMG"
		mkfs.vfat -F 32 -n "$LABEL" "$IMG" >>"$LOG" 2>&1
	fi
	if ! open_drive; then
		echo "ON: could not open drive image" >> "$LOG"
		exit 1
	fi
	# Last time ended without OFF (battery died, reboot): finish that sync first
	# (to where that session came from - STATE is still the old one here)
	if [ -f "$LIST" ]; then
		echo "ON: last session was not turned OFF, syncing it first" >> "$LOG"
		sync_back
	fi
	# Drive smaller than DRIVE_MB (made by an older version): make a new, bigger one.
	# Safe here: anything left from last time was synced back just above, and the
	# drive is refilled below anyway. Only if /storage has room.
	HAVE_MB=$(( $(stat -c %s "$IMG") / 1048576 ))
	FREE_MB=$(df -m /storage | awk 'NR==2 {print $4}')
	if [ "$HAVE_MB" -lt "$DRIVE_MB" ] && [ "${FREE_MB:-0}" -gt $((DRIVE_MB + 200)) ]; then
		umount "$MNT"
		rm -f "$IMG"
		truncate -s ${DRIVE_MB}M "$IMG"
		mkfs.vfat -F 32 -n "$LABEL" "$IMG" >>"$LOG" 2>&1
		echo "ON: drive made bigger: ${HAVE_MB} MB -> ${DRIVE_MB} MB" >> "$LOG"
		if ! open_drive; then
			echo "ON: could not open the new drive image" >> "$LOG"
			exit 1
		fi
	fi
	rm -rf "$MNT"/* "$MNT"/.[!.]* 2>/dev/null
	fill_drive
	# Remember what is on the drive, so OFF can tell what was deleted.
	# Taken from the drive itself, so a file FAT32 couldn't store is never "deleted".
	drive_files > "$LIST"
	sync
	umount "$MNT"
	echo "ON: $(wc -l < "$LIST") files on the drive" >> "$LOG"

	modprobe libcomposite 2>/dev/null
	mkdir -p "$G"
	echo 0x1d6b > "$G/idVendor"
	echo 0x0104 > "$G/idProduct"
	echo 0x0200 > "$G/bcdUSB"
	mkdir -p "$G/strings/0x409"
	echo "FastECU"     > "$G/strings/0x409/manufacturer"
	echo "$PRODUCT"    > "$G/strings/0x409/product"
	echo "$SERIAL"     > "$G/strings/0x409/serialnumber"
	mkdir -p "$G/functions/mass_storage.0"
	echo 1      > "$G/functions/mass_storage.0/lun.0/removable"
	echo "$IMG" > "$G/functions/mass_storage.0/lun.0/file"
	mkdir -p "$G/configs/c.1/strings/0x409"
	echo "$PRODUCT" > "$G/configs/c.1/strings/0x409/configuration"
	echo 0xC0 > "$G/configs/c.1/bmAttributes"
	echo 100 > "$G/configs/c.1/MaxPower"
	ln -s "$G/functions/mass_storage.0" "$G/configs/c.1/"
	# Port is in host mode by default: switch it to device mode (same as Arch R's usbgadget)
	for sw in /sys/class/udc/*/device/usb_role/*/role; do
		[ -e "$sw" ] && echo device > "$sw" && echo "ON: role device ($sw)" >> "$LOG"
	done
	set_vbus 0
	ls /sys/class/udc | head -n 1 > "$G/UDC" 2>>"$LOG"
	echo "ON: sharing $IMG on $(cat "$G/UDC")" >> "$LOG"
	NEW=$BASE-ON.sh
fi

# Rename this entry to match the new state
for f in "$DIR"/$BASE-*.sh; do
	[ -e "$f" ] && [ "$f" != "$DIR/$NEW" ] && mv "$f" "$DIR/$NEW"
done

DONE=1
if [ -n "$FASTECU_NO_REFRESH" ]; then
	exit 0          # called from the other transfer script: it refreshes the menu
fi
# Refresh the menu once this run has ended (see "Refresh mode" near the top).
systemd-run --collect -q /bin/sh "$DIR/$NEW" --refresh $$ >/dev/null 2>&1 </dev/null
exit 0
