#!/bin/bash
#
# Update the Archicast discs on a GDEMU SD card (openMenu layout).
#
# Finds the card (a volume with "dreamcast" in its name), works out which
# game folders hold a 3.11 or 3.71 Archicast disc, builds only those, and
# copies the new CDI over the old one in the same folder. Folders stay where
# they are, so openMenu's list needs no rebuild. Discs that aren't already on
# the card are not added, and everything else on the card is left alone.
# macOS only.
#
#   scripts/update-sd.sh                 find the card, show the plan, ask, build, update
#   scripts/update-sd.sh -n              show which discs are on the card and stop
#   scripts/update-sd.sh -y /Volumes/DC  no questions, this card
#
set -euo pipefail
root=$(cd -- "$(dirname -- "$0")/.." && pwd)
cd "$root"
PART=.disc.cdi.update-sd

usage() {
    cat <<EOF
Usage: scripts/update-sd.sh [-n] [-y] [-s] [-a on|off] [/Volumes/CARD]

Rebuilds the Archicast CD images already on a GDEMU/openMenu SD card
(3.11 with scripts/build-dc.sh, 3.71 with scripts/build-dc37.sh) and
copies them over the old ones.

  -n        dry run: show what's on the card, build and change nothing
  -y        don't ask before building and updating
  -s        pass --skip-gen to the builds (reuse the recompiled ROMs)
  -a on|off pass --include-archive-software to the builds (default on)
  -e        don't eject the card afterwards
  -h        show this help

Without a path, the card is the mounted volume with "dreamcast" in its name.
EOF
}

die() { printf 'error: %s\n' "$*" >&2; exit 1; }

dry_run=0 assume_yes=0 skip_gen=0 archive=on eject=1
while getopts "nysa:eh" opt; do
    case $opt in
        n) dry_run=1 ;;
        y) assume_yes=1 ;;
        s) skip_gen=1 ;;
        a) archive=$OPTARG ;;
        e) eject=0 ;;
        h) usage; exit 0 ;;
        *) usage >&2; exit 2 ;;
    esac
done
shift $((OPTIND - 1))
[ "$#" -le 1 ] || { usage >&2; exit 2; }
case $archive in on|off) ;; *) die "-a takes on or off" ;; esac
[ "$(uname -s)" = Darwin ] || die "this script is for macOS"

interactive=0
[ -t 0 ] && [ "$assume_yes" -eq 0 ] && interactive=1

ask() {  # ask "question" -> 0 for yes (the default)
    local reply
    [ "$interactive" -eq 1 ] || return 0
    read -r -p "$1 [Y/n] " reply
    case $reply in [nN]*) return 1 ;; *) return 0 ;; esac
}

# --- Find the card -----------------------------------------------------------

card=${1:-}
if [ -z "$card" ]; then
    shopt -s nocasematch
    candidates=()
    for volume in /Volumes/*/; do
        volume=${volume%/}
        [[ $(basename "$volume") == *dreamcast* ]] && candidates+=("$volume")
    done
    shopt -u nocasematch
    case ${#candidates[@]} in
        0) die "no mounted volume has \"dreamcast\" in its name. Pass the card's path, e.g. scripts/update-sd.sh /Volumes/SDCARD" ;;
        1) card=${candidates[0]} ;;
        *)
            [ "$interactive" -eq 1 ] || die "several cards found (${candidates[*]}); pass the one to update"
            echo "Several cards found:"
            select card in "${candidates[@]}"; do [ -n "$card" ] && break; done
            ;;
    esac
fi
card=${card%/}
[ -d "$card" ] || die "$card is not a directory"
[ "$dry_run" -eq 1 ] || [ -w "$card" ] || die "$card is read-only (is the card's lock switch on?)"

cleanup() { find "$card" -maxdepth 2 -name "$PART" -delete 2>/dev/null || true; }
trap cleanup EXIT
trap 'echo; echo "Interrupted; discs that were not finished keep their old version."; exit 130' INT TERM

# --- Which discs are on the card ---------------------------------------------

# IP.BIN fields of a CDI: "title|date". mkdcdisc puts IP.BIN a megabyte or so
# in, after the audio session, so only the start of the file is read.
ipbin() {
    python3 -I - "$1" <<'EOF'
import sys
with open(sys.argv[1], 'rb') as f:
    data = f.read(64 << 20)
i = data.find(b'SEGA SEGAKATANA')
if i >= 0:
    title = data[i + 0x80:i + 0x100].decode('ascii', 'replace').strip()
    date = data[i + 0x50:i + 0x58].decode('ascii', 'replace')
    print(f'{title}|{date}')
EOF
}

norm() { printf '%s' "$1" | tr '[:upper:]' '[:lower:]' | tr -cd '[:alnum:]'; }

# A disc's title (IP.BIN, else the card manager's name.txt) -> 311, 371 or nothing.
# DreamRISC and 3.70 are older names for the same builds.
which_build() {
    case $(norm "$1") in
        archicast|dreamrisc|archicast311) echo 311 ;;
        archicast371|archicast370) echo 371 ;;
    esac
}

# folder|build|title for each card folder holding one of our discs.
matches=()
for dir in "$card"/*/; do
    dir=${dir%/}
    [ -f "$dir/disc.cdi" ] || continue
    title=$(ipbin "$dir/disc.cdi" | cut -d'|' -f1)
    build=$(which_build "$title")
    if [ -z "$build" ]; then
        for f in name.txt title.txt; do
            if [ -f "$dir/$f" ]; then
                title=$(head -n 1 "$dir/$f" | tr -d '\r')
                build=$(which_build "$title")
                break
            fi
        done
    fi
    [ -n "$build" ] && matches+=("$(basename "$dir")|$build|$title")
done

if [ "${#matches[@]}" -eq 0 ]; then
    echo "No Archicast discs found on $card; nothing to update."
    exit 0
fi

want311=0 want371=0
echo "Archicast discs on $card:"
for m in "${matches[@]}"; do
    IFS='|' read -r folder build title <<< "$m"
    printf '  %-4s %-24s RISC OS %s\n' "$folder" "$title" "${build:0:1}.${build:1}"
    [ "$build" = 311 ] && want311=1
    [ "$build" = 371 ] && want371=1
done
echo

builds=()
[ "$want311" -eq 1 ] && builds+=(311)
[ "$want371" -eq 1 ] && builds+=(371)
if [ "$dry_run" -eq 1 ]; then
    names=()
    for b in "${builds[@]}"; do names+=("${b:0:1}.${b:1}"); done
    echo "Dry run: would build RISC OS ${names[*]} and copy to ${#matches[@]} folder(s)."
    exit 0
fi
ask "Build and update ${#matches[@]} disc(s)?" || exit 0

# --- Build -------------------------------------------------------------------

args=(--include-archive-software "$archive")
[ "$skip_gen" -eq 1 ] && args+=(--skip-gen)

cdi_for() {
    case $1 in
        311) echo "${DC_CDI_311:-dist/Archicast.cdi}" ;;
        371) echo "${DC_CDI_371:-dist/Archicast-371.cdi}" ;;
    esac
}

for b in "${builds[@]}"; do
    start=$SECONDS
    echo "Building RISC OS ${b:0:1}.${b:1} ..."
    script=scripts/build-dc.sh
    [ "$b" = 371 ] && script=scripts/build-dc37.sh
    DC_CDI=$(cdi_for "$b") "$script" "${args[@]}" || die "the ${b:0:1}.${b:1} build failed; the card is unchanged"
    echo "Built $(cdi_for "$b") in $((SECONDS - start))s"
    echo
done

# --- Copy --------------------------------------------------------------------

failed=0
for m in "${matches[@]}"; do
    IFS='|' read -r folder build title <<< "$m"
    file=$(cdi_for "$build")
    dest="$card/$folder"
    if cmp -s "$file" "$dest/disc.cdi"; then
        echo "  = $title ($folder) already the latest"
        continue
    fi
    start=$SECONDS
    mb=$(( $(stat -f %z "$file") / 1048576 ))
    # Copy beside the old disc, then rename over it: an interrupted copy
    # leaves the old disc playable rather than half a new one.
    if ! cp -X "$file" "$dest/$PART" || ! mv -f "$dest/$PART" "$dest/disc.cdi"; then
        rm -f "$dest/$PART"
        echo "  ✗ $title: copy to $folder failed (card full or removed?)"
        failed=1
        continue
    fi
    # Keep the card manager's date.txt in step with the new disc.
    date=$(ipbin "$file" | cut -d'|' -f2)
    [[ $date =~ ^[0-9]{8}$ ]] && [ -f "$dest/date.txt" ] && printf '%s' "$date" > "$dest/date.txt"
    echo "  ✓ $title → $folder (${mb} MB, $((SECONDS - start))s)"
done
sync

echo
if [ "$failed" -ne 0 ]; then
    echo "Some discs didn't update; run the script again with -s to retry without recompiling."
    exit 1
fi
if [ "$eject" -eq 0 ]; then
    echo "Done."
elif diskutil eject "$card" >/dev/null 2>&1; then
    echo "Done. Card ejected; safe to remove."
else
    echo "Done, but $card couldn't be ejected (is a window or app using it?). Eject it before removing it."
fi
