# Patches of TDLib

The server needs small changes of TDLib sources (`td/`). The submodule `td` points to the original commit of TDLib,
and the patches are applied to it when the build is configured.

| Patch | Changes |
|---|---|
| `0001-memory-object-counts.patch` | Adds the method `getMemoryObjectCounts`, which returns the numbers of files, chats, messages, users, media and other objects in memory of an instance, and allows bots to use `getStorageStatisticsFast`. Needed for the metrics `tgbotapi_bot_tdlib_objects`, `tgbotapi_bot_storage_bytes` and `tgbotapi_bot_storage_files` |
| `0002-container-retired-slots.patch` | Fixes `td::Container`: a slot, which isn't reused anymore because its 32-bit generation overflowed after 16777215 releases, was counted by `size()` and `empty()` and listed by `ids()` and `for_each` forever. Needed for graceful restarts, which wait for `Client::handlers_.empty()`, and for webhook connections, which are opened while `WebhookActor::connections_.size()` is below the needed number |

The patch `0001` only reads sizes of containers and maintains a counter of loaded messages. Except for allowing
`getStorageStatisticsFast` for bots, it doesn't change behavior of TDLib. The patch `0002` changes only
`tdutils/td/utils/Container.h`: retired slots are still never reused, but they are no longer counted or listed, and no
identifier refers to them. It also fixes the same error in TDLib: after an overflow `NetQueryDelayer` would crash when
it is closed, and the file managers, which wait until their containers are empty, would never let the instance close.
It isn't specific to the server and can be proposed to TDLib; delete it when TDLib contains an equivalent fix.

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
configuration fails with "TDLib sources don't contain td-patches/0002-container-retired-slots.patch". If changes in `td/` are reverted after
the configuration, run CMake again; otherwise the build fails because of the missing `getMemoryObjectCounts`, or, for
the patch `0002`, the build succeeds, but `container-test` fails; `test/run_all.sh` runs it.

## Updating TDLib

1. Revert the patches: `git -C td checkout .`
2. Update the submodule as usual.
3. Run CMake. If a patch can't be applied, change `td/` manually and recreate the patch from the changes of its files,
   keeping the description at its beginning. This works only because the patches change different files, so a new
   change of a file, which is changed by a patch, for example, a new method in `td_api.tl` or `Requests.cpp`, must be
   added to that patch:

   ```
   p=td-patches/0001-memory-object-counts.patch
   files=$(sed -n 's|^diff --git a/\([^ ]*\) .*|\1|p' $p)
   git -C td diff -- $files > /tmp/diff && { sed '/^diff --git/,$d' $p; cat /tmp/diff; } > /tmp/patch \
     && mv /tmp/patch $p
   ```

   If `0002-container-retired-slots.patch` can't be applied because TDLib changed `Container.h`, check first whether
   TDLib fixed the error itself: delete the patch, which also disables the check of `Container.h` by CMake, run CMake,
   build and run `container-test`. If the test passes, the patch isn't needed anymore. The test also checks details of
   this patch, for example, that a new object takes a new slot after an overflow, so if a fix of TDLib fails it, check
   what matters: after 16777215 releases of a slot `size()`, `empty()`, `ids()` and `for_each` must not count or list
   it, and its identifiers must find nothing.
4. Run `test/run_all.sh <build dir>`.
