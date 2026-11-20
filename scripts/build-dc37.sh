#!/bin/bash
# RISC OS 3.70 or 3.71 for the Dreamcast: trace a boot on the Mac, recompile what
# it ran, and build the ELF and CDI. The 3.11 build is scripts/build-dc.sh.
#   scripts/build-dc37.sh [370|371] [--skip-gen]
# DC_MAKE_ARGS adds make variables, DC_CDI names the image.
set -euo pipefail
root=$(cd -- "$(dirname -- "$0")/.." && pwd)
cd "$root"
ver=370 skip_gen=
for arg in "$@"; do
  case "$arg" in
    370|371) ver=$arg ;;
    --skip-gen) skip_gen=1 ;;
    *) echo "usage: $0 [370|371] [--skip-gen]" >&2; exit 2 ;;
  esac
done
dir=build/rpc$ver
# Host tools first: the disc-image tool, then the interpreter harness whose runs
# say which ROM code to recompile
if [ -z "${MKDCDISC:-}" ]; then make mkdcdisc; MKDCDISC=build/mkdcdisc/mkdcdisc; fi
[ -n "$skip_gen" ] || make rpc-gen RPC_VER="$ver"
set +u; source "${KOS_ENV:-$HOME/.local/share/dreamcast/kos/environ.sh}"; set -u
make -j"$(getconf _NPROCESSORS_ONLN)" rpc-dc RPC_VER="$ver" ${DC_MAKE_ARGS:-}
mkdir -p "$dir/disc" dist
cp "$dir/rom.bin" "$dir/disc/rom.bin"
"$MKDCDISC" --allow-overwrite --disable-data-track-padding --main-elf "$dir/archicast.elf" --directory-contents "$dir/disc" \
  --title "Archicast ${ver:0:1}.${ver:1}" --author 'richstokes' --bootstrap-mr-image assets/acorn-logo.png \
  --output "${DC_CDI:-dist/Archicast-$ver.cdi}"
sh-elf-size "$dir/archicast.elf"
