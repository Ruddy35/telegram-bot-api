#!/bin/sh
#
# Distributed under the Boost Software License, Version 1.0. (See accompanying
# file LICENSE_1_0.txt or copy at http://www.boost.org/LICENSE_1_0.txt)
#
# Runs all tests of the changes of the fork; see VERIFICATION.md. Exits with a non-zero code on the first failure.
#
# Usage: test/run_all.sh <build dir> [<harness build dir>]
#
# <harness build dir> is a build of handover/CMakeLists.txt from the same sources (handover/README.md, "Offline tests"),
# whose TDLib trusts the test RSA key of the fake DC; with it the tests of real TDLib against the fake DC (wire-test,
# continuation-test, successor-key-test) and the end-to-end test of hot handovers, test/restart/continuation_test.py,
# run too, the latter with and without continuation.
#
set -e
if [ $# -ne 1 ] && [ $# -ne 2 ]; then
  echo "Usage: $0 <build dir> [<harness build dir>]"
  exit 2
fi
build=$(cd "$1" && pwd)
harness=
if [ $# -eq 2 ]; then
  harness=$(cd "$2" && pwd)
fi
cd "$(dirname "$0")/.."

cmake --build "$build" --target telegram-bot-api heap-sampler-test container-test handover-test log-tag-test relay-test \
  restart-test-fake-auth restart-test-fake-updates restart-test-fake-dc order-test-server restart-test-world-dc \
  restart-test-world-preload

echo "=== td::Container after an overflow of the generation of a slot"
"$build/container-test"

echo "=== parts of hot handovers: the update gate, deduplication, test hooks, the copy; the detector of missing messages"
"$build/handover-test" telegram-bot-api/Client.cpp

echo "=== the relay of pushes of a hot handover (td-patch 0008): the journal, the subscription, publications on threads"
"$build/relay-test"

echo "=== the log tags of TDLib instances: TDLib doesn't change the tag of a context, which other threads read"
"$build/log-tag-test" td/td/telegram

echo "=== memory accounting with glibc"
"$build/heap-sampler-test"
echo "=== memory accounting with glibc in the audit mode"
TELEGRAM_BOT_API_MEMORY_AUDIT=1 "$build/heap-sampler-test"
jemalloc=$(find /usr/lib /usr/lib64 /usr/local/lib -name 'libjemalloc.so.2' 2>/dev/null | head -n 1)
if [ -n "$jemalloc" ]; then
  echo "=== memory accounting with jemalloc"
  LD_PRELOAD="$jemalloc" "$build/heap-sampler-test"
  echo "=== memory accounting with jemalloc in the audit mode"
  TELEGRAM_BOT_API_MEMORY_AUDIT=1 LD_PRELOAD="$jemalloc" "$build/heap-sampler-test"
else
  echo "=== SKIPPED: memory accounting with jemalloc, because libjemalloc.so.2 isn't found"
fi

echo "=== verification tools and documentation"
python3 test/verify/test_tools.py
python3 test/test_docs.py

echo "=== the switch of a hot handover in every order of its events: the exhaustive model, RC2, v10.3.5, mutations"
python3 test/handover/model/model_check.py

echo "=== every answer and update of TDLib at every step of a hot handover: the server with a fake TDLib"
python3 test/handover/order/order_test.py "$build/order-test-server"

echo "=== server"
python3 test/restart/restart_test.py "$build"
echo "=== server with --tdlib-restart-hot-handover for bots with one main session, whose restarts are hot handovers"
python3 test/restart/restart_test.py "$build" --server-arg=--tdlib-restart-hot-handover
echo "=== hot handovers"
python3 test/restart/hot_handover_test.py "$build"
echo "=== repeated and recovered messages, which TDLib gives the server, through a fake DC; the log tag of instances"
python3 test/restart/repeated_message_test.py "$build"
echo "=== the whole server as in production: two bots with 20 main sessions, random clients, a fake Telegram server, which"
echo "=== behaves as badly as the real one, and handovers; VERIFICATION.md has the longer runs before a release"
python3 test/restart/world.py "$build" --mode storm --seconds 30 --seeds 1-4 --parallel 4
python3 test/restart/world.py "$build" --mode day --hours 1 --seeds 1-2 --parallel 2

if [ -n "$harness" ]; then
  cmake --build "$harness" --target telegram-bot-api restart-test-fake-dc restart-test-hold-read wire-test \
    continuation-test successor-key-test
  scheme=td/td/generate/scheme
  work=$(mktemp -d)
  echo "=== the wire: real TDLib against the fake DC with the session layer (td-patches 0005 and 0008; handover/README.md)"
  "$harness/wire-test" "$work/wire" "$scheme/telegram_api.tl" "$scheme/mtproto_api.tl"
  "$harness/continuation-test" "$work/continuation" "$scheme/telegram_api.tl" "$scheme/mtproto_api.tl"
  "$harness/successor-key-test" "$work/successor-key" "$scheme/telegram_api.tl" "$scheme/mtproto_api.tl"
  echo "=== a day of a bot with random updates, renewals of every temporary key and hot handovers (handover/day_run.h)"
  day_pids=
  for seed in 1 2 3 4; do
    "$harness/continuation-test" "$work/day-$seed" "$scheme/telegram_api.tl" "$scheme/mtproto_api.tl" \
      "--day-seeds=$seed" &
    day_pids="$day_pids $!"
  done
  for pid in $day_pids; do
    wait "$pid"
  done
  rm -rf "$work"
  echo "=== hot handovers end to end: the real server and both TDLib instances against the fake DC, every kind of update"
  echo "=== at every boundary of the phases, the lifetime, cancel and failure paths and a cold start (report RC2, 6.7)"
  python3 test/restart/continuation_test.py "$harness/bot-api" --fail-if-skipped
  echo "=== the same without session continuation"
  python3 test/restart/continuation_test.py "$harness/bot-api" --fail-if-skipped --without-continuation
else
  echo "=== SKIPPED: test/restart/continuation_test.py, because no harness build dir is given"
fi

echo "=== entrypoint of the Docker image; test the image itself with: test/test_docker.py <build dir> --image <image>"
python3 test/test_docker.py "$build"

echo "ALL TESTS PASSED"
