# Patches of TDLib

The server needs small changes of TDLib sources (`td/`). The submodule `td` points to the original commit of TDLib,
and the patches are applied to it when the build is configured.

| Patch | Changes |
|---|---|
| `0001-memory-object-counts.patch` | Adds the method `getMemoryObjectCounts`, which returns the numbers of files, chats, messages, users, media and other objects in memory of an instance, and allows bots to use `getStorageStatisticsFast`. Needed for the metrics `tgbotapi_bot_tdlib_objects`, `tgbotapi_bot_storage_bytes` and `tgbotapi_bot_storage_files` |
| `0002-container-retired-slots.patch` | Fixes `td::Container`: a slot, which isn't reused anymore because its 32-bit generation overflowed after 16777215 releases, was counted by `size()` and `empty()` and listed by `ids()` and `for_each` forever. Needed for graceful restarts, which wait for `Client::handlers_.empty()`, and for webhook connections, which are opened while `WebhookActor::connections_.size()` is below the needed number |
| `0003-hot-handover-sessions.patch` | Options for hot handovers ([RESTARTS.md](../RESTARTS.md#hot-handover)): `xsingle_main_session` (one main session per DC), `xreserved_main_session_count` (main sessions left to the other instance of the bot), `xkeep_temp_auth_keys` (no `auth.dropTempAuthKeys` while the other instance uses its keys) and `xinvoke_without_updates` (the retired instance: its connections aren't subscribed to updates, its update state isn't saved anymore and the QTS acknowledged to the server is capped at the saved one). Main sessions are numbered and save their temporary keys as for `session_count`, also while an instance uses fewer of them. Also changes the number of main sessions of a running instance gracefully, see below |
| `0004-successor-temp-key.patch` | Options `xprepare_successor_key` and `xsuccessor_key_ready`: before a hot handover the old instance creates, binds and saves the temporary key of the only main session of the new instance in a separate short-lived session, so that the new instance connects without creating one; the key is saved with its server salts, so that the first message of the new instance has a valid salt and needs no `bad_server_salt` round trip; the new instance saves the key under the name of its main session `#0` for its later starts, and while it has `xsingle_main_session` its main sessions don't load the keys saved under their names, which the old instance uses |

The patch `0001` only reads sizes of containers and maintains a counter of loaded messages. Except for allowing
`getStorageStatisticsFast` for bots, it doesn't change behavior of TDLib. The patch `0002` changes only
`tdutils/td/utils/Container.h`: retired slots are still never reused, but they are no longer counted or listed, and no
identifier refers to them. It also fixes the same error in TDLib: after an overflow `NetQueryDelayer` would crash when
it is closed, and the file managers, which wait until their containers are empty, would never let the instance close.
It isn't specific to the server and can be proposed to TDLib; delete it when TDLib contains an equivalent fix.

The patches `0003` and `0004` change nothing while their options aren't set, with one exception: with `0003` a change
of the number of main sessions of a running instance, for example, when the Telegram server changes `tmp_sessions`, no
longer closes all main sessions and executes every query in flight twice; queries in flight finish in their own
sessions, only the number of sessions changes, and TDLib logs the warning `Change session_count from <a> to <b>`. A
change of `use_pfs` or the destruction of the auth key still recreates all sessions. The server sets every option of
these patches explicitly at every start of an instance, also without `--tdlib-restart-hot-handover`, because TDLib
saves options in its database.

The patch `0003` contains the former drafts `0003-hot-handover-sessions.patch` and `0004-elastic-main-sessions.patch`
of `handover/`, merged because the second one changes lines added by the first one, so the reverse check of the first
one, which makes CMake skip an applied patch, failed after both were applied. The patch `0004` is the successor key,
which was draft `0005` of the TDLib research; the draft `0005-fresh-temp-keys-while-kept.patch` of
[docs/hot-handover/evidence/elastic](../docs/hot-handover/evidence/elastic/README.md) wasn't adopted, because with one
reserved main session the new instance never uses the keys of the old one while it is alive.

`Container.h` is included by more than half of the sources of `tdcore`, so the first build after the patch `0002` is
applied to an existing build directory recompiles most of TDLib: with TDLib 1.8.67 (bc9c263) 207 files of `tdcore` and
8 files of the server, about 30 minutes of CPU time in a Release build with GCC 13.

## How the patches are applied

CMake applies every `*.patch` in the order of names with `git apply` during configuration. An already applied patch
is skipped, so CMake can be run again. If a patch can't be applied, the configuration fails.

The applied patches change files inside the submodule `td`; `.gitmodules` sets `ignore = dirty` for it, so `git status`
doesn't show the submodule as modified because of them. Changes of the commit of the submodule are still shown.

`git` is needed. The patches are applied with a separate empty git directory in the build directory, so they are
applied in the same way whether `td` is a submodule, a plain directory or a copy without the parent `.git`, for
example, after `COPY .` in Docker.

Without `git` apply the patches manually and pass `-DTELEGRAM_BOT_API_APPLY_TD_PATCHES=OFF` to CMake:

```
cd td && for p in ../td-patches/*.patch; do
  patch -p1 --dry-run < "$p" && patch -p1 < "$p" || { echo "Failed to apply $p"; break; }
done
```

The patches are applied only when CMake runs. Then CMake also checks, whether patches are applied by it or manually,
that `td/tdutils/td/utils/Container.h` contains the changes of every function changed by the patch `0002`, because
without it the server compiles, but graceful restarts and webhooks of long-running bots stop working; otherwise the
configuration fails with "TDLib sources don't contain td-patches/0002-container-retired-slots.patch". In the same way
CMake always requires a changed line of each of the patches `0003` and `0004` in `td/td/telegram/`, because without
them TDLib ignores the options, which the server sets for hot handovers, and the old and the new instance of a bot
would open more main sessions than a handover needs: for a bot with `session_count` 2 or more, more than the Telegram
server allows, which makes it invalidate the key of the bot (a bot with `session_count` 0 or 1 has 2 main sessions
during a handover even with the patches, see [RESTARTS.md](../RESTARTS.md#when-it-applies)); deleting one of these
patches makes the configuration fail. If changes in `td/` are reverted after
the configuration, run CMake again; otherwise the build fails because of the missing `getMemoryObjectCounts`, or, for
the patch `0002`, the build succeeds, but `container-test` fails; `test/run_all.sh` runs it.

## After a patch changed

A changed patch doesn't apply to a `td/` that has its former version applied: the reverse check of the new version,
which makes CMake skip an applied patch, fails, and so does the forward apply, so the configuration fails with
"Failed to apply ... to TDLib sources". This happens, for example, after a pull in a checkout that was configured before
the patch `0004` started to save the server salts with the key: its `td/` has the former `0004`. Revert all patches and
run CMake again, which applies every patch to the original sources:

```
git -C td checkout .
```

`git -C td checkout .` reverts them all, because no patch adds a file. Docker builds copy `td/` of the checkout as it
is (`COPY . .` in `Dockerfile`, `handover/Dockerfile` and `handover/server-test.Dockerfile`), so revert the patches in
that checkout before `docker build`, also before `handover/run_tests.sh build` or `server-build`; the check of
`server-build` for a clean checkout ignores the changes that the patches make inside `td/`.

## Updating TDLib

1. Revert the patches: `git -C td checkout .`
2. Update the submodule as usual.
3. Run CMake. If a patch can't be applied, change `td/` manually and recreate the patch from the changes of its files,
   keeping the description at its beginning. For the patches `0001` and `0002` this works because they change files,
   which no other patch changes, so a new change of such a file, for example, a new method in `td_api.tl` or
   `Requests.cpp`, must be added to that patch:

   ```
   p=td-patches/0001-memory-object-counts.patch
   files=$(sed -n 's|^diff --git a/\([^ ]*\) .*|\1|p' $p)
   git -C td diff -- $files > /tmp/diff && { sed '/^diff --git/,$d' $p; cat /tmp/diff; } > /tmp/patch \
     && mv /tmp/patch $p
   ```

   The patches `0003` and `0004` share `OptionManager.cpp` and `SessionMultiProxy.cpp/.h`, so recreate them in order
   on a tree, where only the earlier patches are applied, for example, in a scratch git repository of `td/`: commit the
   tree with `0001` and `0002` applied, fix and commit `0003`, then `0004`, and write each patch as its description
   followed by `git diff` of its commit. A change of `0004` must stay outside the changed lines of `0003` and their 3
   lines of context; otherwise the reverse check of `0003` fails, and a second run of CMake on the same tree fails
   with "Failed to apply ... 0003-hot-handover-sessions.patch". Run CMake twice on a fresh copy of `td/` to check it.

   If `0002-container-retired-slots.patch` can't be applied because TDLib changed `Container.h`, check first whether
   TDLib fixed the error itself: delete the patch, which also disables the check of `Container.h` by CMake, run CMake,
   build and run `container-test`. If the test passes, the patch isn't needed anymore. The test also checks details of
   this patch, for example, that a new object takes a new slot after an overflow, so if a fix of TDLib fails it, check
   what matters: after 16777215 releases of a slot `size()`, `empty()`, `ids()` and `for_each` must not count or list
   it, and its identifiers must find nothing.
4. Run `test/run_all.sh <build dir>`; for the patches `0003` and `0004` also run the offline tests of `handover/`
   (`handover/README.md`).
