Determine the version to release, make the release source available on GitHub,
and ensure a GitHub release + tag exists for it.

## Steps

1. Read the version from `environmentVariables.MULLE_CLANG_PROJECT_TAG` and the
   branch from `MULLE_CLANG_BRANCH`. The version is the one the operator decided
   on for this release; it is authoritative. Do not "discover" it from the
   installed compiler, from `/opt`, or from an older bundle.

2. Push the release branch to **both** remotes (`mulle` = gitolite and `origin` =
   GitHub). This must happen **before** the release is created:
   `gh release create --target <sha>` can only point at a commit that already
   exists on GitHub. With a branch that only exists locally, the release
   creation fails with "target_commitish is invalid" or silently creates the tag
   somewhere else.

3. Make `MULLE_CLANG_BRANCH` the repository's **default branch**
   (`gh api -X PATCH repos/mulle-cc/mulle-clang-project -f default_branch=...`).
   The deb and bottle CI workflows are `workflow_dispatch` only, and GitHub only
   permits dispatching them from the default branch. The later CI tasks assert
   this and fail if it is not true.

4. Check if a release with that tag already exists on GitHub **and already has a
   .deb asset**:
   ```bash
   gh release view "${VERSION}" --repo mulle-cc/mulle-clang-project --json assets -q '.assets[].name'
   ```
   If a `.deb` is already present → stop.
   If the release exists at a different commit → delete and recreate it at the
   expected commit.
   If the release doesn't exist → create it at the expected commit.

5. The script does all of the above. Run it; do not do the steps by hand.

`MULLE_CLANG_PROJECT_TAG` must already be correct in `db.json` — that is the
operator's decision, set when the release is retargeted, and it is enforced
independently by the next task ("Release mulle-clang compiler") and by
`mulle-objc-setup.mrc`'s compiler gate.
