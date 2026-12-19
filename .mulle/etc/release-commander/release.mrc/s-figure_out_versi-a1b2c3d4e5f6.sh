#!/bin/bash
#
# Make the release source available on GitHub, then create the GitHub release
# (and its tag) for MULLE_CLANG_PROJECT_TAG at exactly the commit that is being
# released.
#
# ORDER MATTERS (do not move those steps around):
#   1. push the branch to the "mulle" (gitolite) and "origin" (GitHub) remotes.
#      `gh release create --target <sha>` can only point at a commit that
#      already exists on GitHub. A branch that was only ever committed locally
#      makes the release creation fail with "target_commitish is invalid"
#      (or, worse, silently creates the tag off the default branch).
#   2. make MULLE_CLANG_BRANCH the repository's DEFAULT branch. The deb/bottle
#      CI workflows are workflow_dispatch only, and GitHub only allows
#      dispatching a workflow that exists on the default branch (the later
#      tasks assert this, and will fail otherwise).
#   3. create the release (and tag) at the expected commit.
#
# See i-figure_out_versi-a1b2c3d4e5f6.md.
#
set -e

VERSION="${MULLE_CLANG_PROJECT_TAG}"

if [ -z "${VERSION}" ]; then
   echo "MULLE_CLANG_PROJECT_TAG is not set" >&2
   exit 1
fi

if [ -z "${MULLE_CLANG_BRANCH}" ]; then
   echo "MULLE_CLANG_BRANCH is not set" >&2
   exit 1
fi

REPO="mulle-cc/mulle-clang-project"

echo "Version to release: ${VERSION} (branch ${MULLE_CLANG_BRANCH})"

EXPECTED_COMMIT="$(cd "${PWD}" && git rev-parse "${MULLE_CLANG_BRANCH}")"
echo "Expected commit: ${EXPECTED_COMMIT} (${MULLE_CLANG_BRANCH})"

#
# 1. push the branch, so the commit exists on GitHub (and on gitolite)
#
echo "--- push ${MULLE_CLANG_BRANCH} to mulle + origin ---"
git push mulle "${MULLE_CLANG_BRANCH}:${MULLE_CLANG_BRANCH}"
git push origin "${MULLE_CLANG_BRANCH}:${MULLE_CLANG_BRANCH}"

#
# 2. the release branch must be the default branch (workflow_dispatch rule)
#
echo "--- ensure ${MULLE_CLANG_BRANCH} is the GitHub default branch ---"
current_default="$( gh api "repos/${REPO}" -q '.default_branch' )"
if [ "${current_default}" != "${MULLE_CLANG_BRANCH}" ]
then
   gh api -X PATCH "repos/${REPO}" -f "default_branch=${MULLE_CLANG_BRANCH}" > /dev/null
   echo "default branch: ${current_default} -> ${MULLE_CLANG_BRANCH}"
else
   echo "default branch already ${MULLE_CLANG_BRANCH}"
fi

#
# 3. create the release/tag at the released commit
#
# Check if release/tag already exists
if gh release view "${VERSION}" --repo "${REPO}" > /dev/null 2>&1; then
   ACTUAL_COMMIT="$(gh api "repos/${REPO}/git/ref/tags/${VERSION}" -q '.object.sha' 2>/dev/null || true)"
   # Dereference annotated tag if needed
   if [ -z "${ACTUAL_COMMIT}" ]; then
      ACTUAL_COMMIT="$(gh api "repos/${REPO}/git/refs/tags/${VERSION}" -q '.object.sha' 2>/dev/null || true)"
   fi
   echo "Existing tag points to: ${ACTUAL_COMMIT}"

   if [ "${ACTUAL_COMMIT}" != "${EXPECTED_COMMIT}" ]; then
      echo "Tag ${VERSION} points to wrong commit - deleting and recreating..." >&2
      gh release delete "${VERSION}" --repo "${REPO}" --yes
      gh api "repos/${REPO}/git/refs/tags/${VERSION}" -X DELETE
   else
      existing_deb="$(gh release view "${VERSION}" --repo "${REPO}" --json assets -q '.assets[].name' | grep '\.deb' | head -1)"
      if [ -n "${existing_deb}" ]; then
         echo "Release ${VERSION} already has a .deb package - nothing to do" >&2
         exit 1
      fi
      echo "Release ${VERSION} exists at correct commit but has no .deb yet - proceeding"
      exit 0
   fi
fi

gh release create "${VERSION}" \
   --repo "${REPO}" \
   --title "${VERSION}" \
   --notes "mulle-clang ${VERSION}" \
   --target "${EXPECTED_COMMIT}"
echo "Created release ${VERSION} at ${EXPECTED_COMMIT}"
