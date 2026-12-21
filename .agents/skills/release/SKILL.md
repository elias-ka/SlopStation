---
name: release
description: Cut a SlopStation release. Use when the user asks to determine the next release version, write a changelog, tag and run the GitHub Actions Release workflow, or verify a published release.
compatibility: Requires git, GitHub CLI (gh) authenticated with push access to origin, and network access to GitHub.
---

# Release SlopStation

Follow these steps to cut and publish a SlopStation release. Commands are shown
in POSIX shell syntax; adapt quoting/syntax if the host shell differs.

## 1. Preflight

Run from the repository root.

1. Confirm the working tree is clean and the branch is `main`:
   `git status --porcelain` (must be empty) and `git branch --show-current`.
2. Synchronize with the remote:
   `git fetch --tags origin` then `git pull --ff-only origin main`.
3. Confirm `gh` is authenticated and can push to `origin`:
   `gh auth status`.
4. Find the latest release tag:
   `git describe --tags --abbrev=0 --match 'v*'`.
   If no tag exists, treat `v0.1.0` as the baseline.
5. Inspect the current state of any existing tags/releases before creating a
   new one.

The release version comes from the pushed tag (`vX.Y.Z`); the workflow strips
the `v` and passes the rest as `SLOPSTATION_VERSION` to release builds. Keep
the fallback `project(slopstation VERSION X.Y.Z ...)` in the top-level
`CMakeLists.txt` in sync with the release version in the release commit so
source builds without git metadata do not report a stale version.

If the tree is dirty, `main` cannot fast-forward, or `gh` is not authenticated,
stop and report the blocker instead of forcing anything.

## 2. Determine the next version

Collect the changes since the last tag:

```sh
git log --oneline --no-merges "$LAST_TAG"..HEAD
git diff --name-only --diff-filter=A "$LAST_TAG"..HEAD -- openspec/changes/archive
```

Read relevant `proposal.md` files for archived changes when the commit titles
do not make the user-visible scope clear.

Choose `NEXT_VERSION` in `MAJOR.MINOR.PATCH` form using semantic versioning:

- **PATCH** (`x.y.z` -> `x.y.z+1`): bug fixes, emulation accuracy or
  performance improvements, documentation, CI/packaging fixes, and dependency
  maintenance with no new user-visible capability.
- **MINOR** (`x.y.z` -> `x.y+1.0`): new user-visible capabilities (new emulated
  feature/subsystem, frontend feature, controller support, settings/CLI
  additions) and behavior changes before `1.0.0`.
- **MAJOR** (`x.y.z` -> `x+1.0.0`): incompatible changes to settings, CLI,
  archive layout, or other user-facing contracts once `1.0.0` has been reached.
  While on `0.x`, bump the minor version for incompatible changes instead.

Pick the highest impact present in the range. Ignore pure archive/format
commits when classifying. If there are no user-visible changes since the last
tag, stop and tell the user there is nothing to release. If the bump is
genuinely ambiguous (for example an unclear breaking change), explain the
options and ask the user before tagging.

Verify the chosen version is unused locally and remotely:

```sh
git rev-parse -q --verify "refs/tags/v$NEXT_VERSION"
git ls-remote --tags origin "refs/tags/v$NEXT_VERSION"
gh release view "v$NEXT_VERSION"
```

All three must fail to find an existing tag/release. Never reuse, force-push,
or delete a published tag/release.

## 3. Prepare the release changelog and bump the CMake version

Do not add a `CHANGELOG.md` file to the repository. Draft the release notes
entry in a temporary file outside the repository (for example
`$TMPDIR/slopstation-v$NEXT_VERSION-notes.md`); it will be published in the
GitHub Release notes in step 5.

Use this structure, with the new version at the top using an ISO date:

```markdown
## [X.Y.Z] - YYYY-MM-DD

### Added
- ...

### Changed
- ...

### Fixed
- ...

### Performance
- ...
```

Rules for entries:

- Summarize user-visible changes in the range since the previous tag; derive
  them from the commit log and the archived OpenSpec proposals, not from raw
  commit titles alone.
- Group by Added / Changed / Fixed / Performance / Documentation as applicable;
  omit empty sections. Refer to platforms/features by user-facing names.
- Omit internal-only noise: "Archive ..." commits, formatting commits, merge
  commits, generated schema updates, and test-only refactors that do not affect
  behavior. Fold feature work spread across multiple commits into one clear
  bullet.
- Update the fallback version in the top-level `CMakeLists.txt`:
  `project(slopstation VERSION X.Y.Z LANGUAGES C CXX)`.
  Change only the version token; git-based development builds still derive
  their version from `git describe`, while builds without git use this value
  with `-dev`.
- Commit the CMake version change before tagging so the tag contains it:
  `git add CMakeLists.txt && git commit -m "Release v$NEXT_VERSION"`.
  Normal git configuration signs commits; do not bypass signing.

Review `git show --stat HEAD` and `git diff HEAD~1 -- CMakeLists.txt` before
continuing. Keep the changelog draft outside the repository until step 5.

## 4. Tag and run the GitHub Actions release workflow

Create an annotated tag (the repository's signing configuration signs it):

```sh
git tag -a "v$NEXT_VERSION" -m "SlopStation $NEXT_VERSION"
git tag -v "v$NEXT_VERSION"
```

Push the branch and tag:

```sh
git push origin main
git push origin "v$NEXT_VERSION"
```

Pushing a `v*` tag is the release trigger for
`.github/workflows/release.yml`. It builds and tests Windows x64 and Linux x64
(Ubuntu 26.04), creates the archives and `SHA256SUMS.txt`, and publishes the
GitHub Release. Do not run `gh workflow run release.yml` again for that tag:
`workflow_dispatch` on `main` only builds artifacts without publishing, while
dispatching on the tag ref would run the publish job and hit the existing
release.

Wait for the tag-triggered run and watch it to completion:

```sh
gh run list --workflow release.yml --event push --limit 10
gh run watch <run-id> --exit-status
```

If a run fails, report the run URL, failing job, and relevant log lines; do not
force-push or reuse the version. Fix forward with a new version (or ask the
user how to proceed).

## 5. Verify the published release and sync release notes

Confirm the release is published (not a draft), has the expected assets, and
includes the workflow's platform notes:

```sh
gh release view "v$NEXT_VERSION" --json isDraft,tagName,url,assets,body
```

Expected assets:

- `slopstation-<X.Y.Z>-windows-x64.zip`
- `slopstation-<X.Y.Z>-linux-x64.tar.gz`
- `SHA256SUMS.txt`

Check that the body contains the workflow-generated platform notes
(Linux requires Ubuntu 26.04 or a newer glibc; BIOS image is not included).

Publish the changelog entry from step 3 in the GitHub Release notes. Fetch the
published body, keep its workflow-generated `### Platform notes` section
(everything from the `---` separator through the end), and replace the
auto-generated notes before that separator with the changelog entry. Write the
combined body to a temporary file outside the repository and run
`gh release edit "v$NEXT_VERSION" --notes-file "$TMP_FILE"`. Re-read
`gh release view "v$NEXT_VERSION" --json body -q .body` to confirm both the
changelog and platform notes are present, then remove the temporary files.

Finally report the version, tag, release URL, workflow run URL, changelog
summary, and published asset names.
