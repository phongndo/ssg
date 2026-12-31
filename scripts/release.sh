#!/usr/bin/env bash
# Builds and describes ssg releases. The Distribution and Release workflows
# call it, and it runs the same way on a Mac.
#
#   scripts/release.sh version          the version in CMakeLists.txt
#   scripts/release.sh bump 0.2.0       set it, and start its CHANGELOG.md section
#   scripts/release.sh bundle BIN APP   assemble an unsigned bundle for signing
#   scripts/release.sh package BINARY   sign and archive a built ssg into dist/
#   scripts/release.sh metadata         write SHA256SUMS, ssg.rb, install.sh and
#                                       nix/release.json for the archive in dist/
#   scripts/release.sh requirement      the code requirement every release meets
#   scripts/release.sh notes            this version's release notes
#   scripts/release.sh assets           the files a release has, one per line
#
# Environment:
#   SSG_SIGNING_P12        the release certificate and key, base64 of a PKCS#12
#   SSG_SIGNING_PASSWORD   its password. Without them the build is signed ad hoc,
#                          which is fine to test but never to release.
#   SSG_RELEASE_BASE_URL   where the archive will be, instead of GitHub (to test)
set -euo pipefail

root=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)
dist="$root/dist"
repo=phongndo/ssg
macos=$(sed -n 's/^set(CMAKE_OSX_DEPLOYMENT_TARGET "\([0-9.]*\)".*/\1/p' "$root/CMakeLists.txt")

fail() {
  echo "release.sh: $*" >&2
  exit 1
}

version() { sed -n 's/^project(ssg VERSION \([0-9.]*\).*/\1/p' "$root/CMakeLists.txt"; }
archive() { echo "ssg-v$(version)-macos-universal.tar.gz"; }

cmd_bump() {
  local to=${1:-} from last
  from=$(version)
  [[ $to =~ ^[0-9]+\.[0-9]+\.[0-9]+$ ]] || fail "not a version: $to"
  [[ $to != "$from" ]] || fail "already at $to"
  sed -i.bak "s/^project(ssg VERSION $from/project(ssg VERSION $to/" "$root/CMakeLists.txt"
  rm "$root/CMakeLists.txt.bak"
  [[ $(version) == "$to" ]] || fail "could not set the version"
  # The commits since the last release, to be edited into notes for people.
  last=$(git -C "$root" log -1 --format=%H --grep='^Pin ssg ' || true)
  {
    sed '/^## /,$d' "$root/CHANGELOG.md"
    printf '## %s\n\n' "$to"
    git -C "$root" log --no-merges --format='- %s' ${last:+"$last.."}HEAD
    echo
    sed -n '/^## /,$p' "$root/CHANGELOG.md"
  } >"$root/CHANGELOG.md.new"
  mv "$root/CHANGELOG.md.new" "$root/CHANGELOG.md"
  echo "$from -> $to. Edit CHANGELOG.md, commit, push main, then: gh workflow run release.yml"
}

# The SHA-1 of the release certificate, by which codesign and macOS know it.
certificate() {
  openssl x509 -in "$root/packaging/certificate.pem" -outform der | shasum -a 1 | cut -d ' ' -f 1 | tr a-f A-F
}

# macOS keeps a user's Accessibility grant across updates only while the new
# build meets the old one's requirement: the same bundle id and certificate.
requirement() { echo "identifier \"dev.ssg\" and certificate leaf = H\"$(certificate)\""; }

sign() {
  local app=$1 flags
  flags=(--force --options runtime --timestamp=none --entitlements "$root/packaging/entitlements.plist")
  if [[ -z ${SSG_SIGNING_P12:-} ]]; then
    echo "release.sh: no SSG_SIGNING_P12, so this build is signed ad hoc" >&2
    codesign "${flags[@]}" --sign - "$app"
    return
  fi
  local password
  # Not local: the trap runs after this function returns.
  work=$(mktemp -d)
  trap 'security delete-keychain "$work/ssg.keychain-db" 2>/dev/null || true; rm -rf "$work"' EXIT
  password=$(openssl rand -hex 16)
  (umask 077 && base64 --decode <<<"$SSG_SIGNING_P12" >"$work/ssg.p12")
  security create-keychain -p "$password" "$work/ssg.keychain-db"
  security unlock-keychain -p "$password" "$work/ssg.keychain-db"
  security import "$work/ssg.p12" -k "$work/ssg.keychain-db" -P "${SSG_SIGNING_PASSWORD:-}" -T /usr/bin/codesign >/dev/null
  security set-key-partition-list -S apple-tool:,apple: -s -k "$password" "$work/ssg.keychain-db" >/dev/null 2>&1
  # On macOS 26, codesign finds the key only if its keychain is on the search
  # list, whatever --keychain says. Deleting the keychain takes it off again.
  security list-keychains -d user | xargs security list-keychains -d user -s "$work/ssg.keychain-db"
  codesign "${flags[@]}" --keychain "$work/ssg.keychain-db" --sign "$(certificate)" "$app"
  codesign --verify --strict -R="$(requirement)" "$app"
}

# The development and release builds must agree on the app's identity.
cmd_bundle() {
  local binary=${1:-} app=${2:-}
  [[ -x $binary ]] || fail "not an executable: $binary"
  [[ $("$binary" --version) == "ssg $(version)" ]] || fail "$binary is not ssg $(version)"
  [[ $app == *.app && ! -e $app && ! -L $app ]] || fail "expected a new .app path"
  mkdir -p "$app/Contents/MacOS" "$app/Contents/Resources"
  cp "$binary" "$app/Contents/MacOS/ssg"
  cp "$root/packaging/ssg.icns" "$app/Contents/Resources/"
  sed -e "s/@VERSION@/$(version)/" -e "s/@MACOS@/$macos/" "$root/packaging/Info.plist" >"$app/Contents/Info.plist"
}

# The archive is a prefix: bin/ssg leads into libexec/ssg.app.
cmd_package() {
  local binary=${1:-} name stage app
  name=$(basename "$(archive)" .tar.gz)
  stage="$dist/$name"
  app="$stage/libexec/ssg.app"
  rm -rf "$stage"
  mkdir -p "$stage/bin" "$stage/share/ssg"
  cmd_bundle "$binary" "$app"
  sign "$app"
  codesign --verify --strict "$app"
  ln -s ../libexec/ssg.app/Contents/MacOS/ssg "$stage/bin/ssg"
  cp "$root/examples/init.lua" "$root/examples/reading.lua" "$stage/share/ssg/"
  mkdir -p "$stage/share/ssg/skills/ssg"
  cp "$root/skills/ssg/SKILL.md" "$stage/share/ssg/skills/ssg/"
  cp -R "$root/src/config/lua" "$stage/share/ssg/lua" # types, for lua-language-server
  cp "$root/LICENSE" "$root/README.md" "$root/packaging/THIRD_PARTY_LICENSES" "$stage/"
  # Without extended attributes, which GNU tar warns about.
  /usr/bin/tar --no-xattrs --no-mac-metadata -C "$dist" --uid 0 --gid 0 --uname root --gname wheel -czf "$dist/$(archive)" "$name"
  rm -rf "$stage"
  echo "$dist/$(archive)"
}

cmd_metadata() {
  local url sum
  [[ -f "$dist/$(archive)" ]] || fail "no $(archive) in dist; run package first"
  url="${SSG_RELEASE_BASE_URL:-https://github.com/$repo/releases/download/v$(version)}/$(archive)"
  sum=$(shasum -a 256 "$dist/$(archive)" | cut -d ' ' -f 1)
  printf '%s  %s\n' "$sum" "$(archive)" >"$dist/SHA256SUMS"
  # The attested installer needs just one download for its own release.
  sed -e "s/^pinned_version=latest$/pinned_version=$(version)/" -e "s/^pinned_sha256=$/pinned_sha256=$sum/" \
    "$root/scripts/install.sh" >"$dist/install.sh"
  grep -qxF "pinned_version=$(version)" "$dist/install.sh" || fail "could not pin install.sh to $(version)"
  grep -qxF "pinned_sha256=$sum" "$dist/install.sh" || fail "could not pin the archive checksum"
  printf '{\n  "version": "%s",\n  "url": "%s",\n  "sha256": "%s"\n}\n' "$(version)" "$url" "$sum" \
    >"$root/nix/release.json"
  cat >"$dist/ssg.rb" <<RUBY
class Ssg < Formula
  desc "Keyboard-driven window manager for macOS, scriptable from Lua"
  homepage "https://github.com/$repo"
  url "$url"
  version "$(version)"
  sha256 "$sum"
  license "MIT"

  depends_on macos: :sonoma

  def install
    prefix.install "bin", "libexec", "share", "THIRD_PARTY_LICENSES"
  end

  def caveats
    <<~EOS
      To run ssg now and at login:
        ssg service start
      After an upgrade, to move the running ssg to the new version:
        ssg service restart
      Before uninstalling:
        ssg service stop
    EOS
  end

  test do
    assert_match version.to_s, shell_output("#{bin}/ssg --version")
    assert_match "bindings", shell_output("#{bin}/ssg check #{share}/ssg/init.lua")
    system "codesign", "--verify", "--strict", libexec/"ssg.app"
  end
end
RUBY
  cat "$dist/SHA256SUMS"
}

cmd_notes() {
  local changes
  changes=$(awk -v heading="## $(version)" '$0 == heading { on = 1; next } /^## / { on = 0 } on' "$root/CHANGELOG.md")
  [[ $changes == *[![:space:]]* ]] || fail "CHANGELOG.md has nothing under \"## $(version)\""
  sed '/./,$!d' <<<"$changes"
  cat <<NOTES

## Install

Use Homebrew on macOS ${macos%.0} or later, on Apple silicon or Intel.

\`\`\`sh
brew install phongndo/tap/ssg
ssg service start
\`\`\`

Choose **Allow Access** in SSG and enable **SSG** in Accessibility settings. Press **Option-F** for Finder
and **Option-Q** to switch back.

Without Homebrew, install and start this version directly.

\`\`\`sh
curl -fsSL https://github.com/$repo/releases/download/v$(version)/install.sh | sh
"\$HOME/.local/bin/ssg" service start
\`\`\`

On Apple silicon, you can also run \`nix profile add github:$repo\`
followed by \`ssg service start\`.

**Upgrading?** Run \`brew upgrade ssg\`, rerun the installer, or update your
Nix profile. Then run \`ssg service restart\` to use the new build.

## Verify the archive

\`\`\`sh
gh attestation verify $(archive) --repo $repo
\`\`\`
NOTES
}

command=${1:-}
shift || true
case $command in
  version) version ;;
  bump) cmd_bump "$@" ;;
  bundle) cmd_bundle "$@" ;;
  package) cmd_package "$@" ;;
  metadata) cmd_metadata ;;
  requirement) requirement ;;
  notes) cmd_notes ;;
  assets) printf '%s\n' "$(archive)" SHA256SUMS install.sh ssg.rb ;;
  *) sed -n '2,18s/^# \{0,1\}//p' "${BASH_SOURCE[0]}" >&2 && exit 2 ;;
esac
