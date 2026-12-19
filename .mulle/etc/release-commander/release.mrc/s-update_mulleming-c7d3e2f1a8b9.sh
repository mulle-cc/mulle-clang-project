#!/usr/bin/env bash
# Update mulle-clang-mingw to the new compiler version

[ "${TRACE}" = 'YES' ] && set -x

: "${MULLE_CLANG_PROJECT_TAG:?must be set}"

REPO="${MULLE_REPOS_DIR}/mulle-cc/mulle-clang-mingw"

if [ ! -d "$REPO" ]
then
   git clone git@github.com:mulle-cc/mulle-clang-mingw.git "$REPO" || exit 1
fi

cd "$REPO" || exit 1

# The compiler-version branch is usually a fresh branch that does not exist on
# GitHub yet, so it has no upstream. A plain "git pull" then fails with "There
# is no tracking information for the current branch" and aborts the task.
branch="$( git branch --show-current )"
if git ls-remote --exit-code --heads origin "${branch}" > /dev/null 2>&1
then
   git pull --ff-only origin "${branch}" || exit 1
else
   echo "remote branch '${branch}' does not exist yet - creating it"
fi

# LLVM_VERSION is the mulle-clang-project git ref that build-llvm.sh checks out
# (a tag like 22.1.8.8), NOT an upstream llvmorg-* ref.
#
# Match ANY current default, not just a numeric one: an upstream llvm-mingw
# merge (be8e721) can leave a branch name such as "mulle/23.1.7" behind, and a
# digit-anchored pattern then matches nothing -- the task silently commits
# nothing and the tag never gets pinned.
sed -i "s|: \${LLVM_VERSION:=[^}]*}|: \${LLVM_VERSION:=${MULLE_CLANG_PROJECT_TAG}}|" build-llvm.sh

# Never allow a silent no-op: the pinned tag must really be in build-llvm.sh.
grep -qxF ": \${LLVM_VERSION:=${MULLE_CLANG_PROJECT_TAG}}" build-llvm.sh || {
   echo "FAIL: build-llvm.sh does not pin LLVM_VERSION=${MULLE_CLANG_PROJECT_TAG}" >&2
   grep -n 'LLVM_VERSION:=' build-llvm.sh >&2
   exit 1
}

# Update README.md
sed -i "s/LLVM_VERSION=[0-9][0-9.]*/LLVM_VERSION=${MULLE_CLANG_PROJECT_TAG}/g" README.md
sed -i "s|mulle-clang-project-windows/[0-9][0-9.]*|mulle-clang-project-windows/${MULLE_CLANG_PROJECT_TAG}|g" README.md
sed -i "s|ln -sfn [0-9][0-9.]* latest|ln -sfn ${MULLE_CLANG_PROJECT_TAG} latest|g" README.md

git add build-llvm.sh README.md
git commit -m "new compiler version ${MULLE_CLANG_PROJECT_TAG}

Co-authored-by: Copilot <223556219+Copilot@users.noreply.github.com>" || echo "nothing to commit"

# same reason as above: the fresh branch has no upstream yet, so "git push"
# would abort with "The current branch ... has no upstream branch".
git push --set-upstream origin "${branch}"
