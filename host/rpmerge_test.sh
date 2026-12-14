#!/bin/bash
# rp_merge (server_rpmerge.c): a dynamic rendering suspended and resumed straight away in one command buffer (vkd3d-proton 3.x's
# tiler pattern) reaches every layer and the driver as one render pass instance.
# tests/rpmerge_check: one command buffer, a pair, a chain of three parts, and a pair with a state command between (not merged);
# pixels read back at six columns.
#   1  lavapipe: right pixels; 3 pairs merged into 2 instances
#   2  PowerVR identity (VKBRIDGE_FAKE_DRIVER=img, pv_suspend on): right pixels; 3 pairs merged; only the 2 parts left
#      unmerged are begun as whole passes by pv_suspend (7 without the merge)
#   3  PowerVR identity, VKBRIDGE_RP_MERGE=0: right pixels, no rp_merge line, 7 parts begun as whole passes
# Prints one line per step and "OK: ..." / "FAILED: ..." last.
cd "$(dirname "$0")"
out=${VKB_OUT:-$PWD/out}
work=$(mktemp -d)
sock=${XDG_RUNTIME_DIR:-/tmp}/vkbridge-rpmerge-$$.sock
srv=
stop() { [ -n "$srv" ] && kill $srv 2>/dev/null && wait $srv 2>/dev/null; srv=; }
trap 'stop; rm -f "$sock"; [ -n "$KEEP" ] && echo "kept $work" || rm -rf "$work"' EXIT
trap 'exit 143' TERM INT HUP
start() { # start <name> [env...]
  local d=$work/$1
  shift
  stop
  rm -f "$sock"
  mkdir -p "$d/c"
  log=$d/server.log
  env -u VKBRIDGE_FAKE_MISSING -u VKBRIDGE_FAKE_DRIVER -u VKBRIDGE_PV_SUSPEND -u VKBRIDGE_RP_MERGE -u VKBRIDGE_HIDE_EXTS -u VKBRIDGE_MODE VKBRIDGE_PROBE_BUDGET_S=0 "$@" \
      VK_DRIVER_FILES=${VKB_HOST_ICD:-/usr/share/vulkan/icd.d/lvp_icd.json} VK_ICD_FILENAMES= \
      "$out/vkbridge-server" --socket "$sock" --log "$log" --cache-dir "$d/c" >/dev/null 2>&1 &
  srv=$!
  for _ in $(seq 100); do [ -S "$sock" ] && break; kill -0 $srv 2>/dev/null || break; sleep 0.1; done
  cl=$d/client.out
}
check() { timeout 60 "$out/rpmerge_check" >$cl 2>&1; rc=$?; sleep 0.3; stop; }
export VKBRIDGE_SOCKET=$sock VK_DRIVER_FILES=$out/vkbridge_icd.json VK_ICD_FILENAMES=
unset VKBRIDGE_HIDE_EXTS VKBRIDGE_MAX_API VKBRIDGE_SYNC
fails=0 steps=0
step() { steps=$((steps+1)); if [ "$1" = 0 ]; then echo "  ok   $2"; else echo "  FAIL $2"; fails=$((fails+1)); fi; }
px() { grep -m1 '^pixels' $cl; }
lines() { grep -c 'rp_merge' "$log"; }
merged() { grep -o 'rp_merge: device [0-9]* gone; .*' "$log" | tail -1 | sed 's/.*gone; //'; }
tot() { grep -o 'pv_suspend: device [0-9]* gone; [0-9]* rendering part(s) begun as whole passes so far' "$log" | tail -1 | sed 's/.*gone; //'; }

# 1
start lvp
check
grep -q '^OK' $cl && [ "$(merged)" = "3 suspend/resume pair(s) merged so far, in 2 render pass instance(s)" ] && ! grep -q ' E ' "$log"
step $? "lavapipe: rc $rc, $(px), '$(merged)'"
# 2
start pvr VKBRIDGE_FAKE_DRIVER=img
check
grep -q '^OK' $cl && [ "$(merged)" = "3 suspend/resume pair(s) merged so far, in 2 render pass instance(s)" ] &&
    [ "$(tot)" = "2 rendering part(s) begun as whole passes so far" ] && ! grep -q ' E ' "$log"
step $? "PowerVR identity: rc $rc, $(px), '$(merged)', pv_suspend '$(tot)'"
# 3
start off VKBRIDGE_FAKE_DRIVER=img VKBRIDGE_RP_MERGE=0
check
grep -q '^OK' $cl && [ "$(lines)" = 0 ] && [ "$(tot)" = "7 rendering part(s) begun as whole passes so far" ]
step $? "PowerVR identity, VKBRIDGE_RP_MERGE=0: rc $rc, $(px), rp_merge lines $(lines), pv_suspend '$(tot)'"
if [ $fails = 0 ]; then echo "OK: $steps steps"; else echo "FAILED: $fails of $steps steps"; fi
[ $fails = 0 ]
