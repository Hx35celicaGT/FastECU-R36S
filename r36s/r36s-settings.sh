#!/bin/sh
# FastECU-R36S: unit settings shared by every launcher (FastECU, Tune Manager, Voryn) and by
# the boot service. Lives in FastECU-R36S/. The settings themselves are in
# FastECU-R36S/r36s-settings.txt (one "name=value" per line; the Settings screen writes it).
#
#   r36s-settings.sh get <name>            print the value (or its default)
#   r36s-settings.sh set <name> <value>    change one value
#   r36s-settings.sh cpu                   apply the CPU limit now
#   r36s-settings.sh boot                  everything that is applied at power-on (the boot service)
#   r36s-settings.sh install-boot          add the boot service (fastecu-r36s-boot.service, in
#                                          /storage/.config/system.d on Arch R: /etc is read-only)
#   r36s-settings.sh remove-boot           take it out again
#   r36s-settings.sh status                CPU limit now, boot service on / off, settings file
#   r36s-settings.sh qt-theme <app folder> the launchers: prints "qt5ct" when the dark look is on
#                                          (and writes its settings), nothing for the normal light look
#
# Settings (default):
#   cpu_khz=1008000       CPU held at this speed (min = max). 1008000 = the lockup fix of 2026-11-20.
#                         auto = Arch R's own (408 - 1416 MHz, the speed changes by itself).
#   pointer_speed=550     gamepad_mouse --speed (left stick pointer)
#   theme=light           light = Qt's normal look; dark = dark colours for FastECU, Tune Manager and
#                         Voryn (qt5ct, bundled in app/; colours only, same fonts and sizes). Used the
#                         next time an app starts.
#
# v1 2026-11-25
# v2 2026-11-25: boot service in /storage/.config/system.d (Arch R's place for your own services;
#                /etc/systemd/system is read-only there), enabled with a link in that folder
# v3 2026-11-30: theme=light|dark, qt-theme

SYS="${R36S_SYS:-/sys}"                          # tests point these somewhere else
# Where the boot service goes: Arch R's own folder for added services if it has one, else /etc
if [ -n "${R36S_UNITDIR:-}" ]; then
	UNITDIR="$R36S_UNITDIR"
elif [ -d /storage/.config/system.d ]; then
	UNITDIR=/storage/.config/system.d
else
	UNITDIR=/etc/systemd/system
fi
PKG="$(cd "$(dirname "$0")" && pwd)"            # FastECU-R36S
CONF="${R36S_SETTINGS:-$PKG/r36s-settings.txt}"
UNIT=fastecu-r36s-boot.service

default() {
	case "$1" in
		cpu_khz) echo 1008000 ;;
		pointer_speed) echo 550 ;;
		theme) echo light ;;
	esac
}

get() {	# $1 = name: the last "name=" line wins; a missing or empty value gives the default
	v=""
	[ -f "$CONF" ] && v="$(sed -n "s/^$1=//p" "$CONF" | tr -d '\r' | tail -n 1)"
	[ -n "$v" ] || v="$(default "$1")"
	echo "$v"
}

set_value() {	# $1 = name, $2 = value
	case "$1" in *[!a-z0-9_]*|"") echo "ERROR: bad name '$1'"; return 1 ;; esac
	case "$2" in *"
"*) echo "ERROR: value on more than one line"; return 1 ;; esac
	case "$1=$2" in
		cpu_khz=auto) ;;
		cpu_khz=*[!0-9]*|cpu_khz=) echo "ERROR: cpu_khz must be a speed in kHz (e.g. 1008000) or auto"; return 1 ;;
		pointer_speed=*[!0-9]*|pointer_speed=) echo "ERROR: pointer_speed must be a number"; return 1 ;;
		theme=light|theme=dark) ;;
		theme=*) echo "ERROR: theme must be light or dark"; return 1 ;;
	esac
	if [ ! -f "$CONF" ]; then
		printf '# FastECU-R36S unit settings (the Settings screen writes this file).\n# name=value, one per line. A missing line = the default.\n' > "$CONF"
	fi
	{ grep -v "^$1=" "$CONF" | tr -d '\r'; echo "$1=$2"; } > "$CONF.tmp" && mv -f "$CONF.tmp" "$CONF"
	sync
	echo "OK: $1=$2"
}

cpu() {	# hold every CPU policy at cpu_khz (min = max), or give the speed back to Arch R (auto)
	want="$(get cpu_khz)"
	n=0
	for p in "$SYS"/devices/system/cpu/cpufreq/policy*; do
		[ -f "$p/scaling_max_freq" ] || continue
		avail="$(cat "$p/scaling_available_frequencies" 2>/dev/null)"
		low=""; high=""
		for f in $avail; do
			{ [ -z "$low" ] || [ "$f" -lt "$low" ]; } && low=$f
			{ [ -z "$high" ] || [ "$f" -gt "$high" ]; } && high=$f
		done
		[ -n "$low" ] || low="$(cat "$p/cpuinfo_min_freq" 2>/dev/null)"
		[ -n "$high" ] || high="$(cat "$p/cpuinfo_max_freq" 2>/dev/null)"
		case "$want" in
			auto)
				# min down first, then max up (the kernel refuses min > max)
				echo "$low" > "$p/scaling_min_freq" 2>/dev/null
				echo "$high" > "$p/scaling_max_freq" 2>/dev/null
				;;
			*[!0-9]*|"")
				echo "ERROR: cpu_khz=$want is not a number or auto"; return 1 ;;
			*)
				# a speed this CPU doesn't have: the fastest one below it
				khz=""
				for f in $avail; do
					[ "$f" -le "$want" ] && { [ -z "$khz" ] || [ "$f" -gt "$khz" ]; } && khz=$f
				done
				[ -n "$khz" ] || khz="$low"
				# min to the bottom, max to the speed, then min up to it: works from any old setting
				echo "$low" > "$p/scaling_min_freq" 2>/dev/null
				echo "$khz" > "$p/scaling_max_freq" 2>/dev/null
				echo "$khz" > "$p/scaling_min_freq" 2>/dev/null
				;;
		esac
		n=$((n + 1))
	done
	[ "$n" -gt 0 ] || { echo "CPU: no cpufreq policies found (nothing changed)"; return 0; }
	p="$(ls -d "$SYS"/devices/system/cpu/cpufreq/policy* | head -n 1)"
	echo "CPU: $want -> now $(cat "$p/scaling_min_freq") - $(cat "$p/scaling_max_freq") kHz ($n policies)"
}
 
qt_theme() {	# $1 = app folder. Dark: write qt5ct's settings (colours only: no style, no fonts, so
	# nothing on the 640 x 480 screens moves) and print "qt5ct" for QT_QPA_PLATFORMTHEME.
	# Light, or qt5ct not bundled: print nothing (Qt's normal look, exactly as before).
	[ "$(get theme)" = dark ] || return 0
	[ -f "$1/plugins/platformthemes/libqt5ct.so" ] && [ -f "$1/qt5ct/dark.conf" ] || return 0
	dir="${XDG_CONFIG_HOME:-$HOME/.config}/qt5ct"
	mkdir -p "$dir" 2>/dev/null || return 0
	printf '[Appearance]\ncustom_palette=true\ncolor_scheme_path=%s\n' "$1/qt5ct/dark.conf" > "$dir/qt5ct.conf" 2>/dev/null || return 0
	echo qt5ct
}

boot() {
	echo "Boot settings $(date)"
	cpu
}

install_boot() {
	if ! ( touch "$UNITDIR/.fastecu-w" && rm -f "$UNITDIR/.fastecu-w" ) 2>/dev/null; then
		echo "ERROR: can't write $UNITDIR (read-only?). The launchers still apply the CPU limit."
		return 1
	fi
	rm -f /etc/systemd/system/multi-user.target.wants/$UNIT 2>/dev/null   # v1 leftovers, if any
	# The ports folder can be on a card that is mounted late (new Arch R): wait for the script up to 90 s
	cat > "$UNITDIR/$UNIT" <<EOF
[Unit]
Description=FastECU-R36S settings at power-on (CPU limit)
After=local-fs.target

[Service]
Type=oneshot
RemainAfterExit=yes
TimeoutStartSec=120
ExecStart=/bin/sh -c 'n=0; while [ ! -f "$PKG/r36s-settings.sh" ] && [ \$\$n -lt 45 ]; do sleep 2; n=\$\$((n+1)); done; exec /bin/sh "$PKG/r36s-settings.sh" boot'

[Install]
WantedBy=multi-user.target
EOF
	# Enabled = a link in <folder>/multi-user.target.wants/ (systemd reads .wants folders in every
	# unit folder, so this works where "systemctl enable" can't write to /etc)
	mkdir -p "$UNITDIR/multi-user.target.wants"
	ln -sfn "../$UNIT" "$UNITDIR/multi-user.target.wants/$UNIT"
	# Arch R starts its menu from archr.target: hang it there too (it still runs once per boot)
	if [ -n "${R36S_ARCHR_TARGET:-}" ] || { [ -z "${R36S_UNITDIR:-}" ] && systemctl cat archr.target >/dev/null 2>&1; }; then
		mkdir -p "$UNITDIR/archr.target.wants"
		ln -sfn "../$UNIT" "$UNITDIR/archr.target.wants/$UNIT"
	fi
	if [ -z "${R36S_UNITDIR:-}" ]; then
		systemctl daemon-reload
		systemctl start "$UNIT" || { echo "ERROR: $UNIT did not start (journalctl -u $UNIT)"; return 1; }
		echo "OK: $UNIT installed in $UNITDIR, $(systemctl is-enabled "$UNIT" 2>/dev/null), ran now: $(systemctl is-active "$UNIT" 2>/dev/null)"
	else
		echo "OK: $UNIT installed in $UNITDIR"
	fi
}

remove_boot() {
	rm -f "$UNITDIR/multi-user.target.wants/$UNIT" "$UNITDIR/archr.target.wants/$UNIT" "$UNITDIR/$UNIT"
	rmdir "$UNITDIR/multi-user.target.wants" "$UNITDIR/archr.target.wants" 2>/dev/null
	[ -z "${R36S_UNITDIR:-}" ] && systemctl daemon-reload
	echo "OK: $UNIT removed"
}

status() {
	p="$(ls -d "$SYS"/devices/system/cpu/cpufreq/policy* 2>/dev/null | head -n 1)"
	[ -n "$p" ] && echo "CPU now: $(cat "$p/scaling_min_freq") - $(cat "$p/scaling_max_freq") kHz (setting: $(get cpu_khz))"
	echo "Pointer speed: $(get pointer_speed)"
	echo "Theme: $(get theme)"
	if [ -f "$UNITDIR/$UNIT" ]; then
		if [ -z "${R36S_UNITDIR:-}" ]; then
			echo "Boot service: $(systemctl is-enabled "$UNIT" 2>/dev/null), last run: $(systemctl is-active "$UNIT" 2>/dev/null)"
		else
			echo "Boot service: installed in $UNITDIR, $([ -L "$UNITDIR/multi-user.target.wants/$UNIT" ] && echo enabled || echo "NOT enabled")"
		fi
	else
		echo "Boot service: not installed"
	fi
	if [ -f "$CONF" ]; then echo "Settings file: $CONF"; else echo "Settings file: $CONF (none yet: all defaults)"; fi
}

case "$1" in
	get) get "$2" ;;
	set) set_value "$2" "$3" ;;
	cpu) cpu ;;
	boot) boot ;;
	install-boot) install_boot ;;
	remove-boot) remove_boot ;;
	status) status ;;
	qt-theme) qt_theme "$2" ;;
	*) sed -n '2,26p' "$0"; exit 2 ;
esac
