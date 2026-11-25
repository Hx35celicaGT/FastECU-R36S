#!/bin/sh
# One time (2026-11-25): the three transfer entries leave the Ports menu; they are now in
# Tune Manager > Data Transfer. Run once on the R36S after copying fastecu-transfer.sh:
#     sh /storage/roms/ports/FastECU-R36S/remove-old-transfer-entries.sh
# - turns any transfer off and saves it back (fastecu-transfer.sh finish)
# - moves the old entry scripts to /storage/backup-transfer-entries/ (not deleted)
# - takes their lines out of the menu list (gamelist.xml, copy kept in the same backup)
# - restarts the menu (about 10 s)
PKG="$(cd "$(dirname "$0")" && pwd)"
PORTS="$(dirname "$PKG")"
BK=/storage/backup-transfer-entries
mkdir -p "$BK"

[ -f "$PKG/fastecu-transfer.sh" ] || { echo "fastecu-transfer.sh is not in $PKG yet: copy it first"; exit 1; }
sh "$PKG/fastecu-transfer.sh" finish

N=0
for f in "$PORTS"/FastECU-Phone-Transfer-*.sh "$PORTS"/FastECU-Defs-Transfer-*.sh "$PORTS"/FastECU-Data-Transfer-*.sh; do
	[ -e "$f" ] || continue
	mv "$f" "$BK/" && N=$((N + 1))
done
echo "Old entry scripts moved to $BK: $N"

if systemctl cat archr-launcher-session.service >/dev/null 2>&1; then
	MENU=archr-launcher-session.service
else
	MENU=essway.service
fi
G="$PORTS/gamelist.xml"
if [ -f "$G" ]; then
	systemctl stop "$MENU"           # the menu rewrites gamelist.xml when it closes: edit after that
	cp -p "$G" "$BK/gamelist.xml.bak"
	awk '
		/<game[ >]/ { inblk = 1; buf = "" }
		inblk { buf = buf $0 "\n"
			if (/<\/game>/) {
				if (buf !~ /FastECU-(Phone|Defs|Data)-Transfer-O(N|FF)\.sh/)
					printf "%s", buf
				inblk = 0 }
			next }
		{ print }' "$G" > "$G.tmp" && mv "$G.tmp" "$G"
	rm -f /storage/.config/emulationstation/gamelist_cache/* 2>/dev/null
	echo "Menu list: $(grep -c '<game' "$G") entries left (copy of the old one: $BK/gamelist.xml.bak)"
	systemctl start "$MENU"
fi
echo "Done: Data Transfer is in Tune Manager now."
