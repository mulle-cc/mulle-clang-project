#!/bin/bash
# Semi-automated: edits migrate script vars, commits, then launches it.
# Requires NEW_LLVM_TAG and NEW_MULLE_DEV_BRANCH as env vars
# (copy them from the output of s-determine_target-0001.sh).
#
# NOTE: Patches clang/bin/migrate-to-next-release, commits, then runs it.
# The migrate script does git checkout internally and aborts on uncommitted
# changes — that's why we commit first.
set -e

: "${NEW_LLVM_TAG:?set NEW_LLVM_TAG}"
: "${NEW_MULLE_DEV_BRANCH:?set NEW_MULLE_DEV_BRANCH}"

: "${MULLE_CLANG_DIR:?set MULLE_CLANG_DIR}"

cd "${MULLE_CLANG_DIR}/mulle-clang-project"

MIGRATE=clang/bin/migrate-to-next-release

# Read current values to use as OLD_*
OLD_LLVM_TAG="$(grep '^NEW_LLVM_TAG=' "${MIGRATE}" | cut -d'"' -f2)"
OLD_MULLE_DEV_BRANCH="$(grep '^NEW_MULLE_DEV_BRANCH=' "${MIGRATE}" | cut -d'"' -f2)"

echo "OLD: ${OLD_LLVM_TAG}  ${OLD_MULLE_DEV_BRANCH}"
echo "NEW: ${NEW_LLVM_TAG}  ${NEW_MULLE_DEV_BRANCH}"

# The bundle's own db.json tracks task status and is expected to be dirty;
# the migration commit below sweeps everything in with `git add -A`. Any
# *other* uncommitted change is unexpected, so abort rather than commit it.
other_dirty="$(git status --porcelain \
  | grep -v 'upgrade\.mrc/db\.json' | grep -v '\.log$' || true)"
if [ -n "${other_dirty}" ]; then
   echo "ERROR: unexpected uncommitted changes — commit them before running:" >&2
   echo "${other_dirty}" >&2
   exit 1
fi

# Patch the script in-place
sed -i \
  -e "s|^OLD_LLVM_TAG=.*|OLD_LLVM_TAG=\"${OLD_LLVM_TAG}\"|" \
  -e "s|^OLD_MULLE_DEV_BRANCH=.*|OLD_MULLE_DEV_BRANCH=\"${OLD_MULLE_DEV_BRANCH}\"|" \
  -e "s|^NEW_LLVM_TAG=.*|NEW_LLVM_TAG=\"${NEW_LLVM_TAG}\"|" \
  -e "s|^NEW_MULLE_DEV_BRANCH=.*|NEW_MULLE_DEV_BRANCH=\"${NEW_MULLE_DEV_BRANCH}\"|" \
  "${MIGRATE}"

# Patch outer repo copy too
OUTER=../migrate-to-next-release
if [ -f "${OUTER}" ]; then
   cp "${MIGRATE}" "${OUTER}"
fi

# Must commit before running: migrate-to-next-release does git checkout internally
git add -A
git commit -m "Prepare migration: ${OLD_LLVM_TAG} → ${NEW_LLVM_TAG}"

bash "${MIGRATE}"