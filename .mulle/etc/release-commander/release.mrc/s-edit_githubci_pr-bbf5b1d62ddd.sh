#!/bin/bash

set -e 

echo "mulle-cc/github-ci"
cd "${MULLE_REPOS_DIR}/mulle-cc/github-ci"

mulle-replace --regex 'version="[^"]*" # default'  \
                      'version="'"${MULLE_CLANG_PROJECT_TAG}"'" # default' \
                      install.sh

# Determine the current and next tag
CURRENT_TAG=$(git tag --sort=-creatordate | grep -E '^v[0-9]+$' | head -n1)
NUM=${CURRENT_TAG#v}        # remove the leading 'v'
NEXT_NUM=$((NUM + 1))       # increment
NEXT_TAG="v$NEXT_NUM"       # new tag

# if github-ci has uncommitted changes, commit and tag
if git status --porcelain | grep -q .
then
   mulle-replace --word "${CURRENT_TAG}" "${NEXT_TAG}" *.sh
   git add -u
   git commit -m "new compiler version ${MULLE_CLANG_PROJECT_TAG}" 
   git tag -f "${NEXT_TAG}"  

   PREVIOUS_TAG="${CURRENT_TAG}"
else
   echo "github-ci already committed for this version"
   # CURRENT_TAG is already the newest (v11), so PREVIOUS_TAG is one below
   PREVIOUS_TAG="v$((NUM - 1))"
   NEXT_TAG="${CURRENT_TAG}"
fi

cd "${MULLE_REPOS_DIR}"

FILES="mulle-objc/mulle-objc-developer/.github/workflows/mulle-sde-ci.yml
mulle-objc/mulle-objc-developer/src/mulle-objc/github-actions/project/all/.github/workflows/mulle-sde-ci.yml
MulleFoundation/mulle-foundation-developer/.github/workflows/mulle-sde-ci.yml
MulleFoundation/mulle-foundation-developer/src/mulle-foundation/github-actions/project/all/.github/workflows/mulle-sde-ci.yml
MulleFoundation/mulle-foundation-developer/src/mulle-foundation/github-actions/project/all/.github/workflows/mulle-sde-artifacts.yml
MulleFoundation/foundation-developer/.github/workflows/mulle-sde-ci.yml
MulleFoundation/foundation-developer/src/foundation/github-actions/project/all/.github/workflows/mulle-sde-ci.yml
MulleFoundation/foundation-developer/src/foundation/github-actions/project/all/.github/workflows/mulle-sde-artifacts.yml
MulleWeb/mulle-web-developer/.github/workflows/mulle-sde-ci.yml
mulle-core/mulle-core-developer/src/mulle-core/github-actions/project/all/.github/workflows/mulle-sde-ci.yml"

# Update yml files. Use a version-agnostic replace so that any drifted or
# never-bumped reference (e.g. mulle-core-developer was historically stuck at
# @v4 because it was missing from this list) is brought up to NEXT_TAG.
# Idempotent - mulle-replace won't change a file already at NEXT_TAG.
# NOTE: mulle-replace --regex feeds sed, so '/' in pattern AND replacement must
# be escaped as '\/' (see mulle-replace --help).
mulle-replace --regex "mulle-cc\/github-ci@v[0-9][0-9]*" \
              "mulle-cc\/github-ci@${NEXT_TAG}" \
              ${FILES}

#
# push github-ci (idempotent - push is no-op if already up to date)
#
cd "${MULLE_REPOS_DIR}/mulle-cc/github-ci"

git push origin 
git push origin "${NEXT_TAG}"

cd "${MULLE_REPOS_DIR}"

# commit and push the developer repos that had yml files updated
for repo in mulle-objc/mulle-objc-developer \
            MulleFoundation/mulle-foundation-developer \
            MulleFoundation/foundation-developer \
            MulleWeb/mulle-web-developer \
            mulle-core/mulle-core-developer
do
   if git -C "${repo}" status --porcelain | grep -q '.'
   then
      echo "Committing ${repo}"
      git -C "${repo}" add -u
      git -C "${repo}" commit -m "new compiler version ${MULLE_CLANG_PROJECT_TAG}"
      git -C "${repo}" push --set-upstream origin develop
   else
      echo "No yml changes in ${repo}, skipping"
   fi
done

# ---------------------------------------------------------------------------
# record the new github-ci tag for the dependent release bundles
# ---------------------------------------------------------------------------
# mulle-objc.mrc's "Pin mulle-cc/github-ci to the release compiler" step reads
# GITHUB_CI_VERSION from db.json and hard-fails unless v${GITHUB_CI_VERSION}
# installs MULLE_CLANG_PROJECT_TAG. The compiler release is what publishes that
# tag, so it is also what records the number.
for db in "${MULLE_OBJC_RELEASE_DIR}/mulle-objc-setup.mrc/db.json" \
          "${MULLE_OBJC_RELEASE_DIR}/mulle-objc.mrc/db.json"
do
   [ -f "${db}" ] || continue
   jq --argjson v "${NEXT_NUM}" '.environmentVariables.GITHUB_CI_VERSION = $v' \
      "${db}" > "${db}.tmp" && mv "${db}.tmp" "${db}"
   echo "recorded GITHUB_CI_VERSION=${NEXT_NUM} in ${db}"
done
