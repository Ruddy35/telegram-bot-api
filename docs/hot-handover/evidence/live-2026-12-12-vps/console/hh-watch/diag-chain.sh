#!/bin/bash
# runs the diagnostic steps of PR #18 one by one on the VPS through hh-step-remote.py; stops at exit code 3 and at a
# failed pre-run check (exit code 2) after the action was made
OUT=~/hh-watch/diag-$(date +%Y%m%d-%H%M%S); mkdir -p "$OUT"
run() {
  local tag=$1; shift
  python3 -I ~/hh-user-tool/hh-step-remote.py "$@"
  local L rc remote
  L=$(ls -t ~/hh-watch/"$2"-remote-*.log 2>/dev/null | head -1); [ "$1" = server-offline ] && L=$(ls -t ~/hh-watch/server-offline-remote-*.log | head -1)
  L=$(ls -t ~/hh-watch/*-remote-*.log | head -1)
  rc=$(grep -oE 'done: rc=[0-9]+' "$L" | tail -1 | cut -d= -f2)
  remote=$(grep -oE 'output /root/hh-run/[^)]*' "$L" | head -1 | cut -d' ' -f2)
  cp "$L" "$OUT/$tag-watch.log"
  ssh -n -o BatchMode=yes root@203.0.113.20 "cat $remote" > "$OUT/$tag-console.out" </dev/null
  echo "===== $tag rc=$rc ($remote)"
  grep -E 'ACTION end|SKIPPED|UNHANDLED|FATAL' "$L"
  grep -E 'mode:|start: pre-run|end: logOut|^handover [0-9]+:|requests to the new instance|control run|FAIL|RESULT|missing|setup error|ABORT|DRY|selftest' "$OUT/$tag-console.out" | tail -40
  if [ "$rc" = 3 ]; then echo "STOP: exit code 3"; exit 3; fi
  if [ "$rc" = 2 ] && grep -qiE 'pre-run check' "$OUT/$tag-console.out" && grep -q 'ACTION end act 0 rc=0' "$L"; then echo "STOP: pre-run check failed although the action was made"; exit 2; fi
}
# run a server-offline  (passed at 00:17-00:25, DRY: ALL OK)
# run b server-control HH_SERVER_TEST_ARGS=--manual-every=1  (PASS at 00:37-00:44)
run c server-control "HH_SERVER_TEST_ARGS=--manual-every=1 --no-pre-check"
run d server-control "HH_SERVER_TEST_ARGS=--manual-every=1 --test-hooks=successor_key_timeout_seconds=0,successor_connect_timeout_seconds=0"
run e server-handover "HH_SERVER_TEST_ARGS=--manual-every=1 --count=10"
echo "chain done; results in $OUT"
