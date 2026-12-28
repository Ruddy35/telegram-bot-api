#!/bin/bash
#
# Distributed under the Boost Software License, Version 1.0. (See accompanying
# file LICENSE_1_0.txt or copy at http://www.boost.org/LICENSE_1_0.txt)
#
# Checks how CMake applies td-patches and checks td-patches 0003, 0004, 0005 and 0008, needed by hot handovers, on
# scratch copies of the repository with an unpatched copy of TDLib: a tree patched by CMake configures twice; a tree
# without a patch or without a patch file fails; a tree patched manually configures with
# -DTELEGRAM_BOT_API_APPLY_TD_PATCHES=OFF, unless it has a former version of 0005: of the release v10.3.3 (the commit
# 8d8eea1), v10.3.4 (the commit b5ac5d7), v10.3.5 (the commit 5df0847), v10.3.6 (a7af5ed: it rejects the answer to a
# repair, which can have the only copy of a message) or v10.3.8 (25ad0c2: it drops the answer to a repeated send), the
# former version of 0003 or 0008 of v10.3.5,
# the version of 0008 of the first, the second, the third or the fourth step of RC2 (the commits 392f2b7, 11e6d5b,
# 20f7627 and bc7d42d) or of its review fixes (the commit 6ca5df5, without a getDifference after every continuation)
# and of the rounds of its final verification (73f9f8a, 1ad0393, 7d63c99: without the skip of applied updates with QTS
# and the bounds of the journal of the relay; 11b199f: without PTS of channels kept at the cut state; e2773f7: without
# the containers, which a getDifference passed, on sessions, which continue nothing) or of the release v10.3.6 (a7af5ed:
# auth.dropTempAuthKeys keeps the former temporary key of a continued session after its renewal) or v10.3.8 (25ad0c2: an
# update older than all remembered ones fails a main session) or of the draft after it (69d3e00: 3 closed connections
# give a continued session up), or the version of 0003 of v10.3.6 (a7af5ed: the next instance doesn't continue #1 of a bot with session_count 2, and the reset of
# xkeep_temp_auth_keys causes no auth.dropTempAuthKeys) or the version of 0005 of the third step or of the fix of the
# repairs (100697f: a cold start loses the skipped updates of channels made after it), which must be in the history of the
# repository. Only CMake runs, nothing is built.
#
# Usage: test/handover/guard_check.sh <unpatched TDLib directory> <empty work directory>
#
set -u
if [ $# -ne 2 ]; then
  echo "Usage: $0 <unpatched TDLib directory> <empty work directory>"
  exit 2
fi
td_dir=$(cd "$1" && pwd)
work=$(mkdir -p "$2" && cd "$2" && pwd)
root=$(cd "$(dirname "$0")/../.." && pwd)
failures=0

# configure <name> <patches applied manually> <the patch file to delete or ''> <expected: ok or the missing patch>
#   [<the commit, whose versions of the patches are applied manually> [<only these patches of the commit>]]
check() {
  local name=$1 patches=$2 deleted=$3 expected=$4 revision=${5:-} from_revision=${6:-$2}
  local src=$work/$name/src
  rm -rf "${work:?}/$name" && mkdir -p "$src" "$work/$name/build"
  (cd "$root" && git ls-files -z --cached --others --exclude-standard | grep -zv '^td$' | xargs -0 cp --parents -t "$src")
  cp -a "$td_dir/." "$src/td/"
  local args=()
  if [ -n "$patches" ]; then
    args=(-DTELEGRAM_BOT_API_APPLY_TD_PATCHES=OFF)
    for p in $patches; do
      if [ -n "$revision" ] && [[ " $from_revision " == *" $p "* ]]; then
        local file
        file=$(cd "$src/td-patches" && echo "$p"-*.patch)
        git -C "$root" show "$revision:td-patches/$file" > "$src/td-patches/$file" ||
          echo "$name: the patch $p of $revision wasn't found"
      fi
      (cd "$src/td" && patch -p1 -s < "$src"/td-patches/"$p"-*.patch) || echo "$name: the patch $p wasn't applied"
    done
  fi
  if [ -n "$deleted" ]; then
    rm "$src"/td-patches/"$deleted"-*.patch
  fi
  local result=ok
  (cd "$work/$name/build" && cmake "${args[@]}" "$src" > "$work/$name.log" 2>&1) || result=failed
  if [ $result = ok ] && [ -z "$patches" ]; then
    # the second configuration of the same tree must skip the applied patches
    (cd "$work/$name/build" && cmake "$src" > "$work/$name-again.log" 2>&1) || result="failed again"
  fi
  local missing
  missing=$(grep -o "TDLib sources don't contain td-patches/[0-9a-z-]*" "$work/$name.log" | head -n 1 | sed 's|.*td-patches/||')
  local outcome=$result
  if [ $result = failed ] && [ -n "$missing" ]; then
    outcome=$missing
  fi
  if [ "$outcome" = "$expected" ]; then
    echo "PASSED $name: $outcome"
  else
    echo "FAILED $name: $outcome instead of $expected; see $work/$name.log"
    failures=$((failures + 1))
  fi
}

check applied-by-cmake "" "" ok
check only-0001-0002 "0001 0002" "" 0003-hot-handover-sessions
check without-0004 "0001 0002 0003" "" 0004-successor-temp-key
check without-0005 "0001 0002 0003 0004" "" 0005-deliver-skipped-messages
check without-0008 "0001 0002 0003 0004 0005" "" 0008-continue-main-sessions
check applied-manually "0001 0002 0003 0004 0005 0008" "" ok
check former-0005-applied-manually "0001 0002 0003 0004 0005" "" 0005-deliver-skipped-messages 8d8eea1 0005
check v10.3.4-0005-applied-manually "0001 0002 0003 0004 0005" "" 0005-deliver-skipped-messages b5ac5d7 0005
check v10.3.5-0005-applied-manually "0001 0002 0003 0004 0005" "" 0005-deliver-skipped-messages 5df0847 0005
check v10.3.6-0005-applied-manually "0001 0002 0003 0004 0005" "" 0005-deliver-skipped-messages a7af5ed 0005
check v10.3.8-0005-applied-manually "0001 0002 0003 0004 0005" "" 0005-deliver-skipped-messages 25ad0c2 0005
check v10.3.5-0008-applied-manually "0001 0002 0003 0004 0005 0008" "" 0008-continue-main-sessions 5df0847 0008
check v10.3.5-0003-applied-manually "0001 0002 0003 0004 0005 0008" "" 0003-hot-handover-sessions 5df0847 0003
check step1-0008-applied-manually "0001 0002 0003 0004 0005 0008" "" 0008-continue-main-sessions 392f2b7 0008
check step2-0008-applied-manually "0001 0002 0003 0004 0005 0008" "" 0008-continue-main-sessions 11e6d5b 0008
check step3-0005-applied-manually "0001 0002 0003 0004 0005" "" 0005-deliver-skipped-messages 20f7627 0005
check step3-0008-applied-manually "0001 0002 0003 0004 0005 0008" "" 0008-continue-main-sessions 20f7627 0008
check step4-0008-applied-manually "0001 0002 0003 0004 0005 0008" "" 0008-continue-main-sessions bc7d42d 0008
check review-0008-applied-manually "0001 0002 0003 0004 0005 0008" "" 0008-continue-main-sessions 6ca5df5 0008
check round2-0008-applied-manually "0001 0002 0003 0004 0005 0008" "" 0008-continue-main-sessions 73f9f8a 0008
check round3-0008-applied-manually "0001 0002 0003 0004 0005 0008" "" 0008-continue-main-sessions 1ad0393 0008
check round3b-0008-applied-manually "0001 0002 0003 0004 0005 0008" "" 0008-continue-main-sessions 7d63c99 0008
check round3c-0008-applied-manually "0001 0002 0003 0004 0005 0008" "" 0008-continue-main-sessions 11b199f 0008
check round3d-0008-applied-manually "0001 0002 0003 0004 0005 0008" "" 0008-continue-main-sessions e2773f7 0008
check v10.3.6-0008-applied-manually "0001 0002 0003 0004 0005 0008" "" 0008-continue-main-sessions a7af5ed 0008
check v10.3.8-0008-applied-manually "0001 0002 0003 0004 0005 0008" "" 0008-continue-main-sessions 25ad0c2 0008
check draft-0008-applied-manually "0001 0002 0003 0004 0005 0008" "" 0008-continue-main-sessions 69d3e00 0008
check v10.3.6-0003-applied-manually "0001 0002 0003 0004 0005 0008" "" 0003-hot-handover-sessions a7af5ed 0003
check repair-0005-applied-manually "0001 0002 0003 0004 0005" "" 0005-deliver-skipped-messages 100697f 0005
check deleted-0003-file "" 0003 0003-hot-handover-sessions
check deleted-0004-file "" 0004 0004-successor-temp-key
check deleted-0005-file "" 0005 0005-deliver-skipped-messages
check deleted-0008-file "" 0008 0008-continue-main-sessions
if [ $failures -eq 0 ]; then
  echo "ALL CHECKS PASSED"
fi
exit $failures
