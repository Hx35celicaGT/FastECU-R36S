#!/bin/sh
# FastECU-R36S: device report (for troubleshooting). Lives in FastECU-R36S/.
# The launchers, Tune Manager and fastecu-transfer.sh call it; nothing in FastECU itself.
#
#   r36s-report.sh event <type> <text...>      one line in the history
#   r36s-report.sh start <app> [text]          <app> started (fastecu, voryn, tunemanager, settings, shutdown)
#   r36s-report.sh end <app> running|ended <code>
#                                              how it ended: "running" = the app was still running when the
#                                              launcher stopped waiting = SELECT + START; else its exit code
#   r36s-report.sh make <folder>               <folder>/R36S-report/: history, logs, device summary
#   r36s-report.sh show                        the last 40 history lines
#
# History: FastECU-R36S/R36S-report/history.log, one line per event, about the last 60 days:
#   2026-11-25 23:40:01  start      fastecu
#   2026-11-25 23:52:13  end        fastecu: quit after 12 min
# A power-on after the R36S went off without Shut Down is noted, and an app that was still
# running then is marked "NOT CLEAN" (power loss, empty battery, freeze).
# No personal files go in the report: no ROMs, car logs (CSV), notes or pictures; only the apps'
# own logs, this history, the device summary and the unit settings.
#
# v1 2026-11-25
# v1.1 2026-11-26: "On since" without uptime -s, card listed once, menu "stopped" note, network
#                  (MAC) addresses and USB serial numbers masked in the report's copies of the logs

PKG="$(cd "$(dirname "$0")" && pwd)"            # FastECU-R36S
DIR="${R36S_REPORT_DIR:-$PKG/R36S-report}"
HIST="$DIR/history.log"
if [ -d "$PKG/FastECU-Files" ]; then FILES="$PKG/FastECU-Files"; else FILES="$(dirname "$(dirname "$PKG")")/FastECU-Files"; fi
BOOT_ID_FILE="${R36S_BOOT_ID_FILE:-/proc/sys/kernel/random/boot_id}"
KEEP_DAYS=60
mkdir -p "$DIR" 2>/dev/null

now() { date '+%Y-%m-%d %H:%M:%S'; }

line() {	# $1 = type, rest = text
	t="$1"; shift
	printf '%s  %-10s %s\n' "$(now)" "$t" "$*" >> "$HIST"
}

trim() {	# keep about the last 60 days (and never more than 5000 lines)
	[ -f "$HIST" ] || return
	[ "$(wc -c < "$HIST")" -gt 300000 ] || return
	cut="$(date -d "-$KEEP_DAYS days" '+%Y-%m-%d' 2>/dev/null)"
	if [ -n "$cut" ]; then
		awk -v c="$cut" '$1 >= c' "$HIST" | tail -n 5000 > "$HIST.tmp"
	else
		tail -n 5000 "$HIST" > "$HIST.tmp"
	fi
	mv -f "$HIST.tmp" "$HIST"
}

minutes_since() {	# $1 = epoch seconds -> "12 min" / "2 h 5 min"
	[ -n "$1" ] || return
	m=$(( ($(date +%s) - $1) / 60 ))
	[ "$m" -ge 0 ] || return
	if [ "$m" -ge 60 ]; then echo "$((m / 60)) h $((m % 60)) min"; else echo "$m min"; fi
}

# First call after a power-on: note it, and close what was still running when it went off
boot_check() {
	B="$(cat "$BOOT_ID_FILE" 2>/dev/null)"
	[ -n "$B" ] || return
	LAST="$(cat "$DIR/boot-id" 2>/dev/null)"
	[ "$B" = "$LAST" ] && return
	echo "$B" > "$DIR/boot-id"
	cut_off=""
	for m in "$DIR"/running.*; do
		[ -f "$m" ] || continue
		app="${m##*/running.}"
		started="$(sed -n 's/^start=//p' "$m")"
		line end "$app: NOT CLEAN - still running when the R36S went off (power loss, empty battery or a freeze). Started $started"
		cut_off="$cut_off $app"
		rm -f "$m"
	done
	up="$(cut -d. -f1 /proc/uptime 2>/dev/null)"
	on_at="$(date -d "@$(( $(date +%s) - ${up:-0} ))" '+%Y-%m-%d %H:%M' 2>/dev/null)"
	if [ -z "$LAST" ]; then
		how="first time the history is kept"
	elif [ -n "$cut_off" ]; then
		how="it went off while running:$cut_off"
	elif tail -n 1 "$HIST" 2>/dev/null | grep -q '  shutdown '; then
		how="last time: Shut Down"
	else
		how="last time: no Shut Down (power button, battery, or a freeze in the menu)"
	fi
	line power-on "on since ${on_at:-?} ($how)"
}

app_start() {	# $1 = app, $2 = text
	boot_check
	m="$DIR/running.$1"
	if [ -f "$m" ]; then	# same power-on, its launcher is gone without an end line
		pid="$(sed -n 's/^pid=//p' "$m")"
		if [ -z "$pid" ] || ! kill -0 "$pid" 2>/dev/null; then
			line end "$1: stopped without an end line (launcher killed?)"
		fi
	fi
	printf 'start=%s\nepoch=%s\npid=%s\n' "$(now)" "$(date +%s)" "$PPID" > "$m"
	line start "$1${2:+ ($2)}"
	trim
}

app_end() {	# $1 = app, $2 = running | ended, $3 = exit code
	boot_check
	m="$DIR/running.$1"
	took="$(minutes_since "$(sed -n 's/^epoch=//p' "$m" 2>/dev/null)")"
	rm -f "$m"
	if [ "$2" = running ]; then
		how="SELECT + START (emergency exit)"
	else
		c="${3:-0}"
		case "$c" in
			0) how="quit" ;;
			*)	if [ "$c" -gt 128 ] 2>/dev/null; then
					s=$((c - 128))
					case "$s" in 6) n=" ABRT" ;; 9) n=" KILL" ;; 11) n=" SEGV" ;; 15) n=" TERM" ;; *) n="" ;; esac
					how="CRASH (signal $s$n)"
				else
					how="exit code $c"
				fi ;;
		esac
	fi
	line end "$1: $how${took:+ after $took}"
}

summary() {
	echo "FastECU-R36S device report"
	echo "Made:        $(now)"
	echo "Unit:        $(hostname 2>/dev/null)   board: $( { tr -d '\0' < /proc/device-tree/model; } 2>/dev/null)"
	echo "OS:          $(sed -n 's/^PRETTY_NAME=//p; s/^BUILD_ID=//p' /etc/os-release 2>/dev/null | tr -d '"' | tr '\n' ' ')"
	echo "Kernel:      $(uname -r)"
	m="$(systemctl is-active essway.service 2>/dev/null)"
	[ "$m" = active ] || m="$m (normal while Tune Manager or an app runs: the menu is stopped then)"
	echo "Menu:        $m"
	echo "FastECU-R36S version: $(cat "$PKG/VERSION.txt" 2>/dev/null)"
	up="$(cut -d. -f1 /proc/uptime 2>/dev/null)"
	echo "On since:    $(date -d "@$(( $(date +%s) - ${up:-0} ))" '+%Y-%m-%d %H:%M' 2>/dev/null)"
	echo
	echo "== Programs (size, date)"
	for f in FastECU flexctl tunemanager gamepad_mouse vtkbd; do
		[ -f "$PKG/app/$f" ] && echo "  $f: $(stat -c %s "$PKG/app/$f") bytes, $(date -r "$PKG/app/$f" '+%Y-%m-%d %H:%M')"
	done
	echo "  FastECU version file: $(cat "$PKG/app/fastecu-version.txt" 2>/dev/null)"
	echo
	echo "== Ports folder"
	ls -l --time-style='+%Y-%m-%d %H:%M' "$(dirname "$PKG")" 2>/dev/null | sed 's/^/  /'
	echo
	echo "== Cars (Tune Manager)"
	echo "  active: $(sed -n 's/^active=//p' "$FILES/TuneManager/tunemanager.ini" 2>/dev/null | tr -d '"\r')"
	for c in "$FILES"/TuneManager/*/car.ini; do [ -f "$c" ] && echo "  $(basename "$(dirname "$c")")"; done
	echo
	echo "== Unit settings (r36s-settings.txt)"
	sed 's/^/  /' "$PKG/r36s-settings.txt" 2>/dev/null | grep -v '^  #'
	echo
	echo "== Now"
	p=/sys/devices/system/cpu/cpufreq/policy0
	echo "  CPU: $(cat $p/scaling_min_freq 2>/dev/null) - $(cat $p/scaling_max_freq 2>/dev/null) kHz, $(cat $p/scaling_governor 2>/dev/null)"
	for b in /sys/class/power_supply/*/capacity; do [ -f "$b" ] && echo "  Battery: $(cat "$b")% $(cat "$(dirname "$b")/status" 2>/dev/null)" && break; done
	echo "  Volume: $(amixer sget Master 2>/dev/null | grep -o '\[[0-9]*%\]' | head -n 1)   brightness: $(cat /sys/class/backlight/*/brightness 2>/dev/null | head -n 1)"
	echo "  USB: $(/usr/bin/usbgadget 2>/dev/null)   transfer: $(sh "$PKG/fastecu-transfer.sh" status 2>/dev/null)"
	echo "  Memory: $(free -m 2>/dev/null | awk 'NR==2 {print $3 " MB used of " $2 " MB"}')"
	echo
	echo "== Free space"
	df -h "$PKG" /storage 2>/dev/null | awk 'NR == 1 || !seen[$1]++' | sed 's/^/  /'   # same card once
}

make_report() {	# $1 = folder: makes $1/R36S-report/
	[ -n "$1" ] || { echo "ERROR: make <folder>"; return 1; }
	boot_check
	R="$1/R36S-report"
	rm -rf "$R"
	mkdir -p "$R/logs" || { echo "ERROR: can't make $R"; return 1; }
	summary > "$R/summary.txt" 2>/dev/null
	[ -f "$HIST" ] && cp "$HIST" "$R/history.log"
	[ -f "$PKG/r36s-settings.txt" ] && cp "$PKG/r36s-settings.txt" "$R/logs/"
	add() {	# $1 = file, $2 = name in logs/, $3 = most bytes (the end of the file)
		[ -f "$1" ] && tail -c "$3" "$1" > "$R/logs/$2"
	}
		for a in fastecu tunemanager voryn programmanager; do
		add "$PKG/$a-debug.log" "$a-debug.log" 200000
		add "$PKG/$a-debug.log.old" "$a-debug.log.old" 120000
		add "$PKG/$a-start.log" "$a-start.log" 20000
	done
	add "$FILES/transfer.log" transfer.log 150000
	add "$FILES/phone-transfer.log" phone-transfer.log 50000
	n=0
	for s in $(ls -t "$PKG"/userdata/.config/FastECU/*/syslogs/* 2>/dev/null); do
		[ "$n" -lt 3 ] || break
		add "$s" "fastecu-syslog-$(basename "$s")" 150000
		n=$((n + 1))
	done
	if command -v journalctl >/dev/null; then
		journalctl -b -1 -n 300 --no-pager > "$R/logs/journal-before-this-power-on.txt" 2>&1
		journalctl -b -n 300 --no-pager > "$R/logs/journal-this-power-on.txt" 2>&1
	fi
	dmesg 2>/dev/null | tail -n 300 > "$R/logs/kernel-messages.txt"
	# Network (MAC) addresses and USB serial numbers identify hardware: masked in these copies only
	for f in "$R"/logs/*; do
		sed -i -E -e 's/([0-9A-Fa-f]{2}:){5}[0-9A-Fa-f]{2}/xx:xx:xx:xx:xx:xx/g' \
		          -e 's/(SerialNumber: ).*/\1(masked)/' "$f"
	done
	# about 2 MB at most (it zips to a few hundred KB)
	if [ "$(du -sk "$R" | cut -f1)" -gt 2048 ]; then
		for f in "$R"/logs/*; do tail -c 60000 "$f" > "$f.t" && mv -f "$f.t" "$f"; done
	fi
	echo "OK: $R ($(du -sk "$R" | cut -f1) KB, $(find "$R" -type f | wc -l) files)"
}

case "$1" in
	event) shift; [ -n "$1" ] || exit 0; boot_check; t="$1"; shift; line "$t" "$*"; trim ;;
	start) app_start "$2" "$3" ;;
	end)   app_end "$2" "$3" "$4" ;;
	make)  make_report "$2" ;;
	show)  boot_check; tail -n 40 "$HIST" 2>/dev/null ;;
	*) sed -n '2,20p' "$0"; exit 2 ;;
esac
exit 0
