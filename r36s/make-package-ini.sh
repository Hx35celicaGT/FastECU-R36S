#!/bin/bash
# FastECU-R36S: write package.ini for Program Manager (called by make-release.sh).
#   r36s/make-package-ini.sh <release folder> <commit>
# The release folder is the one that is zipped (launchers + FastECU-R36S/).
# package.ini lists every program (a "row" in Program Manager) with its files and their sha256.
# Program Manager compares those with the R36S: same = Up to date, different = Update.
# FastECU-Files (cars, logs, ROMs, definitions) is never listed, so it is never installed over.
# A file that fits no program stops the build, so nothing is left out by mistake.
# v1 2026-12-15

set -euo pipefail
OUT="${1:?release folder}"
COMMIT="${2:?commit}"
cd "$OUT"

# file -> program id
row_of() {
    case "$1" in
        package.ini|FastECU-R36S/FastECU-Files/*) echo skip ;;
        FastECU.sh|FastECU-R36S/app/FastECU) echo fastecu ;;
        TuneManager.sh|Settings.sh|ShutDown.sh|FastECU-R36S/app/tunemanager) echo tunemanager ;;
        FastECU-R36S/app/ecureader) echo ecureader ;;
        ProgramManager.sh|FastECU-R36S/app/progman) echo progman ;;
        Voryn.sh|FastECU-R36S/app/flexctl|FastECU-R36S/Voryn-source.tar.gz) echo voryn ;;
        RamHoleTool.sh|FastECU-R36S/app/ramholetool) echo ramhole ;;
        FastECU-R36S/*) echo system ;;
        *) echo unknown ;;
    esac
}

declare -A FILES=()
while IFS= read -r f; do
    f="${f#./}"
    r="$(row_of "$f")"
    [ "$r" = skip ] && continue
    [ "$r" = unknown ] && { echo "ERROR: $f fits no program in make-package-ini.sh" >&2; exit 1; }
    FILES[$r]+="$(sha256sum "$f" | cut -d' ' -f1)  $f"$'\n'
done < <(find . -type f | sort)

# id | name | core/addon | menu entries: path~name~sortname~description, more than one split by ^
ROWS=(
"system|System files|core|"
"fastecu|FastECU|core|FastECU.sh~FastECU~1 FastECU~Open, edit, log and flash tunes."
"tunemanager|Tune Manager|core|TuneManager.sh~Tune Manager~1t Tune Manager~Pick the car FastECU uses (its ROMs, logs, definitions, logging setup), read and add notes, open a tune in FastECU. Cars are made on the PC.^Settings.sh~Settings~8 Settings~Volume, screen brightness, menu music, pointer speed, time zone, CPU limit, device info.^ShutDown.sh~Shut Down~9 Shut Down~Turn the R36S off properly: a USB transfer that is still on is saved back first. Asks before it shuts down."
"ecureader|ecuReader|core|"
"progman|Program Manager|core|ProgramManager.sh~Program Manager~7 Program Manager~Install, update or remove the tuning programs from the Programs zip on a USB stick."
"voryn|Voryn|addon|Voryn.sh~Voryn~5 Voryn~Voryn."
"ramhole|RamHole Tool|addon|RamHoleTool.sh~RamHole Tool~6 RamHole Tool~Find free RAM in the ECU."
)

{
    echo "[package]"
    echo "kind=programs"
    echo "date=$(date '+%Y-%m-%d %H:%M')"
    echo "commit=$COMMIT"
    for line in "${ROWS[@]}"; do
        IFS='|' read -r id name kind menus <<< "$line"
        [ -n "${FILES[$id]:-}" ] || continue        # e.g. no Voryn build: no Voryn row
        echo
        echo "[program $id]"
        echo "name=$name"
        echo "kind=$kind"
        if [ -n "$menus" ]; then
            IFS='^' read -ra M <<< "$menus"
            for m in "${M[@]}"; do echo "menu=${m//\~/|}"; done
        fi
        printf '%s' "${FILES[$id]}"
    done
} > package.ini

for id in "${!FILES[@]}"; do
    echo "  package.ini: $id $(printf '%s' "${FILES[$id]}" | grep -c .) files"
done
