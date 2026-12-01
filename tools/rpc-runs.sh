#!/bin/bash
# The 3.71 harness runs behind make rpc-trace and make rpc-check, one per core.
#   tools/rpc-runs.sh trace DIR BOOT_SECONDS REPLAY...
#   tools/rpc-runs.sh check DIR REPLAY...
# trace boots once and plays each replay on the all-interpreted harness, each run
# writing its own trace under DIR/trace for tools/armxlat.py to merge. check plays
# each replay on both harnesses and wants the same screen sums, bar shots named
# with "play", which catch a game mid run where the two builds' timing differs,
# and every screen page that changes has to have been marked dirty.
# Every run gets its own blank card, as the replays expect its icon on the icon
# bar. Output comes out in replay order once everything has finished.
set -uo pipefail
mode=$1 dir=${2:?usage: $0 trace|check DIR ...}
shift 2
interp=./build/archicast37-interp host=$dir/archicast-host
jobs=${RPC_JOBS:-$(getconf _NPROCESSORS_ONLN)}
work=$dir/runs
rm -rf "$work"
mkdir -p "$work"

seconds() { awk '$1+0 > m {m = $1+0} END {print int(m) + 3}' "$1"; }

# One run: name, binary, seconds, then any extra environment
run() {
  local name=$1 bin=$2 secs=$3
  shift 3
  env DREAM_HD_NEW=1 DREAM_HD="$work/$name.img" "$@" "$bin" "$dir/rom.bin" assets/cmos37.bin "$secs" "$work/$name.ppm" 2>&1
  rm -f "$work/$name.img"
}

sums() { grep "sum=" | grep -v play | grep -oE "sum=[0-9A-F]+" | tr '\n' ' '; }

one() {
  local job=$1 name
  name=$(basename "$job" .replay)
  case $mode in
    trace)
      if [ "$job" = boot ]; then
        run boot "$interp" "$boot_secs" DREAM_TRACE_FRESH=1 DREAM_TRACE_OUT="$dir/trace/boot" | grep -E "^trace|^stopped"
      else
        run "$name" "$interp" "$(seconds "$job")" DREAM_TRACE_FRESH=1 DREAM_TRACE_OUT="$dir/trace/$name" DREAM_REPLAY="$job" |
          grep -E "^trace" | sed "s|^|$job: |"
      fi ;;
    check)
      local s a b x y
      s=$(seconds "$job")
      x=$(run "$name" "$interp" "$s" DREAM_REPLAY="$job" DREAM_DIRTY_CHECK=1)
      y=$(run "$name" "$host" "$s" DREAM_REPLAY="$job" DREAM_DIRTY_CHECK=1)
      a=$(sums <<<"$x") b=$(sums <<<"$y")
      if [ -n "$a" ] && [ "$a" = "$b" ]; then echo "ok $job $a"; else echo "FAIL $job: interpreted $a recompiled $b"; fi
      # a screen page that changed without a store the Dreamcast's present would see
      grep -h "dirty miss" <<<"$x$y" | head -3 | sed "s|^|FAIL $job: |" ;;
  esac > "$work/$name.log"
}

case $mode in
  trace) boot_secs=$1; shift; rm -rf "$dir/trace"; mkdir -p "$dir/trace"; list=(boot "$@") ;;
  check) list=("$@") ;;
  *) echo "usage: $0 trace|check DIR ..." >&2; exit 2 ;;
esac
export -f run one seconds sums
export mode dir interp host work boot_secs=${boot_secs:-}
printf '%s\n' "${list[@]}" | xargs -P "$jobs" -I{} bash -c 'one "$1"' _ {}
status=0
for job in "${list[@]}"; do
  log=$work/$(basename "$job" .replay).log
  cat "$log"
  grep -q "^FAIL" "$log" && status=1
done
[ "$mode" = trace ] && [ -z "$(ls "$dir"/trace/*.bits 2>/dev/null)" ] && status=1
exit $status
