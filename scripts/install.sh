#!/bin/sh
# Installs ssg from a GitHub release, or updates it.
#
#   curl -fsSL https://github.com/phongndo/ssg/releases/latest/download/install.sh | sh
#
# ssg goes to ~/.local/share/ssg, with a link to it at ~/.local/bin/ssg. To
# remove it: ssg service stop; rm -r ~/.local/share/ssg ~/.local/bin/ssg
#
# Environment:
#   SSG_VERSION            release to install, such as 0.1.0 [default: latest]
#   SSG_PREFIX             install under here [default: ~/.local]
#   SSG_RELEASE_BASE_URL   download from here instead of GitHub (to test)
set -eu

repo="phongndo/ssg"
# release.sh pins both values in the installer attached to a release.
pinned_version=latest
pinned_sha256=
version="${SSG_VERSION:-$pinned_version}"
prefix="${SSG_PREFIX:-$HOME/.local}"
home="$prefix/share/ssg"
link="$prefix/bin/ssg"

say() { printf '%s\n' "$*"; }
fail() {
  printf 'ssg install: %s\n' "$*" >&2
  exit 1
}

# Everything runs from main, so a download cut short runs nothing.
main() {
  [ "$(uname -s)" = Darwin ] || fail "ssg is a window manager for macOS; this is $(uname -s)"
  macos="$(sw_vers -productVersion)"
  [ "${macos%%.*}" -ge 14 ] || fail "ssg needs macOS 14 or later; this is macOS $macos"
  case "$prefix" in
    /opt/homebrew* | /nix/* | */.nix-profile*)
      fail "$prefix belongs to a package manager; set SSG_PREFIX to another directory"
      ;;
  esac

  if [ "$version" = latest ]; then
    # The redirect names the release without GitHub's API and its rate limit.
    url="$(curl -fsSLI -o /dev/null -w '%{url_effective}' "https://github.com/$repo/releases/latest")" ||
      fail "could not reach GitHub"
    version="${url##*/v}"
  fi
  version="${version#v}"
  case "$version" in
    [0-9]*.[0-9]*.[0-9]*) ;;
    *) fail "no release found" ;;
  esac

  name="ssg-v$version-macos-universal"
  base="${SSG_RELEASE_BASE_URL:-https://github.com/$repo/releases/download/v$version}"
  mkdir -p "$prefix/share" "$prefix/bin"
  # Beside its destination, so that moving it there is a rename.
  tmp="$(mktemp -d "$prefix/share/.ssg-install.XXXXXX")"
  trap 'rm -rf "$tmp"' EXIT
  trap 'exit 1' HUP INT TERM

  say "Installing ssg $version to $home"
  curl -fsSL --retry 3 "$base/$name.tar.gz" -o "$tmp/$name.tar.gz" || fail "could not download $name.tar.gz"
  if [ "$version" = "$pinned_version" ]; then
    expected="$pinned_sha256"
  else
    # The source script and explicit requests for another version need its checksum.
    curl -fsSL --retry 3 "$base/SHA256SUMS" -o "$tmp/SHA256SUMS" || fail "could not download SHA256SUMS"
    expected="$(awk -v file="$name.tar.gz" '$2 == file { print $1 }' "$tmp/SHA256SUMS")"
  fi
  actual="$(shasum -a 256 "$tmp/$name.tar.gz" | awk '{ print $1 }')"
  if [ -z "$expected" ] || [ "$actual" != "$expected" ]; then
    fail "$name.tar.gz does not match its checksum"
  fi

  tar -xzf "$tmp/$name.tar.gz" -C "$tmp"
  codesign --verify --strict "$tmp/$name/libexec/ssg.app" || fail "ssg's signature is broken"
  [ "$("$tmp/$name/bin/ssg" --version)" = "ssg $version" ] || fail "the downloaded ssg does not run on this Mac"

  if [ -e "$home" ]; then mv "$home" "$tmp/old"; fi
  mv "$tmp/$name" "$home"
  ln -s "$home/bin/ssg" "$tmp/link"
  mv -f "$tmp/link" "$link"
  say "Installed $("$link" --version)"

  case ":$PATH:" in
    *":$prefix/bin:"*) ;;
    *)
      say "$prefix/bin is not on your PATH. Add this to your shell profile:"
      say "  export PATH=\"$prefix/bin:\$PATH\""
      ;;
  esac
  if launchctl print "gui/$(id -u)/dev.ssg" >/dev/null 2>&1; then
    say "ssg is running. To move it to this version: ssg service restart"
  else
    say "To run ssg now and at login: ssg service start"
  fi
}

main
