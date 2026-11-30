#!/bin/bash
# RISC OS 3.71 for the Dreamcast: trace a boot and the sessions under tests/rpc
# on the Mac, recompile what they ran, and build the ELF and CDI. The 3.11 build
# is scripts/build-dc.sh.
#   scripts/build-dc37.sh [--skip-gen] [--include-archive-software on|off]
# The Archimedes software archive is the same hard disc image the 3.11 build
# makes (~600MB to download the first time). On by default, as on 3.11, though
# how much of it runs on a Risc PC is untested.
# DC_MAKE_ARGS adds make variables, DC_CDI names the image.
set -euo pipefail
root=$(cd -- "$(dirname -- "$0")/.." && pwd)
cd "$root"
ver=371 skip_gen= archive=on
while [ $# -gt 0 ]; do
  case "$1" in
    --skip-gen) skip_gen=1 ;;
    --include-archive-software=*) archive=${1#*=} ;;
    --include-archive-software) shift; archive=${1:-} ;;
    *) echo "usage: $0 [--skip-gen] [--include-archive-software on|off]" >&2; exit 2 ;;
  esac
  shift
done
case "$archive" in on|off) ;; *) echo "--include-archive-software takes on or off" >&2; exit 2 ;; esac
dir=build/rpc$ver
# Host tools first: the disc-image tool, then the interpreter harness whose runs
# say which ROM code to recompile
if [ -z "${MKDCDISC:-}" ]; then make mkdcdisc; MKDCDISC=build/mkdcdisc/mkdcdisc; fi
[ "$archive" = off ] || make build/archive.hd
[ -n "$skip_gen" ] || make rpc-gen RPC_VER="$ver"
set +u; source "${KOS_ENV:-$HOME/.local/share/dreamcast/kos/environ.sh}"; set -u
make -j"$(getconf _NPROCESSORS_ONLN)" rpc-dc RPC_VER="$ver" ${DC_MAKE_ARGS:-}
mkdir -p "$dir/disc" dist
cp "$dir/rom.bin" "$dir/disc/rom.bin"
if [ "$archive" = on ]; then cp build/archive.hd "$dir/disc/archive.hd"; else mv "$dir/disc/archive.hd" "$dir/archive.hd.unused" 2>/dev/null || true; fi
"$MKDCDISC" --allow-overwrite --disable-data-track-padding --main-elf "$dir/archicast.elf" --directory-contents "$dir/disc" \
  --title "Archicast ${ver:0:1}.${ver:1}" --author 'richstokes' --bootstrap-mr-image assets/acorn-logo.png \
  --output "${DC_CDI:-dist/Archicast-$ver.cdi}"
sh-elf-size "$dir/archicast.elf"
