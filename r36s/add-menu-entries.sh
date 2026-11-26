#!/bin/sh
# FastECU-R36S: put "Settings" and "Shut Down" at the bottom of the Ports menu (run once).
# Lives in FastECU-R36S/. Adds them to ports/gamelist.xml if they aren't there yet, then
# restarts the menu. Safe to run again (does nothing the second time).
#   sh /storage/roms/ports/FastECU-R36S/add-menu-entries.sh
# v1 2026-11-25

PKG="$(cd "$(dirname "$0")" && pwd)"
PORTS="$(dirname "$PKG")"
G="${GAMELIST:-$PORTS/gamelist.xml}"
[ -f "$G" ] || printf '<?xml version="1.0"?>\n<gameList>\n</gameList>\n' > "$G"
grep -q "</gameList>" "$G" || { echo "ERROR: $G has no </gameList> line, not changed"; exit 1; }
cp -p "$G" "$G.before-settings"

add() {	# $1 = script, $2 = name, $3 = sort name, $4 = description
	if grep -q "<path>./$1</path>" "$G"; then
		echo "already in the menu: $2"
		return
	fi
	B="\t<game>\n\t\t<path>./$1</path>\n\t\t<name>$2</name>\n\t\t<sortname>$3</sortname>\n\t\t<desc>$4</desc>\n\t</game>\n"
	awk -v b="$B" '/<\/gameList>/ { printf "%s", b } { print }' "$G" > "$G.tmp" && mv "$G.tmp" "$G"
	echo "added: $2"
}
add Settings.sh "Settings" "8 Settings" \
	"Volume, screen brightness, menu music, pointer speed, time zone, CPU limit, device info."
add ShutDown.sh "Shut Down" "9 Shut Down" \
	"Turn the R36S off properly: a USB transfer that is still on is saved back first. Asks before it shuts down."
chmod +x "$PORTS/Settings.sh" "$PORTS/ShutDown.sh" 2>/dev/null
echo "entries: $(grep -c "<game>" "$G")"

[ -n "${GAMELIST:-}" ] && exit 0      # test run: leave the menu alone
rm -f /storage/.config/emulationstation/gamelist_cache/* 2>/dev/null
if systemctl cat archr-launcher-session.service >/dev/null 2>&1; then
	MENU=archr-launcher-session.service
else
	MENU=essway.service
fi
systemctl restart "$MENU"
echo "Done (menu restarted)"
