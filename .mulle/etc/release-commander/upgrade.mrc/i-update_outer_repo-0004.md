Update version strings in the outer `mulle-clang-X.Y.Z` repo.

The outer directory (fresh copy vs in-place) was already chosen in the
*Prepare working directory (in-place or copy)* task. Run this task in the
selected directory (`MULLE_CLANG_DIR`); no copy happens here.

## Steps

1. The `migrate-to-next-release` script already updated `clang/bin/migrate-to-next-release`
   and the outer copy. Verify:
   ```bash
   grep '^NEW_LLVM_TAG=' mulle-clang-project/../migrate-to-next-release
   ```

2. Run the version string update script (this also bumps the `VERSION`
   default in the cmake scripts):
   ```bash
   OLD_VERSION=<old-version> NEW_VERSION=<new-version> \
     bash mulle-clang-project/.mulle/etc/release-commander/upgrade.mrc/s-update_outer_repo-0004.sh
   ```
   This replaces version strings in `BUILD-AND-TEST.md`, the outer
   `migrate-to-next-release`, and the `VERSION` default in all cmake scripts.
   The mulle-clang version is `<llvm-version>.<mulle-patch>`. The mulle patch
   component (4th number) **resets to `0` on every llvm upgrade**; it is only
   incremented by mulle patch/feature releases on the same llvm baseline.

3. Delete the stale build directory (it references old paths) and reconfigure:
   ```bash
   rm -rf build
   mkdir build && cd build
   cmake -G Ninja \
     -DLLVM_ENABLE_PROJECTS="clang;clang-tools-extra" \
     -DLLVM_ENABLE_RUNTIMES="compiler-rt" \
     -DLLVM_TARGETS_TO_BUILD="X86;ARM;AArch64;WebAssembly" \
     -DCLANG_VENDOR=mulle \
     -DCMAKE_BUILD_TYPE=Release \
     ../mulle-clang-project/llvm
   ```
   A full reconfigure is needed whenever the outer directory path changes.
   `s-build_and_test-0005.sh` later builds `"${MULLE_CLANG_DIR}/build"`.

4. Commit the inner repo changes (the cmake scripts live in
   `mulle-clang-project`, which is a git repo; the outer directory itself
   typically has no git repo):
   ```bash
   cd mulle-clang-project
   git add -A && git commit -m "Bump version strings to <new-version>"
   ```

## Out of scope — do NOT bump these here

These intentionally keep older version strings; updating them at upgrade
time causes divergence or false conflicts. They are owned by the release
workflow (`release.mrc`) or by upstream LLVM:

- **Homebrew formula** `.github/workflows/mulle-clang-project.rb` — version,
  tarball URL/sha and bottle names are staged/promoted at release time.
- **`release.mrc` run state and docs** `.mulle/etc/release-commander/release.mrc/`
  (`db.json` `MULLE_CLANG_PROJECT_TAG`/`MULLE_CLANG_BRANCH`/`PWD`, release-notes
  scripts, `(e.g. 22.1.8.7)` examples) — set for each release.
- **CI example description strings** in `.github/workflows/{bottle,debs,debian-debs}.yml`
  and `{bottle,deb,debian-deb}-build.sh` — documentation only.
- **Upstream container Dockerfiles** `.github/workflows/containers/*/Dockerfile`
  — pinned by upstream LLVM (still `22.1.4`/`22.1.0` even at `llvmorg-23.1.3`);
  editing them diverges from upstream and requires recomputing the Windows
  checksum.
- **`mulle-clang-cpack`** (separate repo, `create-deb`'s `VERSION` default)
  — updated by `release.mrc`'s "Prepare mulle-clang-cpack" task.

Also ignore any file that is **not tracked in git** — those are local working
files, not part of the repo or the migration.