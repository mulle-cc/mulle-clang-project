#!/bin/bash
#
# Update README.md version info.
#
# The README line is:
#   It corresponds to mulle-objc-runtime vX.YY or better (load version N).
#
#   vX.YY    <- MULLE_OBJC_RUNTIME_MIN_VERSION (the compiler's minimum compatible
#               runtime; NOT MULLE_RELEASE_TAG, which is the objc release)
#   load N   <- COMPATIBLE_MULLE_OBJC_RUNTIME_LOAD_VERSION in
#               clang/include/clang/Basic/ObjCRuntime.h
#
# This is an idempotent update: the line is rewritten to the expected text, and
# the commit/push happens only when that actually changes README.md. When it is
# already current, the script proves it (expected line, actual line, and the
# commit that introduced it) and exits 0 -- it does not fabricate a commit.
#
set -euo pipefail

: "${MULLE_OBJC_RUNTIME_MIN_VERSION:?must be set}"
: "${MULLE_OBJC_RUNTIME_LOAD_VERSION:?must be set}"

MIN="${MULLE_OBJC_RUNTIME_MIN_VERSION}"
WANT_LOAD="${MULLE_OBJC_RUNTIME_LOAD_VERSION}"

HEADER="clang/include/clang/Basic/ObjCRuntime.h"
[ -f "${HEADER}" ] || { echo "FAIL: ${HEADER} not found (wrong cwd?)" >&2; exit 1; }

HEADER_LOAD="$( grep -oP 'COMPATIBLE_MULLE_OBJC_RUNTIME_LOAD_VERSION\s+\K\d+' "${HEADER}" )"
echo "header load version: ${HEADER_LOAD}  (bundle expects ${WANT_LOAD})"
if [ "${HEADER_LOAD}" != "${WANT_LOAD}" ]
then
   echo "FAIL: ${HEADER} says load version ${HEADER_LOAD}, bundle expects ${WANT_LOAD}" >&2
   exit 1
fi

EXPECTED="It corresponds to mulle-objc-runtime v${MIN} or better (load version ${WANT_LOAD})."
echo "expected README text: ${EXPECTED}"

# Rewrite whatever version pair is there now (v0.29, v0.31, load 20, ...).
# The trailing period is part of the sentence; consume it so the rewrite does
# not produce "..". Keep no trailing dot in the pattern body.
sed -i -E "s/It corresponds to mulle-objc-runtime v[0-9]+(\.[0-9]+)* or better \(load version [0-9]+\)\.?/${EXPECTED}/" README.md

grep -qF "${EXPECTED}" README.md || {
   echo "FAIL: README.md does not contain the expected line after the rewrite" >&2
   grep -n 'mulle-objc-runtime v' README.md >&2 || true
   exit 1
}

if git diff --quiet -- README.md
then
   echo "README.md already current: no change needed, nothing to commit."
   echo -n "line set by: "; git log -1 --format='%h %ad %s' --date=short -L '/mulle-objc-runtime v/,+1:README.md' 2>/dev/null | head -1
   grep -nF "${EXPECTED}" README.md
   echo "OK: README.md version info is v${MIN} / load version ${WANT_LOAD}"
   exit 0
fi

echo "--- README.md change ---"
git --no-pager diff -- README.md

git add README.md
git commit -m "README: mulle-objc-runtime v${MIN}, load version ${WANT_LOAD}

Co-authored-by: Copilot <223556219+Copilot@users.noreply.github.com>"

branch="$( git branch --show-current )"
for remote in mulle origin
do
   git remote get-url "${remote}" > /dev/null 2>&1 || { echo "WARN: no remote ${remote}, skipping" >&2; continue; }
   git push "${remote}" "${branch}"
done

echo "OK: README.md updated to v${MIN} / load version ${WANT_LOAD} and pushed"
