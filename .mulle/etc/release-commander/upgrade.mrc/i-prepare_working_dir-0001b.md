Prepare the working directory for the upgrade, before any migration or
build work happens.

This task runs immediately after *Determine upgrade target version* and
**before** `migrate-to-next-release`. It decides whether the upgrade is
performed in the current outer directory or in a fresh copy of it, so the
previous release directory can be kept untouched as a reference.

## Steps

1. From step 1 take `NEW_LLVM_TAG` (e.g. `llvmorg-23.1.3`). The new
   mulle-clang version is the tag without the `llvmorg-` prefix
   (`23.1.3`).

2. Decide the mode:
   - If `UPGRADE_WORKDIR_MODE` is set (`copy` or `inplace`), use it
     without asking. This is what non-interactive / CI runs should set.
   - Otherwise **ASK THE USER** which they prefer:
     - **copy** — create a fresh `mulle-clang-<new-version>` directory
       and work there, leaving the current `mulle-clang-<old-version>`
       directory untouched as a reference, or
     - **in-place** — keep working in the current
       `mulle-clang-<old-version>` directory.

3. **Check free space before recommending.** A copy needs roughly the
   size of the current outer directory (`du -sh "${MULLE_CLANG_DIR}"`,
   several GB because of LLVM's `.git`). Check the free space on the
   parent directory (`df -P "${MULLE_CLANG_DIR}/.."`).

   - Plenty of free space → recommend **copy**.
   - Not enough room (or on a CI runner / ephemeral disk) → recommend
     **in-place**. Never suggest deleting data you did not create.

   The script performs the same check and refuses to copy when space is
   insufficient, so an accidental `copy` cannot fill the disk.

4. Act on the decision:

   **copy**
   ```bash
   MODE=copy \
   MULLE_CLANG_DIR=<current outer dir> \
   NEW_VERSION=<new-version> \
     bash s-prepare_working_dir-0001b.sh
   ```

   **in-place**
   ```bash
   MODE=inplace \
   MULLE_CLANG_DIR=<current outer dir> \
   NEW_VERSION=<new-version> \
     bash s-prepare_working_dir-0001b.sh
   ```

5. The script prints the resulting `MULLE_CLANG_DIR`. **If it changed,
   update `environmentVariables.MULLE_CLANG_DIR` (and `PWD`, pointing at
   the same directory's `mulle-clang-project`) in `db.json` so all
   following tasks operate in the new directory.

Never rename or delete the old directory.

## Notes

- `cp -a` copies the whole outer directory (source clone + build +
  auxiliary files). LLVM's `.git` history dominates the size.
- The fresh copy inherits the current git branches/tags of the source
  clone, so migration work already committed is carried over.
- In-place is the correct choice when disk space is tight or when the
  workspace is disposable (for example a CI/GitHub runner checkout).
