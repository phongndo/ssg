# Releasing

```sh
scripts/release.sh bump 0.2.0     # sets the version and drafts its CHANGELOG.md section
$EDITOR CHANGELOG.md              # the section becomes the release notes
git commit -am "Release 0.2.0" && git push
gh workflow run release.yml
```

Wait for CI to pass on the commit first, and the workflow does not run it again.
If anything fails, fix it and run the workflow again; nothing is public before
the `Publish` job.

| Job | |
|---|---|
| Distribution | builds one universal binary with a pinned Xcode and no caches, signs it, then installs it with the script, Homebrew and Nix on macOS 15 and 26 and on Intel, and runs the service |
| Stage the draft | attests the files and uploads them to a draft release |
| Publish | tags the source with `nix/release.json` added, publishes the draft, and pins it on `main` |
| Installs | installs what was published, each way the README gives |

Once there is a draft, running the workflow again carries on with it instead of
building another archive. To start over, delete the draft. Once the release is
published, a new run refuses to touch it: if a job failed after that, use "Re-run
failed jobs" on the same run.

The `Publish` job commits `nix/release.json` to `main`, so pull afterwards.

## Homebrew

The formula lives in [phongndo/homebrew-tap](https://github.com/phongndo/homebrew-tap).
Its `Update ssg` workflow looks for a release every hour, checks that this
repository's release workflow attested the `ssg.rb` in it, and commits that. To
skip the wait:

```sh
gh workflow run update-ssg.yml -R phongndo/homebrew-tap
```

## The signing certificate

Every release must be signed with `packaging/certificate.pem`, or everyone who
updates has to grant Accessibility again. `scripts/release.sh package` refuses to
sign with another. The certificate is self-signed and lasts until 2051.

Its key is in the repository's `SSG_SIGNING_P12` (a PKCS#12 file in base64) and
`SSG_SIGNING_PASSWORD` secrets, and in the 1Password Environment `ssg release
signing` under the same names. GitHub never shows a secret again, so that is the
only copy that can be restored. To sign a build on your Mac:

```sh
just test dist
op run --environment ID -- scripts/release.sh package build/dist/ssg # the ID from `op environment list`
```
