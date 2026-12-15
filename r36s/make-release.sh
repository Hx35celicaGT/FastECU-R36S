#!/bin/bash
# FastECU-R36S: make a tester release zip.
#
# Run on your Linux PC after building FastECU in the aarch64 chroot.
# It copies the built program plus every library it needs (taken from the
# chroot, so they match the build exactly), the license texts for all of
# them, and the matching source code, into one zip that works offline.
#
#   r36s/make-release.sh                 make dist/FastECU-R36S-<version>.zip
#   r36s/make-release.sh v0.2            use "v0.2" as the version
#   ALLOW_DIRTY=1 r36s/make-release.sh   allow uncommitted changes (test builds only)
#
# Settings (environment variables):
#   CHROOT   chroot folder            (default: ~/r36s-chroot)
#   APP      FastECU folder in chroot (default: /root/FastECU)
#   TM       Tune Manager program in the chroot  (default: /root/tunemanager/build/tunemanager)
#   VORYN    Voryn program in the chroot         (default: /root/FlexCtl/flexctl)
#   VORYN_SRC  Voryn source folder on the PC, packed into the zip (default: ~/FlexCtl-pc)
#   PLUGINS  Qt plugin folders to include, relative to /usr/lib/qt/plugins
#
# The zip holds the Ports-menu launchers (FastECU, Tune Manager, Voryn, Settings, Shut Down) and
# FastECU-R36S/ with the programs, libraries, transfer / settings / report scripts and wait screens.
# v2 2026-11-28: Tune Manager, Voryn, vtkbd, fastecu-transfer.sh, Settings / Shut Down, report;
#                the old one-button transfer scripts are gone (transfers live in Tune Manager).
# v3 2026-11-30: qt5ct plugins + dark colour set (Settings > Theme: Light / Dark), if in the chroot.
# v4 2026-12-15: Programs zip for Program Manager: ecuReader, RamHole Tool, Program Manager (static
#                progman + ProgramManager.sh) and package.ini (r36s/make-package-ini.sh).
#
# Needs on the PC: sudo, zip, git. Needs in the chroot: pacman, ldd.

set -euo pipefail

CHROOT="${CHROOT:-$HOME/r36s-chroot}"
APP="${APP:-/root/FastECU}"
TM="${TM:-/root/tunemanager/build/tunemanager}"
VORYN="${VORYN:-/root/FlexCtl/flexctl}"
VORYN_SRC="${VORYN_SRC:-$HOME/FlexCtl-pc}"
ECUREADER="${ECUREADER:-/root/ecureader/build/ecureader}"
RAMHOLE="${RAMHOLE:-/root/ramholetool/build/ramholetool}"
PLUGINS="${PLUGINS:-platforms imageformats egldeviceintegrations generic platforminputcontexts}"
QT_PLUGIN_DIR=/usr/lib/qt/plugins

REPO="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$REPO"

die() { echo "ERROR: $*" >&2; exit 1; }
in_chroot() { sudo chroot "$CHROOT" "$@"; }

# ---------- checks ----------
command -v zip >/dev/null || die "zip is not installed on the PC"
[ -x "$CHROOT$APP/FastECU" ] || die "no built program at $CHROOT$APP/FastECU (build it first)"
[ -x "$CHROOT$TM" ] || die "no Tune Manager at $CHROOT$TM (build it in the chroot first, see TuneManager-Part4 steps)"
[ -x "$CHROOT$VORYN" ] || echo "WARNING: no Voryn at $CHROOT$VORYN - the zip will have no Voryn"
[ -x "$CHROOT$ECUREADER" ] || die "no ecuReader at $CHROOT$ECUREADER (build it in the chroot first)"
[ -x "$CHROOT$RAMHOLE" ] || echo "WARNING: no RamHole Tool at $CHROOT$RAMHOLE - the zip will have no RamHole Tool"
for f in r36s/progman/progman.cpp r36s/ProgramManager.sh r36s/make-package-ini.sh; do
    [ -f "$REPO/$f" ] || die "missing $f"
    done
in_chroot /bin/true 2>/dev/null || die "cannot enter the chroot at $CHROOT (is qemu-user-static / binfmt set up?)"

if [ -n "$(git status --porcelain --untracked-files=no)" ] && [ "${ALLOW_DIRTY:-0}" != 1 ]; then
    die "uncommitted changes in $REPO. Commit them first, so the source in the zip matches the program.
       (For a private test build only: ALLOW_DIRTY=1 $0)"
fi

VERSION="${1:-$(git describe --tags --always --dirty)}"
NAME="FastECU-R36S-$VERSION"
DIST="$REPO/dist"
OUT="$DIST/$NAME"
PKG="$OUT/FastECU-R36S"          # the folder testers copy to the card

echo "Making $NAME"
rm -rf "$OUT" "$DIST/$NAME.zip"
mkdir -p "$PKG/app/lib" "$PKG/app/plugins" "$PKG/FastECU-Files" "$PKG/THIRD_PARTY/licenses"

# ---------- program and Qt plugins ----------
cp "$CHROOT$APP/FastECU" "$PKG/app/FastECU"
ELF_FILES=("$APP/FastECU")      # paths inside the chroot, for ldd

# Gamepad -> mouse/keyboard helper (the buttons don't work without it).
# Built here from r36s/gamepad_mouse, so it always matches the source in the zip.
GAMEPAD=/tmp/fastecu-gamepad_mouse
sudo cp "$REPO/r36s/gamepad_mouse/gamepad_mouse.cpp" "$CHROOT/tmp/fastecu-gamepad_mouse.cpp"
in_chroot g++ -O2 -std=c++17 -o "$GAMEPAD" /tmp/fastecu-gamepad_mouse.cpp \
    || die "gamepad_mouse did not compile in the chroot"
cp "$CHROOT$GAMEPAD" "$PKG/app/gamepad_mouse"
ELF_FILES+=("$GAMEPAD")

# Console keyboard switch (no button-press text between screens), built the same way
VTKBD=/tmp/fastecu-vtkbd
sudo cp "$REPO/r36s/vtkbd/vtkbd.c" "$CHROOT/tmp/fastecu-vtkbd.c"
in_chroot gcc -O2 -o "$VTKBD" /tmp/fastecu-vtkbd.c || die "vtkbd did not compile in the chroot"
cp "$CHROOT$VTKBD" "$PKG/app/vtkbd"
ELF_FILES+=("$VTKBD")

# Tune Manager (needed: car projects, Data Transfer, Settings) and Voryn (optional)
cp "$CHROOT$TM" "$PKG/app/tunemanager"
ELF_FILES+=("$TM")
if [ -x "$CHROOT$VORYN" ]; then
    cp "$CHROOT$VORYN" "$PKG/app/flexctl"
    ELF_FILES+=("$VORYN")
fi
# ecuReader (Tune Manager's Read ECU / Build Tune Report) and RamHole Tool (add-on)
cp "$CHROOT$ECUREADER" "$PKG/app/ecureader"
ELF_FILES+=("$ECUREADER")
if [ -x "$CHROOT$RAMHOLE" ]; then
    cp "$CHROOT$RAMHOLE" "$PKG/app/ramholetool"
    ELF_FILES+=("$RAMHOLE")
fi
 
# Program Manager: built STATIC here from r36s/progman, so it never needs the bundled
# libraries (that is why it is not in ELF_FILES) and a bad update can't break it
PROGMAN=/tmp/fastecu-progman
sudo cp "$REPO/r36s/progman/progman.cpp" "$CHROOT/tmp/fastecu-progman.cpp"
in_chroot g++ -O2 -std=c++17 -static -o "$PROGMAN" /tmp/fastecu-progman.cpp \
    || die "progman did not compile in the chroot"
cp "$CHROOT$PROGMAN" "$PKG/app/progman"

for dir in $PLUGINS; do
    src="$CHROOT$QT_PLUGIN_DIR/$dir"
    [ -d "$src" ] || { echo "  (no Qt plugin folder $dir, skipped)"; continue; }
    mkdir -p "$PKG/app/plugins/$dir"
    for so in "$src"/*.so; do
        [ -e "$so" ] || continue
        cp "$so" "$PKG/app/plugins/$dir/"
        ELF_FILES+=("$QT_PLUGIN_DIR/$dir/$(basename "$so")")
    done
done
 
# Dark look (Settings > Theme): qt5ct's two plugins by name (the platformthemes / styles folders
# can also hold Qt's GTK plugin, which would pull in all of GTK) and its dark colour set.
# Optional: without qt5ct in the chroot (pacman -S qt5ct) the release is light only.
for so in platformthemes/libqt5ct.so styles/libqt5ct-style.so; do
    if [ -f "$CHROOT$QT_PLUGIN_DIR/$so" ]; then
        mkdir -p "$PKG/app/plugins/$(dirname "$so")"
        cp "$CHROOT$QT_PLUGIN_DIR/$so" "$PKG/app/plugins/$so"
        ELF_FILES+=("$QT_PLUGIN_DIR/$so")
    else
        echo "  (no $so in the chroot: no dark look in this release - pacman -S qt5ct)"
    fi
done
if [ -f "$CHROOT/usr/share/qt5ct/colors/darker.conf" ]; then
    mkdir -p "$PKG/app/qt5ct"
    cp "$CHROOT/usr/share/qt5ct/colors/darker.conf" "$PKG/app/qt5ct/dark.conf"
fi

# ---------- every library those files need ----------
# ldd runs inside the chroot. Libraries are stored under the name the program
# asks for (e.g. libQt5Core.so.5) with symlinks resolved, because exFAT/FAT
# card partitions cannot hold symlinks.
declare -A LIBS=()
for f in "${ELF_FILES[@]}"; do
    while read -r soname path; do
        LIBS["$soname"]="$path"
    done < <(in_chroot ldd "$f" 2>/dev/null | awk '$2 == "=>" && $3 ~ /^\// && $1 !~ /^\// {print $1, $3}')
done

LOADER_NAME="${LOADER_NAME:-ld-linux-aarch64}"   # only changed for testing on a PC
LOADER=$(in_chroot ldd "$APP/FastECU" | awk -v n="$LOADER_NAME" 'index($1, n) {print ($2 == "=>" && $3 ~ /^\//) ? $3 : $1}')
[ -n "$LOADER" ] || die "could not find the program loader ($LOADER_NAME) in ldd output"

for soname in "${!LIBS[@]}"; do
    cp -L "$CHROOT${LIBS[$soname]}" "$PKG/app/lib/$soname"
done
cp -L "$CHROOT$LOADER" "$PKG/app/lib/ld-linux-aarch64.so.1"
echo "  ${#LIBS[@]} libraries + loader bundled"

# ---------- licenses for everything bundled ----------
# Ask pacman which package each bundled file came from, then copy that
# package's license files and record its exact version.
{
    echo "$LOADER"
    printf '%s\n' "${LIBS[@]}"
    for f in "${ELF_FILES[@]:1}"; do echo "$f"; done   # Qt plugins (FastECU itself is not a package)
} | sort -u > "$OUT/.owned-files"

sudo cp "$OUT/.owned-files" "$CHROOT/tmp/fastecu-owned-files"
in_chroot sh -c 'while read -r f; do pacman -Qqo "$f" 2>/dev/null; done < /tmp/fastecu-owned-files' \
    | sort -u > "$OUT/.packages"
sudo rm -f "$CHROOT/tmp/fastecu-owned-files"

{
    echo "Third-party software bundled in FastECU-R36S $VERSION"
    echo "All of it was taken unmodified from Arch Linux ARM (aarch64) packages."
    echo
    printf '%-28s %-24s %s\n' "PACKAGE" "VERSION" "LICENSE"
    while read -r pkg; do
        ver=$(in_chroot pacman -Q "$pkg" | awk '{print $2}')
        lic=$(in_chroot pacman -Qi "$pkg" | awk -F': ' '/^Licenses/ {print $2}')
        printf '%-28s %-24s %s\n' "$pkg" "$ver" "$lic"
        if [ -d "$CHROOT/usr/share/licenses/$pkg" ]; then
            mkdir -p "$PKG/THIRD_PARTY/licenses/$pkg"
            cp -rL "$CHROOT/usr/share/licenses/$pkg/." "$PKG/THIRD_PARTY/licenses/$pkg/"
        fi
    done < "$OUT/.packages"
} > "$PKG/THIRD_PARTY/PACKAGES.txt"

# Full texts of the common licenses (Arch keeps these in one shared place)
for d in spdx common; do
    for lic in GPL-3.0-only GPL-3.0-or-later LGPL-3.0-only LGPL-3.0-or-later LGPL-2.1-or-later GPL3 LGPL3 LGPL2.1; do
        for ext in .txt "/license.txt" ""; do
            src="$CHROOT/usr/share/licenses/$d/$lic$ext"
            if [ -f "$src" ]; then
                cp -L "$src" "$PKG/THIRD_PARTY/licenses/$lic.txt"
                break
            fi
        done
    done
done
cp "$REPO/r36s/THIRD_PARTY-SOURCES.txt" "$PKG/THIRD_PARTY/SOURCES.txt"
echo "  licenses for $(wc -l < "$OUT/.packages") packages"

# ---------- FastECU's own files ----------
cp "$REPO/LICENSE" "$PKG/LICENSE.txt"
cp "$REPO/CHANGES-R36S.md" "$PKG/CHANGES-R36S.md"
cp "$REPO/r36s/README.txt" "$PKG/README.txt"
# Ports-menu launchers (next to FastECU-R36S/)
LAUNCHERS="FastECU.sh TuneManager.sh Settings.sh ShutDown.sh ProgramManager.sh"
[ -x "$CHROOT$VORYN" ] && LAUNCHERS="$LAUNCHERS Voryn.sh"
for s in $LAUNCHERS; do
    sed 's/\r$//' "$REPO/r36s/$s" > "$OUT/$s"
    chmod +x "$OUT/$s"
done
# RamHole Tool's launcher lives with its source
if [ -x "$CHROOT$RAMHOLE" ]; then
    sed 's/\r$//' "$REPO/ramholetool/RamHoleTool.sh" > "$OUT/RamHoleTool.sh"
    chmod +x "$OUT/RamHoleTool.sh"
    LAUNCHERS="$LAUNCHERS RamHoleTool.sh"
fi
# Helper scripts the launchers look for in FastECU-R36S/
for s in fastecu-transfer.sh r36s-settings.sh r36s-report.sh add-menu-entries.sh remove-old-transfer-entries.sh; do
    sed 's/\r$//' "$REPO/r36s/$s" > "$PKG/$s"
done
# Wait screens (FastECU-R36S/wait/*.fb, test sound) when the repo has them
[ -d "$REPO/r36s/wait" ] && cp -r "$REPO/r36s/wait" "$PKG/wait"
# Voryn's source next to its program (it is not in this repo)
if [ -x "$CHROOT$VORYN" ] && [ -d "$VORYN_SRC" ]; then
    tar czf "$PKG/Voryn-source.tar.gz" -C "$(dirname "$VORYN_SRC")" \
        --exclude='*.o' --exclude='moc_*' --exclude='build*' --exclude='.git' "$(basename "$VORYN_SRC")"
fi
cp "$REPO/r36s/fastecu.cfg.template" "$PKG/app/fastecu.cfg.template"
# FastECU keeps its settings in a folder named after its version
FASTECU_VERSION=$(sed -n 's/.*software_version = "\([^"]*\)".*/\1/p' "$REPO/file_actions.h" | head -1)
[ -n "$FASTECU_VERSION" ] || die "could not read software_version from file_actions.h"
echo "$FASTECU_VERSION" > "$PKG/app/fastecu-version.txt"
if [ -d "$REPO/r36s/FastECU-Files" ]; then
    cp -r "$REPO/r36s/FastECU-Files/." "$PKG/FastECU-Files/"
fi

# Source code for exactly this build (GPLv3 section 6). Inside the zip, so
# every copy that gets passed around carries its own source.
git archive --format=tar.gz --prefix="$NAME-source/" -o "$PKG/$NAME-source.tar.gz" HEAD
if [ -n "$(git status --porcelain --untracked-files=no)" ]; then
    # ALLOW_DIRTY build: add the uncommitted changes too
    git diff HEAD > "$PKG/uncommitted-changes.patch"
fi

echo "$VERSION" > "$PKG/VERSION.txt"
rm -f "$OUT/.owned-files" "$OUT/.packages"
sudo rm -f "$CHROOT$GAMEPAD" "$CHROOT/tmp/fastecu-gamepad_mouse.cpp" "$CHROOT$VTKBD" "$CHROOT/tmp/fastecu-vtkbd.c"
sudo rm -f "$CHROOT$PROGMAN" "$CHROOT/tmp/fastecu-progman.cpp"

# ---------- zip ----------
# Every program in the zip must be an R36S (ARM aarch64) build: a PC build can't start there
for f in FastECU tunemanager ecureader progman flexctl ramholetool gamepad_mouse vtkbd; do
    [ -f "$PKG/app/$f" ] || continue
    file "$PKG/app/$f" | grep -q 'ARM aarch64' \
        || die "app/$f is not an R36S build (ARM aarch64): $(file -b "$PKG/app/$f" | cut -d, -f1-2)"
done
# package.ini: every program with its files + sha256, for Program Manager
COMMIT="$(git rev-parse --short HEAD)"
[ -n "$(git status --porcelain --untracked-files=no)" ] && COMMIT="$COMMIT-dirty"
bash "$REPO/r36s/make-package-ini.sh" "$OUT" "$COMMIT" || die "package.ini could not be made"
(cd "$OUT" && zip -qr9 "$DIST/$NAME.zip" package.ini $LAUNCHERS FastECU-R36S)
(cd "$DIST" && sha256sum "$NAME.zip" > "$NAME.zip.sha256")

echo
echo "Done: dist/$NAME.zip ($(du -h "$DIST/$NAME.zip" | cut -f1))"
echo "      dist/$NAME.zip.sha256"
echo "Upload both to a GitHub release."
echo "Program Manager: copy dist/$NAME.zip to the top of a USB stick (any file name works)."
echo "On a unit: unzip into the ports folder, then once: sh FastECU-R36S/add-menu-entries.sh"
echo "(a unit that had the old transfer entries: also sh FastECU-R36S/remove-old-transfer-entries.sh)"
