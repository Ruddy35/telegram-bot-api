#!/usr/bin/env bash
# Runner of the hot handover tests on test bots: checks the setup, builds the image, runs every step in order and
# collects the results without secrets. See handover/RUNBOOK.ru.md.
#
# Usage: handover/run_tests.sh <command> [arguments]; handover/run_tests.sh help lists the commands.
#
# Environment:
#   HH_IGNORE_SESSION_LIMIT=1  run live steps even if the server doesn't allow 2 main sessions for the bot
#             (--ignore-session-limit=1 of the harness); test bots only, the documented result is AUTH_KEY_DUPLICATED
#   HH_FAKE_SESSION_COUNT  the main session count that the steps overlap-reserve, handover-reserve and resize act on,
#             whatever the server allows (--fake-session-count of the harness, default 4), and that server-handover and
#             server-control give the server's TDLib (TDLIB_TEST_SESSION_COUNT of the test image)
#   HH_ENV    the environment file with tokens (default ~/handover-harness.env, mode 600)
#   HH_DATA   the data directory of the harness (default ~/handover-data)
#   HH_IMAGE  the image name with its tag (default handover-harness:latest; Docker Desktop doesn't find an untagged
#             name in docker image inspect)
#   HH_SERVER_IMAGE  the test image of the server for the server-* steps (default telegram-bot-api:hh-test)
#   HH_SERVER_TEST_ARGS  more arguments of handover/server_test.py run for the server-* steps, after the step's own,
#             for example '--http-port=28081 --stat-port=28082'; later arguments override earlier ones
#
# The script never prints the values of HH_ENV. Exit code: the exit code of the last harness run (0 pass, 1 a criterion
# failed, 2 usage or setup error, 3 aborted for safety).

set -u

HH_ENV=${HH_ENV:-$HOME/handover-harness.env}
HH_DATA=${HH_DATA:-$HOME/handover-data}
HH_IMAGE=${HH_IMAGE:-handover-harness:latest}
HH_SERVER_IMAGE=${HH_SERVER_IMAGE:-telegram-bot-api:hh-test}
ROOT=$(cd "$(dirname "$0")/.." && pwd)
CONSOLE=$HH_DATA/console
STATUS=$HH_DATA/status.tsv
VARS="HARNESS_API_ID HARNESS_API_HASH HARNESS_BOT_TOKEN HARNESS_POSTER_TOKEN HARNESS_CHAT_ID HARNESS_USER_ID HARNESS_PRODUCTION_BOT_IDS"

die() {
  echo "ERROR: $*" >&2
  exit 2
}

info() {
  echo "== $*"
}

# value of a variable of the environment file; it is never printed
env_get() {
  [ -f "$HH_ENV" ] || return 1
  local line
  line=$(grep -E "^$1=" "$HH_ENV" | tail -n 1) || return 1
  printf '%s' "${line#*=}"
}

need() {
  command -v "$1" > /dev/null 2>&1 || die "$1 is not installed"
}

cmd_help() {
  cat << EOF
Preparation:
  init-env            create the template of $HH_ENV (mode 600); fill it in with an editor
  check               validate $HH_ENV without printing secrets; refuses production bots
  ids                 print channel and user identifiers seen by the poster bot (for HARNESS_CHAT_ID, HARNESS_USER_ID)
  set <name> <value>  set a non-secret variable of $HH_ENV: HARNESS_CHAT_ID, HARNESS_USER_ID,
                      HARNESS_PRODUCTION_BOT_IDS or HARNESS_INFLIGHT_URL
  set-secret <name>   set HARNESS_API_ID, HARNESS_API_HASH, HARNESS_BOT_TOKEN or HARNESS_POSTER_TOKEN from stdin,
                      for programs that obtain them (for example, a token from @BotFather); the value isn't shown
  cloud-logout-t      log the bot under test out of the cloud Bot API once (it can't use the cloud for 10 minutes)
  build [jobs]        build the image $HH_IMAGE (default 2 compilation jobs, up to 3 GB of memory each)
  slow-http <video> [port] [bytes/s]  serve a video slowly for the in-flight URL test (run on a public host;
                      port 80 by default: Telegram downloads URLs with a host name, for example <ip>.nip.io, on 80)
  prod-stage0 <container>  on the production host: read session_count from the logs of the server (read-only)
Tests, in this order (each prints PASS or FAIL and appends to $STATUS):
  offline             selftest, dry run, wire test, successor-key test and continuation test; no tokens, no network
  stage0              the bot under test: session_count, PFS, channel posts (gate G0), 2 min
  overlap             E1: two instances for 10 min
  subscribe           E4: per-connection or per-session subscription, about 5 min, manual buttons b1-b3
  handover-upload     E2: 10 hot handovers with an in-flight 100 MB upload, about 15 min, manual actions
  handover-url        E2: 10 hot handovers with an in-flight sendVideo by URL (needs HARNESS_INFLIGHT_URL)
  handover-delayed    E3d: 5 handovers, the successor starts 2 s late, manual actions at every handover
  handover-400        3 hot handovers with an in-flight 400 MB upload
  soak [seconds] [upload every seconds]  E1 soak: two instances at once with uploads; default 7200 s with
                      uploads every 120 s (the short run); 'soak 86400 600' is the full 24-h run
  all                 check, offline and every test above except soak, stopping at the first failure
Reserve-1 tests (td-patch 0003): every instance runs N-1 main sessions, a successor 1 until its predecessor closed.
They act on N = HH_FAKE_SESSION_COUNT (default 4) main sessions whatever the server allows, so the bot may open more
main sessions than its server allows; test bots only, their keys may be invalidated. Not part of 'all':
  overlap-reserve     A with N-1 sessions and B with 1 for 10 min, then B grows to N-1 after A closed
  handover-reserve    10 hot handovers as handover-upload, with N-1 sessions per instance; B grows after A closed;
                      A prepares B's temporary key before each cut (td-patch 0004)
  handover-reserve-control  5 handovers as handover-reserve without the successor key (--successor-key=off): the
                      control run, whose pauses are reported for comparison
  resize              one instance shrinks from N-1 main sessions to 1 and grows back, twice, with requests in flight
                      (sendVideo by URL if HARNESS_INFLIGHT_URL is set, else a 100 MB upload)
Server-level acceptance test (handover/server_test.py): the patched Bot API server in a container of the test image
$HH_SERVER_IMAGE with --tdlib-restart-hot-handover (server-cold without it), checked through its HTTP API, its log and
its metrics. With TDLIB_TEST_SESSION_COUNT the server acts as if the bot had HH_FAKE_SESSION_COUNT (default 4) main
sessions; without it a test bot has 1 main session, and its two instances open 2 during a handover; test bots only,
their keys may be invalidated. Every run first checks that the bot under test gets private updates (a NOW: line
for m0, b0, a block and an unblock; HH_SERVER_TEST_ARGS=--no-pre-check skips it) and logs it out of the local server
at its end. Not part of 'all':
  server-build [jobs] build the test image $HH_SERVER_IMAGE from handover/server-test.Dockerfile
  server-offline      selftest and dry runs of server_test.py against a local mock; no tokens, no network
  server-handover     A1: 50 hot handovers with the successor key, an in-flight request and probes around each,
                      manual actions at every 5th (every one: HH_SERVER_TEST_ARGS=--manual-every=1), about 60 min
  server-hot-1-session  A8: 20 hot handovers of the bot with its real session_count (0 for a test bot), without
                      TDLIB_TEST_SESSION_COUNT: the bot has 1 main session and no temporary keys, so the server skips
                      the key step (L8) and both instances use the permanent key, about 25 min
  server-control      A2: 5 handovers without the successor key (the server's test hook
                      successor_key_timeout_seconds=0): the control run, whose pauses are reported for comparison
  server-cold         A5: 3 restarts of the server without --tdlib-restart-hot-handover, without
                      TDLIB_TEST_SESSION_COUNT and without an in-flight request: every restart is a usual one
  server-all          server-offline, server-handover, server-hot-1-session, server-control and server-cold, stopping
                      at the first failure
Results:
  status              results so far and the last lines of the latest run
  analyze <events file name> [--unconfirmed-ok=1]  analyse an events file again
  collect             pack the results without secrets and databases into $HH_DATA/handover-results-<time>.tar.gz
  reset-bot           move the harness database of the bot under test aside, so that stage0 logs in again
EOF
}

cmd_init_env() {
  [ -e "$HH_ENV" ] && die "$HH_ENV already exists"
  (
    umask 077
    cat > "$HH_ENV" << 'EOF'
# Environment of the hot handover harness. Test bots only. No quotes, no spaces around '='.
# api_id and api_hash: the same as TELEGRAM_API_ID and TELEGRAM_API_HASH of the server (my.telegram.org)
HARNESS_API_ID=
HARNESS_API_HASH=
# T, the bot under test (a test bot, used nowhere else while the tests run)
HARNESS_BOT_TOKEN=
# P, the poster bot (a test bot on the cloud Bot API, without a webhook)
HARNESS_POSTER_TOKEN=
# C, the channel where T and P are administrators: -100...
HARNESS_CHAT_ID=
# U, your Telegram account, which pressed Start in the chat with T
HARNESS_USER_ID=
# identifiers of all production bots (the number before ':' in their tokens), comma-separated;
# the runner refuses to run if T or P is one of them
HARNESS_PRODUCTION_BOT_IDS=
# optional: the slow URL of a video for the in-flight sendVideo by URL test, see slow-http; a host name on port 80,
# for example http://<public IPv4 address>.nip.io/video.mp4 (Telegram doesn't download URLs with an IP address)
HARNESS_INFLIGHT_URL=
EOF
  )
  echo "created $HH_ENV (mode 600); fill it in with an editor, then run: $0 check"
}

cmd_check() {
  [ -f "$HH_ENV" ] || die "no $HH_ENV: run '$0 init-env' and fill it in"
  if [ -n "$(find "$HH_ENV" \( -perm -040 -o -perm -004 \) 2> /dev/null)" ]; then
    chmod 600 "$HH_ENV"
    echo "note: made $HH_ENV readable only by its owner"
  fi
  local bad=0 name v
  for name in $VARS; do
    v=$(env_get "$name") || v=
    if [ -z "$v" ]; then
      echo "missing: $name"
      bad=1
      continue
    fi
    case "$v" in
      \"* | \'* | *" "*)
        echo "$name: remove quotes and spaces"
        bad=1
        ;;
    esac
  done
  # test-only variables: run_step passes the whole file into the harness container, where TDLIB_TEST_SESSION_COUNT
  # would bypass the guard of the session limit (handover/0006) and XTEST_RSA_PUBLIC_KEY would trust a test RSA key
  for name in TDLIB_TEST_SESSION_COUNT XTEST_RSA_PUBLIC_KEY; do
    if grep -Eq "^$name=" "$HH_ENV"; then
      echo "$name: remove this test-only variable (server_test.py sets TDLIB_TEST_SESSION_COUNT itself)"
      bad=1
    fi
  done
  [ $bad = 0 ] || die "fix $HH_ENV"
  local t p tid pid id
  t=$(env_get HARNESS_BOT_TOKEN)
  p=$(env_get HARNESS_POSTER_TOKEN)
  printf '%s' "$t" | grep -Eq '^[0-9]{5,}:[A-Za-z0-9_-]{30,}$' || { echo "HARNESS_BOT_TOKEN isn't a bot token"; bad=1; }
  printf '%s' "$p" | grep -Eq '^[0-9]{5,}:[A-Za-z0-9_-]{30,}$' || { echo "HARNESS_POSTER_TOKEN isn't a bot token"; bad=1; }
  tid=${t%%:*}
  pid=${p%%:*}
  [ "$tid" != "$pid" ] || { echo "the bot under test and the poster must be different bots"; bad=1; }
  for id in $(env_get HARNESS_PRODUCTION_BOT_IDS | tr ',' ' '); do
    [ "$id" = none ] && continue
    printf '%s' "$id" | grep -Eq '^[0-9]+$' || { echo "HARNESS_PRODUCTION_BOT_IDS: '$id' isn't a bot identifier"; bad=1; }
    [ "$id" != "$tid" ] || { echo "REFUSED: the bot under test $tid is a production bot"; bad=1; }
    [ "$id" != "$pid" ] || { echo "REFUSED: the poster $pid is a production bot"; bad=1; }
  done
  env_get HARNESS_API_ID | grep -Eq '^[0-9]+$' || { echo "HARNESS_API_ID must be a number"; bad=1; }
  env_get HARNESS_API_HASH | grep -Eq '^[0-9a-f]{32}$' || { echo "HARNESS_API_HASH must be 32 hex digits"; bad=1; }
  env_get HARNESS_CHAT_ID | grep -Eq '^-100[0-9]+$' || { echo "HARNESS_CHAT_ID must be -100..."; bad=1; }
  env_get HARNESS_USER_ID | grep -Eq '^[0-9]+$' || { echo "HARNESS_USER_ID must be a number"; bad=1; }
  [ $bad = 0 ] || die "fix $HH_ENV"
  local url
  url=$(env_get HARNESS_INFLIGHT_URL) || url=
  if [ -n "$url" ]; then
    url_warning "$url"
    url=set
  else
    url="not set (handover-url is skipped)"
  fi
  echo "OK: bot under test $tid, poster $pid, in-flight URL $url"
}

# Telegram didn't download a URL with an IP address and gave up after about 15 s; a host name on port 80 worked
# (http://<ip>.nip.io/..., docs/hot-handover/evidence/live-2026-12-07)
url_warning() {
  local hostport host port
  hostport=${1#*://}
  hostport=${hostport%%/*}
  hostport=${hostport%%\?*}
  port=80
  case $hostport in
    \[*) # an IPv6 address
      host=${hostport%%]*}]
      [ "$host" = "$hostport" ] || port=${hostport#*]:} ;;
    *)
      host=${hostport%%:*}
      [ "$host" = "$hostport" ] || port=${hostport#*:} ;;
  esac
  if printf '%s' "$host" | grep -Eq '^[0-9.]+$|^\['; then
    echo "WARNING: HARNESS_INFLIGHT_URL uses an IP address; Telegram doesn't download it: use a host name, for example <ip>.nip.io"
  fi
  case $1 in
    http://*) [ "$port" = 80 ] || echo "WARNING: HARNESS_INFLIGHT_URL uses port $port; only port 80 was seen to work" ;;
  esac
}

# curl to the cloud Bot API; the token goes through curl's configuration on stdin, never on a command line
bot_api() {
  printf 'url = "https://api.telegram.org/bot%s/%s"\n' "$(env_get "$1")" "$2" | curl -sS --max-time 30 -K -
}

cmd_ids() {
  cmd_check
  need curl
  need python3
  bot_api HARNESS_POSTER_TOKEN getUpdates | python3 -I -c '
import json, sys
r = json.load(sys.stdin)
if not r.get("ok"):
    sys.exit("getUpdates of the poster failed: %s" % r.get("description"))
seen = set()
for u in r["result"]:
    for kind in ("channel_post", "message", "my_chat_member"):
        m = u.get(kind)
        if not m:
            continue
        c = m["chat"]
        if c["type"] == "channel" and ("channel", c["id"]) not in seen:
            seen.add(("channel", c["id"]))
            print("channel %s: HARNESS_CHAT_ID=%s" % (c.get("title", ""), c["id"]))
        f = m.get("from")
        if kind == "message" and f and not f.get("is_bot") and ("user", f["id"]) not in seen:
            seen.add(("user", f["id"]))
            print("user %s %s: HARNESS_USER_ID=%s" % (f.get("first_name", ""), "@" + f["username"] if f.get("username") else "", f["id"]))
if not seen:
    print("nothing seen: post something in the channel and send any message to the poster bot, then run ids again")
'
}

# writes <name>=<value> into the environment file; the value is passed to awk through its environment, so it never
# appears on a command line
write_var() {
  [ -f "$HH_ENV" ] || die "no $HH_ENV: run '$0 init-env'"
  case "$2" in
    *[[:space:]]* | *\"* | *\'* | *\\*) die "the value must not contain spaces, quotes or backslashes" ;;
  esac
  local tmp
  tmp=$(umask 077 && mktemp "$HH_ENV.XXXXXX") || die "can't write next to $HH_ENV"
  HH_K="$1" HH_V="$2" awk 'BEGIN { k = ENVIRON["HH_K"]; v = ENVIRON["HH_V"] }
    index($0, k "=") == 1 { if (!done) print k "=" v; done = 1; next } { print }
    END { if (!done) print k "=" v }' "$HH_ENV" > "$tmp" && mv "$tmp" "$HH_ENV" || die "can't update $HH_ENV"
  chmod 600 "$HH_ENV"
}

cmd_set() {
  [ $# = 2 ] || die "usage: $0 set <name> <value>"
  case $1 in
    HARNESS_CHAT_ID | HARNESS_USER_ID | HARNESS_PRODUCTION_BOT_IDS | HARNESS_INFLIGHT_URL) ;;
    *) die "only non-secret variables can be set this way; use set-secret or an editor for $1" ;;
  esac
  write_var "$1" "$2"
  echo "set $1"
}

cmd_set_secret() {
  [ $# = 1 ] || die "usage: <value on stdin> | $0 set-secret <name>"
  case $1 in
    HARNESS_API_ID | HARNESS_API_HASH | HARNESS_BOT_TOKEN | HARNESS_POSTER_TOKEN) ;;
    *) die "set-secret takes HARNESS_API_ID, HARNESS_API_HASH, HARNESS_BOT_TOKEN or HARNESS_POSTER_TOKEN" ;;
  esac
  [ ! -t 0 ] || die "pass the value on stdin from a program, not on a command line or a terminal"
  local v=
  IFS= read -r v || [ -n "$v" ] || die "no value on stdin"
  v=${v%$'\r'}
  [ -n "$v" ] || die "empty value"
  write_var "$1" "$v"
  v=
  echo "set $1 (the value isn't shown)"
}

cmd_cloud_logout_t() {
  cmd_check
  need curl
  bot_api HARNESS_BOT_TOKEN logOut
  echo
}

cmd_build() {
  need docker
  local jobs=${1:-2}
  if [ ! -f "$ROOT/td/CMakeLists.txt" ]; then
    info "checking out the submodule td"
    git -C "$ROOT" submodule update --init td || die "git submodule update --init td failed"
  fi
  info "building $HH_IMAGE with $jobs jobs (15-60 min)"
  docker build -f "$ROOT/handover/Dockerfile" --build-arg BUILD_JOBS="$jobs" -t "$HH_IMAGE" "$ROOT"
}

cmd_slow_http() {
  [ $# -ge 1 ] || die "usage: $0 slow-http <video.mp4> [port] [bytes per second]"
  need python3
  local port=${2:-80}
  if [ "$port" = 80 ]; then
    echo "serving $1 on port 80 (needs root or a forwarded port); set HARNESS_INFLIGHT_URL=http://<public IPv4 address>.nip.io/video.mp4"
  else
    echo "serving $1 on port $port: forward port 80 of the public host to it and set HARNESS_INFLIGHT_URL=http://<public IPv4 address>.nip.io/video.mp4"
  fi
  exec python3 "$ROOT/handover/slow_http.py" "$1" "$port" "${3:-100000}"
}

cmd_prod_stage0() {
  [ $# -ge 1 ] || die "usage: $0 prod-stage0 <container of the production server>"
  need docker
  local lines n
  lines=$(docker logs "$1" 2>&1 | grep -E '\[session_count:|Generate new session_id|Loaded tmp_auth_key|Destroy auth key|AUTH_KEY_')
  printf '%s\n' "$lines" | tail -n 40
  n=$(printf '%s\n' "$lines" | sed -n 's/.*\[session_count:\([0-9]*\)\].*/\1/p' | sort -n | tail -n 1)
  if [ -z "$n" ]; then
    echo "G0 production: UNKNOWN: no [session_count:N] line (the server needs verbosity >= 2, or the log was rotated)"
  elif [ "$n" -ge 2 ]; then
    echo "G0 production: PASS: session_count = $n"
  else
    echo "G0 production: FAIL: session_count = $n"
  fi
}

# <image> <command that builds it>: one run at a time with the bots of the environment file
lock() {
  local image=${1:-$HH_IMAGE} build=${2:-build} i
  mkdir -p "$HH_DATA" "$CONSOLE" || die "can't create $HH_DATA"
  if ! mkdir "$HH_DATA/.lock" 2> /dev/null; then
    local pid
    pid=$(cat "$HH_DATA/.lock/pid" 2> /dev/null)
    if [ -n "$pid" ] && kill -0 "$pid" 2> /dev/null; then
      die "another run is in progress (pid $pid); never run two tests at once"
    fi
    rm -rf "$HH_DATA/.lock"
    mkdir "$HH_DATA/.lock" || die "can't lock $HH_DATA"
  fi
  echo $$ > "$HH_DATA/.lock/pid"
  trap 'rm -rf "$HH_DATA/.lock"' EXIT
  need docker
  docker image inspect "$image" > /dev/null 2>&1 || die "no image $image: run '$0 $build'"
  for i in "$HH_IMAGE" "$HH_SERVER_IMAGE"; do
    if [ -n "$(docker ps -q --filter "ancestor=$i" 2> /dev/null)" ]; then
      die "a container of $i is still running (docker ps); never run two tests at once"
    fi
  done
  if [ -n "$(docker ps -q --filter "name=hh-server-" 2> /dev/null)" ]; then
    die "a container of a server test is still running (docker ps); never run two tests at once"
  fi
}

# an in-flight request that finished before the cut doesn't test the in-flight path; a resize has no cut, and a cold
# restart waits for active requests; <name> <console file> <hint>
inflight_warning() {
  local total cut
  total=$(grep -c 'in-flight v[0-9]* (' "$2")
  cut=$(grep 'in-flight v[0-9]* (' "$2" | grep -c 'after the cut')
  if [ "$total" -gt 0 ] && [ "$cut" -lt "$total" ] && ! grep -Eq '^mode: (resize|server-cold)' "$2"; then
    info "$1: WARNING: only $cut of $total in-flight requests completed after the cut; $3"
  fi
}

# runs the harness and records the result; <name> [--offline] <harness arguments...>
run_step() {
  local name=$1
  shift
  local mount=$HH_DATA
  local -a envs=(--env-file "$HH_ENV")
  if [ "${1:-}" = --offline ]; then
    shift
    mount=$HH_DATA/offline
    envs=()
    mkdir -p "$mount"
  fi
  local out start rc
  out="$CONSOLE/$name-$(date +%Y%m%d-%H%M%S).out"
  start=$(date +%s)
  info "$name: handover-harness $* (console: $out)"
  docker run --rm --init --user "$(id -u):$(id -g)" ${envs[@]+"${envs[@]}"} -v "$mount:/data" "$HH_IMAGE" "$@" 2>&1 | tee "$out"
  rc=${PIPESTATUS[0]}
  printf '%s\t%s\t%s\t%ss\t%s\n' "$(date '+%F %T')" "$name" "$rc" "$(($(date +%s) - start))" "$*" >> "$STATUS"
  case $rc in
    0) info "$name: PASS" ;;
    1) info "$name: FAIL: a criterion failed, see the summary above" ;;
    3) info "$name: ABORTED for safety: stop all tests, run '$0 collect' and send the archive" ;;
    *) info "$name: ERROR rc=$rc" ;;
  esac
  inflight_warning "$name" "$out" "use a bigger --upload-mb or a slower URL"
  rm -f "$HH_DATA"/upload-*.bin
  return "$rc"
}

live() {
  cmd_check
  lock
  if [ "${HH_IGNORE_SESSION_LIMIT:-0}" = 1 ]; then
    info "WARNING: HH_IGNORE_SESSION_LIMIT=1: the session limit of the server is ignored; test bots only, their keys may be invalidated"
    run_step "$@" --ignore-session-limit=1
  else
    run_step "$@"
  fi
}

cmd_offline() {
  lock
  rm -rf "$HH_DATA/offline"
  local rc=0
  run_step selftest --offline selftest || rc=$?
  [ $rc = 0 ] && { run_step dryrun --offline dryrun || rc=$?; }
  if [ $rc = 0 ]; then
    rm -rf "$HH_DATA/offline/wire"
    local out
    out="$CONSOLE/wire-test-$(date +%Y%m%d-%H%M%S).out"
    info "wire-test (console: $out)"
    docker run --rm --init --user "$(id -u):$(id -g)" -v "$HH_DATA/offline:/data" --entrypoint wire-test "$HH_IMAGE" \
      /data/wire /usr/local/share/handover/telegram_api.tl /usr/local/share/handover/mtproto_api.tl 2>&1 | tee "$out"
    rc=${PIPESTATUS[0]}
    grep -q 'ALL OK (patched TDLib)' "$out" || [ $rc != 0 ] || rc=1
    printf '%s\t%s\t%s\t-\t%s\n' "$(date '+%F %T')" wire-test "$rc" "wire-test" >> "$STATUS"
    [ $rc = 0 ] && info "wire-test: PASS" || info "wire-test: FAIL rc=$rc"
  fi
  if [ $rc = 0 ]; then
    rm -rf "$HH_DATA/offline/sk"
    local out
    out="$CONSOLE/successor-key-test-$(date +%Y%m%d-%H%M%S).out"
    info "successor-key-test (console: $out)"
    docker run --rm --init --user "$(id -u):$(id -g)" -v "$HH_DATA/offline:/data" --entrypoint successor-key-test \
      "$HH_IMAGE" /data/sk /usr/local/share/handover/telegram_api.tl /usr/local/share/handover/mtproto_api.tl 2>&1 |
      tee "$out"
    rc=${PIPESTATUS[0]}
    grep -q 'ALL OK (patched TDLib)' "$out" || [ $rc != 0 ] || rc=1
    printf '%s\t%s\t%s\t-\t%s\n' "$(date '+%F %T')" successor-key-test "$rc" "successor-key-test" >> "$STATUS"
    [ $rc = 0 ] && info "successor-key-test: PASS" || info "successor-key-test: FAIL rc=$rc"
  fi
  if [ $rc = 0 ]; then
    rm -rf "$HH_DATA/offline/cont"
    local out
    out="$CONSOLE/continuation-test-$(date +%Y%m%d-%H%M%S).out"
    info "continuation-test (console: $out)"
    docker run --rm --init --user "$(id -u):$(id -g)" -v "$HH_DATA/offline:/data" --entrypoint continuation-test \
      "$HH_IMAGE" /data/cont /usr/local/share/handover/telegram_api.tl /usr/local/share/handover/mtproto_api.tl 2>&1 |
      tee "$out"
    rc=${PIPESTATUS[0]}
    grep -q '^ALL OK' "$out" || [ $rc != 0 ] || rc=1
    printf '%s\t%s\t%s\t-\t%s\n' "$(date '+%F %T')" continuation-test "$rc" "continuation-test" >> "$STATUS"
    [ $rc = 0 ] && info "continuation-test: PASS" || info "continuation-test: FAIL rc=$rc"
  fi
  return $rc
}

cmd_stage0() { live stage0 stage0 --observe=60; }
cmd_overlap() { live overlap overlap --duration=600; }
cmd_soak() {
  local duration=${1:-7200} every=${2:-120}
  printf '%s %s' "$duration" "$every" | grep -Eq '^[0-9]+ [0-9]+$' || die "usage: $0 soak [seconds] [upload every seconds]"
  [ "$duration" -ge 600 ] || die "the soak must last at least 600 s"
  live soak overlap --duration="$duration" --upload-every="$every"
}
cmd_subscribe() { live subscribe subscribe --phase=60 --offline=20; }
cmd_handover_upload() {
  live handover-upload handover --count=10 --interval=60 --drain-timeout=600 --inflight=upload --upload-mb=100 --inflight-lead=3
}
cmd_handover_url() {
  local url
  url=$(env_get HARNESS_INFLIGHT_URL) || url=
  [ -n "$url" ] || die "HARNESS_INFLIGHT_URL isn't set: see slow-http"
  live handover-url handover --count=10 --interval=60 --drain-timeout=300 --inflight=url
}
cmd_handover_delayed() {
  live handover-delayed handover --count=5 --successor-delay=2 --manual-every=1 --inflight=upload --upload-mb=100 --inflight-lead=3 --drain-timeout=600
}
cmd_handover_400() {
  live handover-400 handover --count=3 --interval=120 --drain-timeout=3600 --inflight=upload --upload-mb=400 --inflight-lead=10
}

# arguments of the reserve-1 steps: N-1 main sessions per instance on a fake count of N
reserve_args() {
  local n=${HH_FAKE_SESSION_COUNT:-4}
  printf '%s' "$n" | grep -Eq '^[0-9]+$' && [ "$n" -ge "${1:-2}" ] && [ "$n" -le 100 ] ||
    die "HH_FAKE_SESSION_COUNT must be a number from ${1:-2} to 100"
  info "WARNING: the bot acts as if the server allowed $n main sessions; test bots only, their keys may be invalidated" >&2
  printf '%s\n' --sessions=reserve1 --fake-session-count="$n" --ignore-session-limit=1
}
cmd_overlap_reserve() {
  local args
  args=$(reserve_args) || exit 2
  # shellcheck disable=SC2086
  live overlap-reserve overlap --duration=600 $args
}
cmd_handover_reserve() {
  local args
  args=$(reserve_args) || exit 2
  # shellcheck disable=SC2086
  live handover-reserve handover --count=10 --interval=60 --drain-timeout=600 --inflight=upload --upload-mb=100 --inflight-lead=3 $args
}
cmd_handover_reserve_control() {
  local args
  args=$(reserve_args) || exit 2
  # shellcheck disable=SC2086
  live handover-reserve-control handover --count=5 --interval=60 --drain-timeout=600 --inflight=upload --upload-mb=100 --inflight-lead=3 --successor-key=off $args
}
cmd_resize() {
  local args
  args=$(reserve_args 3) || exit 2
  # shellcheck disable=SC2086
  live resize resize --count=2 --interval=60 --drain-timeout=600 --upload-mb=100 --inflight-lead=3 $args
}

# --- the server-level acceptance test (handover/server_test.py, README.md "Server-level acceptance test")

cmd_server_build() {
  need docker
  local jobs=${1:-2}
  if [ ! -f "$ROOT/td/CMakeLists.txt" ]; then
    info "checking out the submodule td"
    git -C "$ROOT" submodule update --init td || die "git submodule update --init td failed"
  fi
  # the image carries the commit it was built from (label source_commit, shown in each summary); an uncommitted change
  # or an untracked file, such as a patch in td-patches/, would make the result unattributable
  local commit dirty
  commit=$(git -C "$ROOT" rev-parse HEAD 2> /dev/null) || die "$ROOT isn't a git checkout"
  dirty=$(git -C "$ROOT" status --porcelain --ignore-submodules=dirty 2> /dev/null)
  [ -z "$dirty" ] || die "the checkout has uncommitted changes or untracked files (git status); commit or remove them"
  info "building the test image $HH_SERVER_IMAGE of the server from commit $commit with $jobs jobs (15-60 min); test only, never deploy it"
  docker build -f "$ROOT/handover/server-test.Dockerfile" --build-arg BUILD_JOBS="$jobs" \
    --build-arg SOURCE_COMMIT="$commit" -t "$HH_SERVER_IMAGE" "$ROOT"
}

cmd_server_offline() {
  need python3
  mkdir -p "$HH_DATA" "$CONSOLE" || die "can't create $HH_DATA"
  local out rc
  out="$CONSOLE/server-offline-$(date +%Y%m%d-%H%M%S).out"
  info "server-offline: server_test.py selftest and dry runs (console: $out)"
  rm -rf "$HH_DATA/server-dry"
  {
    python3 "$ROOT/handover/server_test.py" selftest &&
      python3 "$ROOT/handover/server_test.py" dry --out "$HH_DATA/server-dry"
  } 2>&1 | tee "$out"
  rc=${PIPESTATUS[0]}
  printf '%s\t%s\t%s\t-\t%s\n' "$(date '+%F %T')" server-offline "$rc" "selftest, dry" >> "$STATUS"
  [ "$rc" = 0 ] && info "server-offline: PASS" || info "server-offline: FAIL rc=$rc"
  return "$rc"
}

# runs server_test.py and records the result; <name> <arguments of server_test.py run...>
server_step() {
  local name=$1
  shift
  local out start rc
  out="$CONSOLE/$name-$(date +%Y%m%d-%H%M%S).out"
  start=$(date +%s)
  info "$name: server_test.py run $* ${HH_SERVER_TEST_ARGS:-} (console: $out)"
  # shellcheck disable=SC2086
  python3 "$ROOT/handover/server_test.py" run --env-file "$HH_ENV" --out "$HH_DATA" --image "$HH_SERVER_IMAGE" \
    --name "$name" "$@" ${HH_SERVER_TEST_ARGS:-} 2>&1 | tee "$out"
  rc=${PIPESTATUS[0]}
  printf '%s\t%s\t%s\t%ss\t%s\n' "$(date '+%F %T')" "$name" "$rc" "$(($(date +%s) - start))" "$*" >> "$STATUS"
  case $rc in
    0) info "$name: PASS" ;;
    1) info "$name: FAIL: a criterion failed, see the summary above" ;;
    3) info "$name: ABORTED for safety: stop all tests, run '$0 collect' and send the archive" ;;
    *) info "$name: ERROR rc=$rc" ;;
  esac
  inflight_warning "$name" "$out" "use a slower URL (HARNESS_INFLIGHT_URL, see slow-http)"
  return "$rc"
}

server_live() {
  cmd_check
  need python3
  lock "$HH_SERVER_IMAGE" server-build
  server_step "$@"
}

fake_count() {
  local n=${HH_FAKE_SESSION_COUNT:-4}
  printf '%s' "$n" | grep -Eq '^[0-9]+$' && [ "$n" -ge 2 ] && [ "$n" -le 100 ] ||
    die "HH_FAKE_SESSION_COUNT must be a number from 2 to 100"
  info "WARNING: the server acts as if the bot had $n main sessions; test bots only, their keys may be invalidated" >&2
  printf '%s' "$n"
}
cmd_server_handover() {
  local n
  n=$(fake_count) || exit 2
  # plan 11.7 A1: at least 50 handovers
  server_live server-handover --expect=hot --count=50 --fake-session-count="$n"
}
cmd_server_control() {
  local n
  n=$(fake_count) || exit 2
  server_live server-control --expect=control --count=5 --fake-session-count="$n" \
    --test-hooks=successor_key_timeout_seconds=0
}
# a cold restart waits until the active requests are finished (up to the drain timeout of 30 s), so an in-flight request
# would only delay the cut and could make the restart fail; A5 doesn't need one
cmd_server_cold() { server_live server-cold --expect=cold --count=3 --fake-session-count=0 --inflight=none; }
# a bot with 1 main session is handed over too, with 2 main sessions during the overlap (RESTARTS.md, "When it applies")
cmd_server_hot_1_session() {
  info "WARNING: the bot under test has 2 main sessions during every handover, one more than its server allows; test bots only, their keys may be invalidated" >&2
  server_live server-hot-1-session --expect=hot --count=20 --fake-session-count=0
}

cmd_server_all() {
  cmd_check || exit 2
  local step
  for step in server-offline server-handover server-hot-1-session server-control server-cold; do
    bash "$0" "$step" || {
      local rc=$?
      info "server-all: stopped at $step (rc=$rc); see '$0 status'"
      exit $rc
    }
  done
  info "server-all: every step passed; run '$0 collect'"
}

cmd_all() {
  cmd_check || exit 2
  local step url
  url=$(env_get HARNESS_INFLIGHT_URL) || url=
  for step in offline stage0 overlap subscribe handover_upload handover_url handover_delayed handover_400; do
    if [ $step = handover_url ] && [ -z "$url" ]; then
      info "handover-url: skipped, HARNESS_INFLIGHT_URL isn't set"
      continue
    fi
    # each step runs in its own process, so that its lock is released before the next one
    bash "$0" "$(echo $step | tr _ -)" || {
      local rc=$?
      info "all: stopped at $step (rc=$rc); see '$0 status'"
      exit $rc
    }
  done
  info "all: every step passed; run the soak ('$0 soak', 2 h, or '$0 soak 86400 600' for 24 h), then '$0 collect'"
}

cmd_status() {
  [ -f "$STATUS" ] && { echo "time	step	rc	duration	arguments"; cat "$STATUS"; } || echo "no results yet"
  local last
  last=$(ls -t "$CONSOLE"/*.out 2> /dev/null | head -n 1)
  [ -n "$last" ] || return 0
  echo "== latest console: $last"
  grep -E 'NOW:' "$last" | tail -n 3
  tail -n 8 "$last"
  if [ -d "$HH_DATA/.lock" ]; then
    echo "== a run is in progress (pid $(cat "$HH_DATA/.lock/pid" 2> /dev/null))"
  fi
}

cmd_analyze() {
  [ $# -ge 1 ] || die "usage: $0 analyze <events-....jsonl in $HH_DATA> [--unconfirmed-ok=1]"
  local name
  name=$(basename "$1")
  shift
  [ -f "$HH_DATA/$name" ] || die "no $HH_DATA/$name"
  lock
  run_step "analyze-${name%.jsonl}" analyze "/data/$name" "$@"
}

cmd_collect() {
  need tar
  [ -d "$HH_DATA" ] || die "no $HH_DATA"
  local stamp stage name f n total=0
  stamp=$(date +%Y%m%d-%H%M%S)
  stage=$(mktemp -d)
  mkdir -p "$stage/handover-results-$stamp"
  local dst="$stage/handover-results-$stamp"
  for f in "$HH_DATA"/summary-* "$HH_DATA"/events-* "$HH_DATA"/tdlib-* "$STATUS"; do
    [ -f "$f" ] && cp "$f" "$dst/"
  done
  [ -d "$CONSOLE" ] && cp -R "$CONSOLE" "$dst/console"
  # the server tests: events, the server's log (redacted by server_test.py and again below) and the summary
  for f in "$HH_DATA"/server-*; do
    [ -d "$f" ] && cp -R "$f" "$dst/"
  done
  {
    echo "collected: $(date '+%F %T %z')"
    echo "host: $(uname -srm)"
    docker version --format 'docker: client {{.Client.Version}}, server {{.Server.Version}}' 2> /dev/null
    docker image inspect "$HH_IMAGE" --format 'image: {{.Id}} {{.Created}}' 2> /dev/null
    docker image inspect "$HH_SERVER_IMAGE" --format 'server test image: {{.Id}} {{.Created}}' 2> /dev/null
    echo "commit: $(git -C "$ROOT" rev-parse HEAD 2> /dev/null)"
  } > "$dst/sysinfo.txt"
  # secrets must never leave this machine: redact them in the copies, if any appear
  for name in HARNESS_BOT_TOKEN HARNESS_POSTER_TOKEN HARNESS_API_HASH; do
    S=$(env_get "$name") || S=
    [ ${#S} -ge 16 ] || continue
    n=$(grep -rlF -- "$S" "$dst" 2> /dev/null | wc -l | tr -d ' ')
    if [ "$n" -gt 0 ]; then
      grep -rlF -- "$S" "$dst" | while read -r f; do S="$S" perl -pi -e 's/\Q$ENV{S}\E/<redacted>/g' "$f"; done
      total=$((total + n))
    fi
  done
  S=
  if [ -n "$(grep -rlE '[0-9]{8,10}:[A-Za-z0-9_-]{35}' "$dst" 2> /dev/null)" ]; then
    echo "WARNING: something that looks like a bot token remains in:"
    grep -rlE '[0-9]{8,10}:[A-Za-z0-9_-]{35}' "$dst"
  fi
  tar -czf "$HH_DATA/handover-results-$stamp.tar.gz" -C "$stage" "handover-results-$stamp"
  rm -rf "$stage"
  echo "secrets redacted (files x secrets): $total"
  echo "archive: $HH_DATA/handover-results-$stamp.tar.gz ($(du -h "$HH_DATA/handover-results-$stamp.tar.gz" | cut -f1))"
}

cmd_reset_bot() {
  lock
  local dst
  dst="$HH_DATA/reset-$(date +%Y%m%d-%H%M%S)"
  mkdir -p "$dst"
  for f in bot-0 bot-1 bot-db files; do
    [ -e "$HH_DATA/$f" ] && mv "$HH_DATA/$f" "$dst/"
  done
  echo "moved the harness database of the bot under test to $dst; the next stage0 logs in again"
}

command=${1:-help}
[ $# -gt 0 ] && shift
case $command in
  help | -h | --help) cmd_help ;;
  init-env) cmd_init_env ;;
  check) cmd_check ;;
  ids) cmd_ids ;;
  set) cmd_set "$@" ;;
  set-secret) cmd_set_secret "$@" ;;
  cloud-logout-t) cmd_cloud_logout_t ;;
  build) cmd_build "$@" ;;
  slow-http) cmd_slow_http "$@" ;;
  prod-stage0) cmd_prod_stage0 "$@" ;;
  offline) cmd_offline ;;
  stage0) cmd_stage0 ;;
  overlap) cmd_overlap ;;
  soak) cmd_soak "$@" ;;
  subscribe) cmd_subscribe ;;
  handover-upload) cmd_handover_upload ;;
  handover-url) cmd_handover_url ;;
  handover-delayed) cmd_handover_delayed ;;
  handover-400) cmd_handover_400 ;;
  overlap-reserve) cmd_overlap_reserve ;;
  handover-reserve) cmd_handover_reserve ;;
  handover-reserve-control) cmd_handover_reserve_control ;;
  resize) cmd_resize ;;
  server-build) cmd_server_build "$@" ;;
  server-offline) cmd_server_offline ;;
  server-handover) cmd_server_handover ;;
  server-hot-1-session) cmd_server_hot_1_session ;;
  server-control) cmd_server_control ;;
  server-cold) cmd_server_cold ;;
  server-all) cmd_server_all ;;
  all) cmd_all ;;
  status) cmd_status ;;
  analyze) cmd_analyze "$@" ;;
  collect) cmd_collect ;;
  reset-bot) cmd_reset_bot ;;
  *) die "unknown command $command; see '$0 help'" ;;
esac
