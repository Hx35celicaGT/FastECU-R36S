#!/bin/sh
# FastECU-R36S: USB transfers, run by Tune Manager (Data Transfer). Lives in FastECU-R36S/.
# Replaces the three Ports menu entries (Tuning / Definitions / R36S Data Transfer).
#
#   fastecu-transfer.sh on tuning          FASTECU drive: the active car's folder (no definitions/),
#                                          or FastECU-Files without TuneManager/ + definitions/ (None)
#   fastecu-transfer.sh on defs            FASTECUDEFS drive: Shared/ + <car>/ (the car's own copy)
#   fastecu-transfer.sh on zip-send <zip>  FASTECU drive with only that zip on it
#   fastecu-transfer.sh on zip-receive     empty FASTECU drive; at OFF its .zip files go to
#                                          FastECU-Files/TuneManager/.incoming/ (Tune Manager loads them)
#   fastecu-transfer.sh on card            R36S Data Transfer (Arch R's MTP, PC only)
#   fastecu-transfer.sh off                turn off whatever is on and save it back
#   fastecu-transfer.sh finish             same as off, for the launchers: also finishes a session
#                                          left over by a power-off / crash; quiet if nothing to do
#   fastecu-transfer.sh status             off | tuning | defs | zip-send | zip-receive | card | leftover
#
# One USB port: "on" turns anything else off first (and saves it back).
# The last line printed is "OK: ..." or "ERROR: ...". Exit code 0 = OK.
#
# Saving back (tuning, defs), same as the menu scripts v4.0 it replaces:
#   - new files are added, changed files replace the old ones (compared by content)
#   - files deleted on the drive go to FastECU-Files/Recycle-Bin/<date>/<same path>
#   - files deleted from inside Recycle-Bin are deleted for good; Recycle-Bin folders
#     older than 30 days are emptied; system junk (._ files, .Trashes ...) is skipped
#   - saved back to where ON copied from, even if the car was switched in between
#
# v5.0 2026-11-25: one script, run from Tune Manager; zip send / receive; finish for the launchers.
# v5.1 2026-11-25: a line in the device report history for each transfer (r36s-report.sh)

export PATH="${FASTECU_TEST_BIN:+$FASTECU_TEST_BIN:}/usr/sbin:/sbin:/usr/bin:/bin:$PATH"
PKG="$(cd "$(dirname "$0")" && pwd)"            # FastECU-R36S
if [ -d "$PKG/FastECU-Files" ]; then
	FILES="$PKG/FastECU-Files"                   # older Arch R: inside FastECU-R36S
else
	FILES="$(dirname "$(dirname "$PKG")")/FastECU-Files"   # newer: next to the ports folder
fi
mkdir -p "$FILES"
BIN="$FILES/Recycle-Bin"
BIN_DAYS=30
LOG="$FILES/transfer.log"
INCOMING="$FILES/TuneManager/.incoming"
JUNK='(^|/)(System Volume Information|\$RECYCLE\.BIN|\.Trashes|\.fseventsd|\.Spotlight-V100|\.TemporaryItems|\.Trash-[0-9]+|\.thumbnails|LOST\.DIR|\.DS_Store)(/|$)|(^|/)\._'
GADGETS="${FASTECU_GADGETS:-/sys/kernel/config/usb_gadget}"
ST="${FASTECU_STORAGE:-/storage}"     # where the drive images live (tests can point these elsewhere)

say() { echo "$*"; echo "$*" >> "$LOG"; }
report() { [ -f "$PKG/r36s-report.sh" ] && sh "$PKG/r36s-report.sh" event "$@" >/dev/null 2>&1; }   # device report history

# ---------- the two drives ----------
drive_vars() {	# $1 = phone | defs
	if [ "$1" = defs ]; then
		G=$GADGETS/fastecu_defs
		IMG=$ST/fastecu-defs.img;  LIST=$ST/fastecu-defs.list;  STATE=$ST/fastecu-defs.state
		MNT=${FASTECU_MNT:-/tmp}/fastecu-defs;  LABEL=FASTECUDEFS;  DRIVE_MB=512
		PRODUCT="R36S Definitions";  SERIAL=0002;  DEFAULT_MODE=defs
	else
		G=$GADGETS/fastecu_phone
		IMG=$ST/fastecu-phone.img;  LIST=$ST/fastecu-phone.list;  STATE=$ST/fastecu-phone.state
		MNT=${FASTECU_MNT:-/tmp}/fastecu-phone;  LABEL=FASTECU;  DRIVE_MB=1024
		PRODUCT="R36S Drive";  SERIAL=0001;  DEFAULT_MODE=tuning
	fi
}

# The car picked in Tune Manager ("" = None / that car's folder is gone)
active_car() {
	C="$(sed -n 's/^active=//p' "$FILES/TuneManager/tunemanager.ini" 2>/dev/null | head -n 1 | tr -d '\r' | sed 's/^"\(.*\)"$/\1/')"
	[ -n "$C" ] && [ -f "$FILES/TuneManager/$C/car.ini" ] && echo "$C"
}

# What this drive's session is (from STATE): tuning | defs | zip-send | zip-receive
state_mode() {
	M="$(sed -n 's/^MODE|//p' "$STATE" 2>/dev/null | head -n 1)"
	echo "${M:-$DEFAULT_MODE}"
}

# STATE (written at ON, read at OFF): where each part of the drive belongs on the R36S
#   MODE|<mode>   MAP|<prefix on the drive>|<folder>   DEFAULT|<folder>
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

# 5 V output on the USB port ("vcc_host" GPIO). A phone won't act as host while the R36S
# puts 5 V on the port. The kernel holds this pin, so the GPIO data register is written
# directly. A reboot always turns the 5 V back on.
set_vbus() {	# $1 = 0 (off) or 1 (on)
	[ -e /sys/kernel/debug/gpio ] || mount -t debugfs none /sys/kernel/debug 2>>"$LOG"
	set -- "$1" $(awk '/^gpiochip/ { split($3,r,"-"); base=r[1]; addr=$5;
		sub(/.*platform\//,"",addr); sub(/\..*/,"",addr) }
		index($0,"|vcc_host") { n=$1; sub("gpio-","",n); print addr, n-base; exit }' \
		/sys/kernel/debug/gpio 2>/dev/null)
	if [ -z "$3" ]; then echo "vbus: vcc_host pin not found" >> "$LOG"; return; fi
	REG=$((0x$2)); BIT=$((1 << $3))
	V=$(devmem $REG 32)
	if [ "$1" = 0 ]; then devmem $REG 32 $((V & ~BIT)); else devmem $REG 32 $((V | BIT)); fi
	echo "vbus $1: $2 bit $3 ($V -> $(devmem $REG 32))" >> "$LOG"
}

open_drive() {
	mkdir -p "$MNT"
	grep -q " $MNT " /proc/mounts && return 0
	command -v fsck.vfat >/dev/null && fsck.vfat -a "$IMG" >>"$LOG" 2>&1
	mount -o loop "$IMG" "$MNT" 2>>"$LOG"
}

drive_files() {	# every real file on the drive (relative paths), junk left out
	( cd "$MNT" && find . -type f ) | sed 's|^\./||' | grep -v -E "$JUNK"
}

# Make the R36S files match the drive (drive open at $MNT)
sync_back() {
	DEL="$BIN/$(date +%Y-%m-%d_%H%M%S)"
	ADDED=0; REPLACED=0; BINNED=0
	# 1. New and changed files: drive -> R36S
	TMPL="/tmp/fastecu-transfer.$$"
	drive_files > "$TMPL"
	while IFS= read -r f; do
		R="$(real_of "$f")"
		REL="${R#"$FILES"/}"
		if [ ! -f "$R" ]; then
			mkdir -p "$(dirname "$R")"
			cp "$MNT/$f" "$R" && echo "added: $REL" >> "$LOG" && ADDED=$((ADDED + 1))
		elif ! cmp -s "$MNT/$f" "$R"; then
			case "$REL" in
				Recycle-Bin/*) ;;
				*) mkdir -p "$DEL/$(dirname "$REL")"; cp -p "$R" "$DEL/$REL" ;;
			esac
			cp "$MNT/$f" "$R" && echo "replaced (old one in Recycle-Bin): $REL" >> "$LOG" && REPLACED=$((REPLACED + 1))
		fi
	done < "$TMPL"
	rm -f "$TMPL"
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
					mv "$R" "$DEL/$REL" && echo "to Recycle-Bin: $REL" >> "$LOG" && BINNED=$((BINNED + 1)) ;;
			esac
		done < "$LIST"
	fi
	# 3. Recycle-Bin: empty folders older than BIN_DAYS, remove empty folders
	if [ -d "$BIN" ]; then
		find "$BIN" -mindepth 1 -maxdepth 1 -type d -mtime +$BIN_DAYS -exec rm -rf {} \; 2>/dev/null
		find "$BIN" -depth -type d -exec rmdir {} \; 2>/dev/null
	fi
	SUMMARY="$ADDED new, $REPLACED changed, $BINNED to the Recycle-Bin"
}

# zip-receive: copy the drive's .zip files to TuneManager/.incoming (Tune Manager loads them)
collect_zips() {
	mkdir -p "$INCOMING"
	N=0
	TMPL="/tmp/fastecu-transfer.$$"
	drive_files | grep -i '\.zip$' > "$TMPL"
	while IFS= read -r f; do
		B="$(basename "$f")"
		D="$INCOMING/$B"
		i=2
		while [ -e "$D" ]; do D="$INCOMING/${B%.*}_$i.zip"; i=$((i + 1)); done
		cp "$MNT/$f" "$D" && echo "received: $B" >> "$LOG" && N=$((N + 1))
	done < "$TMPL"
	rm -f "$TMPL"
	SUMMARY="$N zip file(s) received"
}

# Fill the (empty, open) drive and write STATE
fill_drive() {	# $1 = mode, $2 = zip (zip-send)
	CAR="$(active_car)"
	case "$1" in
	tuning)
		if [ -n "$CAR" ]; then
			SRC="$FILES/TuneManager/$CAR"
			printf 'MODE|tuning\nCAR|%s\nMAP||%s\nDEFAULT|%s\n' "$CAR" "$SRC" "$SRC" > "$STATE"
			for e in "$SRC"/* "$SRC"/.[!.]*; do
				[ -e "$e" ] || continue
				[ "$(basename "$e")" = definitions ] && continue     # Definitions transfer
				cp -r "$e" "$MNT/" 2>>"$LOG"
			done
			WHAT="car '$CAR'"
		else
			printf 'MODE|tuning\nCAR|\nMAP||%s\nDEFAULT|%s\n' "$FILES" "$FILES" > "$STATE"
			for e in "$FILES"/* "$FILES"/.[!.]*; do
				[ -e "$e" ] || continue
				case "$(basename "$e")" in
					TuneManager|definitions|*.log|*.log.old) continue ;;
				esac
				cp -r "$e" "$MNT/" 2>>"$LOG"
			done
			WHAT="None (FastECU-Files without TuneManager/ and definitions/)"
		fi ;;
	defs)
		mkdir -p "$FILES/definitions" "$MNT/Shared"
		cp -r "$FILES/definitions"/. "$MNT/Shared/" 2>>"$LOG"
		{
			printf 'MODE|defs\nCAR|%s\n' "$CAR"
			# The car's MAP first: a car in a group called "Shared" (Shared/WRX/) is still the car's
			if [ -n "$CAR" ] && [ -d "$FILES/TuneManager/$CAR/definitions" ]; then
				mkdir -p "$MNT/$CAR"
				cp -r "$FILES/TuneManager/$CAR/definitions"/. "$MNT/$CAR/" 2>>"$LOG"
				printf 'MAP|%s/|%s\n' "$CAR" "$FILES/TuneManager/$CAR/definitions"
			fi
			printf 'MAP|Shared/|%s\n' "$FILES/definitions"
			printf 'DEFAULT|%s\n' "$FILES/definitions"        # anything new at the top -> Shared
		} > "$STATE"
		WHAT="Shared definitions"
		[ -n "$CAR" ] && [ -d "$FILES/TuneManager/$CAR/definitions" ] && WHAT="Shared + car '$CAR' own definitions" ;;
	zip-send)
		cp "$2" "$MNT/" 2>>"$LOG"
		printf 'MODE|zip-send\n' > "$STATE"
		WHAT="zip $(basename "$2")" ;;
	zip-receive)
		printf 'MODE|zip-receive\n' > "$STATE"
		WHAT="empty drive for a zip" ;;
	esac
}

# ---------- off ----------
# Turn one drive off (if on) and finish its session (if any)
off_drive() {	# $1 = phone | defs ; prints a summary, returns 0 if there was something to do
	drive_vars "$1"
	[ -d "$G" ] || [ -f "$LIST" ] || return 1
	MODE="$(state_mode)"
	echo "OFF $1 ($MODE): starting" >> "$LOG"
	if [ -d "$G" ]; then
		echo "" > "$G/UDC" 2>>"$LOG"
		rm -f "$G/configs/c.1/mass_storage.0"
		rmdir "$G/configs/c.1/strings/0x409" "$G/configs/c.1" \
		      "$G/functions/mass_storage.0" "$G/strings/0x409" "$G" 2>>"$LOG"
		set_vbus 1
		for sw in /sys/class/udc/*/device/usb_role/*/role; do
			[ -e "$sw" ] && echo host > "$sw"
		done
	fi
	SUMMARY=""
	if [ -f "$LIST" ]; then
		if open_drive; then
			case "$MODE" in
				tuning|defs) sync_back ;;
				zip-receive) collect_zips ;;
				zip-send)    SUMMARY="nothing to save back" ;;
			esac
			rm -f "$LIST" "$STATE"
			sync
			umount "$MNT"
			echo "OFF $1: done ($SUMMARY)" >> "$LOG"
		else
			echo "OFF $1: could not open the drive image (nothing changed; next time retries)" >> "$LOG"
			OFF_ERROR="could not open the drive image"
			return 0
		fi
	fi
	OFF_DONE="$OFF_DONE${OFF_DONE:+; }$MODE: ${SUMMARY:-done}"
	return 0
}

card_on() { [ -x /usr/bin/usbgadget ] && [ "$(/usr/bin/usbgadget)" = "file_transfer" ]; }

off_all() {
	OFF_DONE=""; OFF_ERROR=""
	off_drive phone
	off_drive defs
	if card_on; then
		systemd-run --scope --collect -q /usr/bin/usbgadget disabled >/dev/null 2>&1 </dev/null
		echo "OFF card" >> "$LOG"
		OFF_DONE="$OFF_DONE${OFF_DONE:+; }card: off"
	fi
}

# ---------- on ----------
drive_on() {	# $1 = mode, $2 = zip (zip-send)
	case "$1" in defs) drive_vars defs ;; *) drive_vars phone ;; esac
	# Arch R's own USB modes (PC/MTP, network ...) use the port too
	if [ -x /usr/bin/usbgadget ]; then
		M="$(/usr/bin/usbgadget)"
		[ "$M" != disabled ] && /usr/bin/usbgadget disabled >>"$LOG" 2>&1 && echo "ON: switched Arch R mode '$M' off" >> "$LOG"
	fi
	if [ ! -f "$IMG" ]; then
		truncate -s ${DRIVE_MB}M "$IMG"
		mkfs.vfat -F 32 -n "$LABEL" "$IMG" >>"$LOG" 2>&1
	fi
	open_drive || { say "ERROR: could not open the drive image"; exit 1; }
	# Drive smaller than DRIVE_MB (made by an older version): make a new, bigger one
	HAVE_MB=$(( $(stat -c %s "$IMG") / 1048576 ))
	FREE_MB=$(df -m "$ST" | awk 'NR==2 {print $4}')
	if [ "$HAVE_MB" -lt "$DRIVE_MB" ] && [ "${FREE_MB:-0}" -gt $((DRIVE_MB + 200)) ]; then
		umount "$MNT"
		rm -f "$IMG"
		truncate -s ${DRIVE_MB}M "$IMG"
		mkfs.vfat -F 32 -n "$LABEL" "$IMG" >>"$LOG" 2>&1
		echo "ON: drive made bigger: ${HAVE_MB} MB -> ${DRIVE_MB} MB" >> "$LOG"
		open_drive || { say "ERROR: could not open the new drive image"; exit 1; }
	fi
	rm -rf "$MNT"/* "$MNT"/.[!.]* 2>/dev/null
	fill_drive "$1" "$2"
	drive_files > "$LIST"            # what was put there (OFF tells deletions from this)
	sync
	umount "$MNT"
	echo "ON $1: $WHAT, $(wc -l < "$LIST") files" >> "$LOG"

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
	for sw in /sys/class/udc/*/device/usb_role/*/role; do
		[ -e "$sw" ] && echo device > "$sw"
	done
	set_vbus 0
	ls /sys/class/udc | head -n 1 > "$G/UDC" 2>>"$LOG"
	say "OK: $LABEL drive on: $WHAT"
}

card_on_now() {
	[ -x /usr/bin/usbgadget ] || { say "ERROR: this Arch R has no usbgadget (R36S Data Transfer)"; exit 1; }
	systemd-run --scope --collect -q /usr/bin/usbgadget file_transfer >/dev/null 2>&1 </dev/null
	# Arch R turns it straight back off when a USB hub / adapter (OBD, Ethernet) is on the port
	sleep 3
	if card_on; then
		say "OK: R36S Data Transfer on"
	else
		say "ERROR: it did not turn on - unplug the USB hub / OBD / Ethernet adapter from the R36S and try again"
		exit 1
	fi
}

status() {
	drive_vars phone
	if [ -d "$G" ]; then state_mode; return; fi
	P_LEFT=; [ -f "$LIST" ] && P_LEFT=1
	drive_vars defs
	if [ -d "$G" ]; then echo defs; return; fi
	if card_on; then echo card; return; fi
	if [ -n "$P_LEFT" ] || [ -f "$LIST" ]; then echo leftover; return; fi
	echo off
}

echo "=== $(date)  $*" >> "$LOG"
case "$1" in
	on)
		case "$2" in
			tuning|defs|zip-receive) off_all; drive_on "$2" ;;
			zip-send)
				[ -f "$3" ] || { say "ERROR: zip not found: $3"; exit 1; }
				off_all; drive_on zip-send "$3" ;;
			card) off_all; card_on_now ;;
			*) say "ERROR: on what? tuning | defs | zip-send <zip> | zip-receive | card"; exit 1 ;;
		esac
		[ -n "$OFF_DONE" ] && report transfer "off first: $OFF_DONE"
		report transfer "on $2${WHAT:+: $WHAT}" ;;
	off|finish)
		off_all
		if [ -n "$OFF_ERROR" ]; then report transfer "ERROR: $OFF_ERROR"; say "ERROR: $OFF_ERROR"; exit 1; fi
		if [ -z "$OFF_DONE" ]; then
			[ "$1" = off ] && say "OK: nothing was on"
		else
			if [ "$1" = finish ]; then report transfer "finished one left on (power off / crash / SELECT + START): $OFF_DONE"
			else report transfer "off: $OFF_DONE"; fi
			say "OK: $OFF_DONE"
		fi ;;
	status) status ;;
	*) echo "usage: $0 on tuning|defs|zip-send <zip>|zip-receive|card | off | finish | status"; exit 1 ;;
esac
exit 0
