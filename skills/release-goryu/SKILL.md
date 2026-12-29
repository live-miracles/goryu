---
name: release-goryu
description: Prepare a Goryu release - the version bump, the hand-written release notes and the tag. Use when asked to release, bump VERSION or write release notes.
---

# Release Goryu

The user approves the version bump, the tag and the release before each happens. Pushing the
tag publishes the GitHub release and the Docker image, and a published release is never
overwritten, so a mistake is fixed with a new version.

1. **Collect the changes.** Read the commits since the last tag
   (`git log $(git describe --tags --abbrev=0 origin/master)..origin/master`). Done when every
   commit is either in the notes or has no effect a user can see.
2. **Write `.github/release-notes/<tag>.md`** in the format below, with the newest file in
   that folder as the model.
3. **Bump the version** in `VERSION`, and in the pages that name the current one
   (`git grep -nF <last version> -- docs docker README.md`).
4. **Merge that to master** through a PR with CI green. The notes have to be committed before the tag:
   without the file, `release.yml` falls back to generated commit titles.
5. **Tag the merge commit** `<tag>`, equal to `VERSION`, and push the tag once the user says so.
   Done when `release.yml` is green, including the Docker image job that runs after the release.

## Release notes format

Written for someone who runs Goryu, not for a reviewer:

- One opening sentence on what changes for them, then bullets of user-visible changes: what
  each does and how to use it, not commit subjects or file names.
- An **Upgrading** section: whether the config, the status API or the log format changed, and
  that a restart drops active streams.
- An **Install** section (archive and checksum, the Docker one-liner with `ghcr.io/live-miracles/goryu:<version>`), then the compare link.
- Only what the diff and the tests back up: no performance or compatibility claim that was not
  measured, and no streamids, passphrases or customer addresses.
